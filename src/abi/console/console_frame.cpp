// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 / ADR-064: the console frame - frame pacing and presentation - over the console device's host
// device.
//
// A console title has no window and no DXGI swap chain. It sets a frame interval on the device, waits
// for frame events to begin its frames, and presents with its command queue's PresentX. The model
// follows ReVIctory (https://github.com/ReTerryDavis/ReVIctory, GPL-3.0-or-later, commit 22c60db):
//   - crates/victory-gpu/src/frame.rs: `set_interval`, `schedule`, `wait`, `statistics` - a clock
//     started by the first interval set, ticking once per interval; each event kind happens once per
//     tick; origin waits hand out the frame tokens (consecutive frame numbers); a blocking wait for an
//     event that already happened since the last wait for it ends at once; event offsets are ignored;
//     no statistics are kept;
//   - crates/victory-gpu/src/queue.rs: `suspend_x` / `resume_x` (succeed: submissions run as they come
//     and nothing is lost on a host suspend), `present` and `Plane` (the first plane's first resource is
//     shown; the present runs after what the queue was given);
//   - crates/victory-gpu/src/host/present.rs and host.rs: a runtime-owned window when the title has
//     none, a flip-model swap chain of three buffers on the host queue, a copy of the presented resource
//     into the back buffer, the host Present with sync interval 0 (pacing is the frame clock's).
// Adapted to C++ for this runtime; no file of that project is copied. Left out: everything of
// ReVIctory's present that is diagnostics, frame generation, upscaling, capture to files, overlays and
// composition of a second plane, its deferred submission machinery, and its environment switches.
//
// What this runtime does that ReVIctory does not:
//   - presentation is exact or refused: the presented resource is copied unscaled into a back buffer of
//     the same size and a compatible 8-bit RGBA / BGRA format; another size than the output's, another
//     format (10-bit, HDR, float, typeless, integer), more than one plane or more than one resource in a
//     plane, or a present on a queue the output was not made on, is refused with a recorded reason
//     (E_NOTIMPL). Only the 24-byte plane prefix (token, count, resources) is read: plane rectangles,
//     colour space and options that a longer plane layout may carry are not read, and the fourth
//     argument is not read either (as in queue.rs);
//   - the presented resource is expected in the common (present) state, as queue.rs's present assumes;
//   - frame capture (pz/abi/frame_capture.hpp) and the present hook (pz/abi/present_hook.hpp) run at the
//     same point as for a desktop guest (src/abi/dxgi/dxgi_proxies.cpp, observed_present): the back
//     buffer is captured after the copy into it, then the hook, then the host Present;
//   - blocking frame waits also end when the guest process is asked to exit;
//   - the window is pumped by a thread of its own (a title never pumps messages for it); WM_CLOSE asks
//     the guest process to end (GuestProcessServices::request_exit, exit code 0) and is counted; the
//     window itself goes at guest exit with the rest of the output;
//   - the window never enters the Windows window menu from the keyboard (F10, a lone Alt, Alt+Space,
//     Shift+F10, the menu key): those keys are the overlay's hotkeys and a game window has no menu to
//     navigate; the caption's own menu and Alt+F4 work as usual;
//   - the window takes the focus when shown only if the config asks for it (ConsoleRuntimeConfig::
//     activate_window, a play run); otherwise it never does.
//
// Threads: the window thread never calls the guest. Presents are serialized by the output's present
// lock (held while the capture sink and the present hook are called; nothing they may call takes it).

#include "console_internal.hpp"

#include <dxgi1_5.h>

#include <chrono>
#include <cstdio>
#include <new>

#include "pz/abi/frame_limiter.hpp"
#include "pz/core/compatibility_diagnostics.hpp"

namespace pz::abi::console_gpu {

namespace detail {

namespace {

constexpr std::string_view kSubsystem = "pz.abi.console";

// frame.rs: what a wait returns when its time is up first; the frame-origin event; "make the frame's
// token even if the wait times out"; the interval of a title that sets none.
constexpr HRESULT kWaitTimedOut = S_FALSE;
constexpr UINT kOrigin = 0u;
constexpr UINT kTokenOnTimeout = 2u;
constexpr std::chrono::nanoseconds kSixtieth = std::chrono::microseconds{16'667};

// host/present.rs BUFFERS: three back buffers. SwapchainPresenter's default latency (two frames).
constexpr UINT kBuffers = 3u;
constexpr UINT kMaxFrameLatency = 2u;
// Bounded waits: the frame-latency object, the GPU at a present or at guest exit, the window thread.
constexpr DWORD kLatencyWaitMs = 1000u;
constexpr DWORD kGpuWaitMs = 5000u;
constexpr DWORD kWindowStartMs = 10000u;
constexpr std::uint32_t kSwapchainId = 1u;
constexpr std::uint32_t kMaxPlaneSide = D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
constexpr UINT kCloseWindow = WM_APP + 0x50u;  // the window thread destroys the window
constexpr wchar_t kWindowClass[] = L"ProjectZeroConsoleOutput";
constexpr wchar_t kWindowTitle[] = L"Project Zero";

// queue.rs `Plane`: the start of a present plane - frame token, then the plane's resources.
struct Plane {
    std::uint64_t token;
    std::uint32_t count;
    void* const* resources;
};
static_assert(sizeof(Plane) == 24);

using Clock = std::chrono::steady_clock;

std::uint64_t fnv1a(const std::vector<std::uint8_t>& bytes) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const std::uint8_t b : bytes) {
        h ^= b;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string utf8(const wchar_t* text) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(n - 1), '\0');
    (void)WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), n, nullptr, nullptr);
    return out;
}

// The back-buffer format a presented console format is copied into: the 8-bit RGBA / BGRA formats and
// their sRGB forms (the bytes are copied unchanged; the desktop shows 8-bit back buffers as sRGB).
// DXGI_FORMAT_UNKNOWN for every other format.
DXGI_FORMAT back_buffer_format(DXGI_FORMAT f) noexcept {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

}  // namespace

struct FrameState {
    Impl* im{nullptr};

    // ---- pacing (frame.rs) ----
    std::mutex clock_mu;
    bool clock_set{false};
    Clock::time_point start{};
    std::chrono::nanoseconds interval{kSixtieth};
    std::uint64_t first{0};                           // the tick number at `start`
    std::array<std::atomic<std::uint64_t>, 3> last{};  // per event kind: the last tick a wait ended on
    std::atomic<std::uint64_t> frames{0};             // frame tokens handed out

    // ---- observations (obs_mu) ----
    mutable std::mutex obs_mu;
    abi::ConsolePresentation obs{};

    // ---- the host device's info queue (debug_mu) ----
    std::mutex debug_mu;
    ComPtr<ID3D12InfoQueue> info;

    // ---- the output: made by the first present; one present at a time (present_mu) ----
    std::mutex present_mu;
    std::atomic<std::uint64_t> present_counter{0};
    bool output_tried{false};
    std::string output_failure;
    HRESULT output_hr{S_OK};
    ComPtr<ID3D12CommandQueue> queue;  // the host queue behind the console queue it was made on
    std::uint32_t width{0};
    std::uint32_t height{0};
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    std::thread window_thread;
    HWND hwnd{nullptr};
    ComPtr<IDXGISwapChain3> swapchain;
    HANDLE latency{nullptr};
    std::array<ComPtr<ID3D12Resource>, kBuffers> buffers;
    // The copies into the back buffers: one allocator per back buffer, one list, one fence.
    ComPtr<ID3D12Fence> fence;
    HANDLE fence_event{nullptr};
    std::uint64_t fence_value{0};
    std::array<ComPtr<ID3D12CommandAllocator>, kBuffers> allocators;
    std::array<std::uint64_t, kBuffers> slot_values{};
    std::array<ComPtr<ID3D12Resource>, kBuffers> sources;  // the host resource each slot's copy reads
    ComPtr<ID3D12GraphicsCommandList> list;
    // The capture: its allocator and read-back buffer.
    ComPtr<ID3D12CommandAllocator> capture_allocator;
    ComPtr<ID3D12Resource> readback;
    std::uint64_t readback_size{0};
    bool gpu_stuck{false};  // a wait for the GPU ran out: objects it may still use are abandoned
    bool hook_used{false};
    bool output_shut{false};
    // graphics.fpsLimit (ConsoleRuntimeConfig::fps_limit); graphics.vsync decides the swap chain's
    // tearing flag in make_output.
    abi::FrameLimiter limiter;
    bool swapchain_tearing{false};  // the swap chain was made with DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING

    template <typename Fn>
    void observe(Fn&& fn) noexcept {
        try {
            std::lock_guard lk{obs_mu};
            fn(obs);
        } catch (...) {
        }
    }
};

namespace {

FrameState* frame_of(Impl* im) noexcept {
    return im != nullptr ? im->frame.get() : nullptr;
}

void diagnose_frame(const std::string& detail) noexcept {
    try {
        core::CompatibilityDiagnostics::instance().record(core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
                                                          core::ErrorCategory::UnsupportedFeature, kSubsystem, detail);
    } catch (...) {
    }
}

// Sleeps `d` on a high-resolution waitable timer; false if the guest process was asked to exit first.
bool sleep_for(Impl* im, std::chrono::nanoseconds d) noexcept {
    if (d <= std::chrono::nanoseconds::zero()) {
        return true;
    }
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (timer == nullptr) {
        timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    }
    if (timer == nullptr) {
        const auto ms = std::chrono::ceil<std::chrono::milliseconds>(d).count();
        if (im->exit_requested != nullptr) {
            return WaitForSingleObject(im->exit_requested, static_cast<DWORD>(ms)) != WAIT_OBJECT_0;
        }
        Sleep(static_cast<DWORD>(ms));
        return true;
    }
    LARGE_INTEGER due{};
    due.QuadPart = -std::max<long long>(1, d.count() / 100);  // relative, 100 ns units
    bool ended = true;
    if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) != FALSE) {
        const HANDLE handles[2] = {timer, im->exit_requested};
        const DWORD n = im->exit_requested != nullptr ? 2u : 1u;
        ended = WaitForMultipleObjects(n, handles, FALSE, INFINITE) == WAIT_OBJECT_0;
    }
    CloseHandle(timer);
    return ended;
}

// Waits (bounded) for the output's fence to reach `value`.
bool wait_fence(FrameState* fs, std::uint64_t value, DWORD timeout_ms) noexcept {
    if (fs->fence == nullptr || fs->fence->GetCompletedValue() >= value) {
        return true;
    }
    if (FAILED(fs->fence->SetEventOnCompletion(value, fs->fence_event))) {
        return false;
    }
    return WaitForSingleObject(fs->fence_event, timeout_ms) == WAIT_OBJECT_0;
}

// ---- the window (host.rs `make_window`, `pump`; on a thread of its own) ------------------------------

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) noexcept {
    switch (message) {
        case WM_NCCREATE: {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            break;
        }
        case WM_CLOSE: {
            // The user closed the window: the guest process is asked to end (as after the guest's own
            // exit request, exit code 0). The window stays until the guest exit path takes the output
            // down. request_exit takes no lock and never blocks, so the window thread may call it.
            auto* fs = reinterpret_cast<FrameState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (fs != nullptr) {
                bool first = false;
                fs->observe([&](abi::ConsolePresentation& o) { first = o.window_close_requests++ == 0u; });
                abi::GuestProcessServices* const process = fs->im->process;
                const bool asked = process != nullptr && process->request_exit(0u);
                if (first) {
                    diagnose_frame(asked ? "d3d12_xs output window: closed by the user; the guest process was asked to end"
                                         : "d3d12_xs output window: closed by the user; the guest process is already "
                                           "ending or cannot be asked to end");
                }
            }
            return 0;
        }
        case WM_SYSCOMMAND:
            // F10, a lone Alt and Alt+Space would put the window into menu mode and the arrow keys would
            // then walk the system menu on top of the game; F10 / the arrows are the overlay's keys.
            // Everything else (SC_CLOSE for Alt+F4, the caption's mouse commands) is the default's.
            if ((wparam & 0xFFF0u) == SC_KEYMENU) {
                return 0;
            }
            break;
        case WM_CONTEXTMENU:
            // Shift+F10 / the menu key (keyboard origin, lparam -1) is the overlay's quick settings key,
            // not a request for the system menu. A mouse-originated one is the default's.
            if (lparam == -1) {
                return 0;
            }
            break;
        case kCloseWindow:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

struct WindowStart {
    FrameState* fs{nullptr};
    std::uint32_t width{0};
    std::uint32_t height{0};
    bool visible{false};
    bool activate{false};
    HANDLE ready{nullptr};
    HWND hwnd{nullptr};
    DWORD error{0};
};

void window_main(std::shared_ptr<WindowStart> start) noexcept {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &window_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = kWindowClass;
    const bool registered = RegisterClassExW(&wc) != 0;
    if (!registered && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        start->error = GetLastError();
        SetEvent(start->ready);
        return;
    }
    // Fixed size: the client area is the presented plane's size.
    constexpr DWORD kStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r{0, 0, static_cast<LONG>(start->width), static_cast<LONG>(start->height)};
    (void)AdjustWindowRectEx(&r, kStyle, FALSE, 0u);
    const HWND hwnd = CreateWindowExW(0u, kWindowClass, kWindowTitle, kStyle, CW_USEDEFAULT, CW_USEDEFAULT,
                                      r.right - r.left, r.bottom - r.top, nullptr, nullptr, instance, start->fs);
    if (hwnd == nullptr) {
        start->error = GetLastError();
        if (registered) {
            (void)UnregisterClassW(kWindowClass, instance);
        }
        SetEvent(start->ready);
        return;
    }
    if (start->visible) {
        if (start->activate) {
            ShowWindow(hwnd, SW_SHOWNORMAL);  // a play run: the window takes the focus
            (void)SetForegroundWindow(hwnd);  // Windows may refuse; the window is shown either way
        } else {
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);  // never takes the focus, never exclusive full screen
        }
    }
    start->hwnd = hwnd;
    SetEvent(start->ready);
    start.reset();
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0u, 0u) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (registered) {
        (void)UnregisterClassW(kWindowClass, instance);
    }
}

bool open_window(FrameState* fs, std::string& why) noexcept {
    try {
        auto start = std::make_shared<WindowStart>();
        start->fs = fs;
        start->width = fs->width;
        start->height = fs->height;
        start->visible = !fs->im->config.hidden_window;
        start->activate = fs->im->config.activate_window;
        start->ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (start->ready == nullptr) {
            why = "CreateEvent failed";
            return false;
        }
        const HANDLE ready = start->ready;
        fs->window_thread = std::thread(&window_main, start);
        const bool started = WaitForSingleObject(ready, kWindowStartMs) == WAIT_OBJECT_0;
        if (!started || start->hwnd == nullptr) {
            why = started ? "the window could not be made (error " + hex32(start->error) + ")"
                          : std::string{"the window thread did not start within 10 s"};
            if (started && fs->window_thread.joinable()) {
                fs->window_thread.join();
            } else if (fs->window_thread.joinable()) {
                fs->window_thread.detach();  // it owns its share of `start` and the event stays open
                return false;
            }
            CloseHandle(ready);
            return false;
        }
        fs->hwnd = start->hwnd;
        CloseHandle(ready);
        return true;
    } catch (...) {
        why = "out of memory or no thread for the window";
        return false;
    }
}

void close_window(FrameState* fs) noexcept {
    if (fs->hwnd != nullptr) {
        (void)PostMessageW(fs->hwnd, kCloseWindow, 0u, 0u);
    }
    if (fs->window_thread.joinable()) {
        fs->window_thread.join();
    }
    fs->hwnd = nullptr;
}

// ---- the swap chain (host/present.rs) ---------------------------------------------------------------

// The window, the swap chain on `queue` and the copy objects for a `width` x `height` output of
// `format`. False with `why` set (and everything made let go).
HRESULT make_output(FrameState* fs, ID3D12CommandQueue* queue, std::string& why) noexcept {
    Impl* const im = fs->im;
    if (!open_window(fs, why)) {
        return E_FAIL;
    }
    ComPtr<IDXGIFactory2> factory;
    HRESULT hr = CreateDXGIFactory2(0u, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        why = "CreateDXGIFactory2 failed (" + hex32(static_cast<std::uint32_t>(hr)) + ")";
        return hr;
    }
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = fs->width;
    desc.Height = fs->height;
    desc.Format = fs->format;
    desc.SampleDesc.Count = 1u;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = kBuffers;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    // vsync off: tearing presents where the system supports them (only then is the flag set; it is what
    // allows DXGI_PRESENT_ALLOW_TEARING with sync interval 0). Not configured or on: no tearing flag.
    bool tearing_supported = false;
    if (im->config.vsync.has_value() && !*im->config.vsync) {
        ComPtr<IDXGIFactory5> factory5;
        BOOL allow = FALSE;
        if (SUCCEEDED(factory.As(&factory5)) &&
            SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow)))) {
            tearing_supported = allow != FALSE;
        }
        if (tearing_supported) {
            desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }
    }
    ComPtr<IDXGISwapChain1> sc1;
    hr = factory->CreateSwapChainForHwnd(queue, fs->hwnd, &desc, nullptr, nullptr, &sc1);
    if (FAILED(hr)) {
        why = "CreateSwapChainForHwnd failed (" + hex32(static_cast<std::uint32_t>(hr)) + ")";
        return hr;
    }
    fs->swapchain_tearing = (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0u;
    fs->observe([&](abi::ConsolePresentation& o) {
        o.tearing_supported = tearing_supported;
        o.swapchain_allows_tearing = fs->swapchain_tearing;
    });
    (void)factory->MakeWindowAssociation(fs->hwnd, DXGI_MWA_NO_ALT_ENTER);
    if (hr = sc1.As(&fs->swapchain); FAILED(hr)) {
        why = "the host swap chain has no IDXGISwapChain3";
        return hr;
    }
    (void)fs->swapchain->SetMaximumFrameLatency(kMaxFrameLatency);
    fs->latency = fs->swapchain->GetFrameLatencyWaitableObject();
    for (UINT i = 0; i < kBuffers; ++i) {
        if (hr = fs->swapchain->GetBuffer(i, IID_PPV_ARGS(&fs->buffers[i])); FAILED(hr)) {
            why = "GetBuffer failed (" + hex32(static_cast<std::uint32_t>(hr)) + ")";
            return hr;
        }
        (void)fs->buffers[i]->SetName(L"pz.abi.console.back_buffer");
    }
    ID3D12Device* const device = im->host.Get();
    if (hr = device->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fs->fence)); FAILED(hr)) {
        why = "CreateFence failed (" + hex32(static_cast<std::uint32_t>(hr)) + ")";
        return hr;
    }
    fs->fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (fs->fence_event == nullptr) {
        why = "CreateEvent failed";
        return E_FAIL;
    }
    for (auto& a : fs->allocators) {
        if (hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)); FAILED(hr)) {
            why = "CreateCommandAllocator failed (" + hex32(static_cast<std::uint32_t>(hr)) + ")";
            return hr;
        }
    }
    if (hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&fs->capture_allocator));
        FAILED(hr)) {
        why = "CreateCommandAllocator failed (" + hex32(static_cast<std::uint32_t>(hr)) + ")";
        return hr;
    }
    if (hr = device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, fs->allocators[0].Get(), nullptr,
                                       IID_PPV_ARGS(&fs->list));
        FAILED(hr)) {
        why = "CreateCommandList failed (" + hex32(static_cast<std::uint32_t>(hr)) + ")";
        return hr;
    }
    (void)fs->list->Close();
    (void)fs->fence->SetName(L"pz.abi.console.present_fence");
    (void)fs->list->SetName(L"pz.abi.console.present_list");
    fs->queue = queue;
    return S_OK;
}

// Lets go of the output's host objects (or abandons those the GPU may still use) and closes the window.
// Caller holds present_mu.
void release_output_locked(FrameState* fs) noexcept {
    std::uint32_t abandoned = 0u;
    if (fs->gpu_stuck) {
        // The GPU may still read or write them: they stay alive rather than go while in use.
        const auto leave = [&](auto& p) {
            if (p != nullptr) {
                (void)p.Detach();
                ++abandoned;
            }
        };
        for (auto& s : fs->sources) {
            leave(s);
        }
        leave(fs->readback);
        leave(fs->list);
        for (auto& a : fs->allocators) {
            leave(a);
        }
        leave(fs->capture_allocator);
        leave(fs->fence);
        for (auto& b : fs->buffers) {
            leave(b);
        }
        leave(fs->swapchain);
        leave(fs->queue);
        fs->fence_event = nullptr;  // the host may still set it
        diagnose_frame("d3d12_xs output: the GPU did not finish the presentation's work within 5 s at guest exit; " +
                       std::to_string(abandoned) + " host objects left alive");
    } else {
        for (auto& s : fs->sources) {
            s.Reset();
        }
        fs->readback.Reset();
        fs->list.Reset();
        for (auto& a : fs->allocators) {
            a.Reset();
        }
        fs->capture_allocator.Reset();
        fs->fence.Reset();
        for (auto& b : fs->buffers) {
            b.Reset();
        }
        fs->swapchain.Reset();
        fs->queue.Reset();
        if (fs->fence_event != nullptr) {
            CloseHandle(fs->fence_event);
            fs->fence_event = nullptr;
        }
    }
    if (fs->latency != nullptr) {
        CloseHandle(fs->latency);
        fs->latency = nullptr;
    }
    close_window(fs);
    fs->observe([&](abi::ConsolePresentation& o) { o.host_objects_abandoned += abandoned; });
}

// ---- debug layer ---------------------------------------------------------------------------------------

// Takes the info queue's stored messages: counts ERROR / CORRUPTION, keeps the first texts.
void drain_info_queue(FrameState* fs) noexcept {
    std::lock_guard lk{fs->debug_mu};
    ID3D12InfoQueue* const q = fs->info.Get();
    if (q == nullptr) {
        return;
    }
    std::uint64_t errors = 0u;
    std::uint64_t warnings = 0u;
    std::vector<std::string> texts;
    const std::uint32_t keep = std::min(fs->im->config.max_error_texts, abi::ConsoleRuntimeConfig::kHardMaxErrorTexts);
    try {
        const UINT64 n = q->GetNumStoredMessages();
        std::vector<std::uint8_t> buf;
        for (UINT64 i = 0; i < n; ++i) {
            SIZE_T len = 0;
            if (FAILED(q->GetMessage(i, nullptr, &len)) || len == 0u) {
                continue;
            }
            buf.resize(len);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            if (FAILED(q->GetMessage(i, m, &len))) {
                continue;
            }
            if (m->Severity == D3D12_MESSAGE_SEVERITY_ERROR || m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
                ++errors;
                if (texts.size() < keep && m->pDescription != nullptr) {
                    texts.emplace_back(m->pDescription, m->DescriptionByteLength > 0u ? m->DescriptionByteLength - 1u : 0u);
                }
            } else if (m->Severity == D3D12_MESSAGE_SEVERITY_WARNING) {
                ++warnings;
            }
        }
    } catch (...) {
    }
    const UINT64 discarded = q->GetNumMessagesDiscardedByMessageCountLimit();
    q->ClearStoredMessages();
    fs->observe([&](abi::ConsolePresentation& o) {
        o.debug_errors += errors;
        o.debug_warnings += warnings;
        // The info queue's count is cumulative over the device's life, not per drain.
        o.debug_messages_discarded = std::max<std::uint64_t>(o.debug_messages_discarded, discarded);
        for (auto& t : texts) {
            if (o.debug_error_texts.size() >= keep) {
                break;
            }
            o.debug_error_texts.push_back(std::move(t));
        }
    });
}

void observe_device_removed(FrameState* fs) noexcept {
    ID3D12Device* const device = fs->im->host.Get();
    if (device == nullptr) {
        return;
    }
    const HRESULT reason = device->GetDeviceRemovedReason();
    if (FAILED(reason)) {
        fs->observe([&](abi::ConsolePresentation& o) {
            o.device_removed = true;
            o.device_removed_reason = static_cast<std::int32_t>(reason);
        });
    }
}

// ---- the present (queue.rs `present`) -------------------------------------------------------------------

bool selected_for_capture(const FrameState* fs, std::uint64_t index) noexcept {
    const auto& v = fs->im->config.capture.present_indices;
    return std::find(v.begin(), v.end(), index) != v.end();
}

void capture_skipped(FrameState* fs, std::uint64_t index, std::string why) noexcept {
    fs->observe([&](abi::ConsolePresentation& o) {
        ++o.captures_skipped;
        if (o.capture_skips.size() < abi::FrameCaptureConfig::kMaxPresentIndices) {
            o.capture_skips.push_back(abi::ConsoleCaptureSkip{index, std::move(why)});
        }
    });
}

// Copies back buffer `bb` (in the present state) to the read-back buffer, waits for it and hands it to
// the sink as RGBA8 (src/abi/dxgi/dxgi_proxies.cpp `capture`, the same steps). Caller holds present_mu.
void capture(FrameState* fs, std::uint64_t index, ID3D12Resource* bb) noexcept {
    const abi::FrameCaptureConfig& cfg = fs->im->config.capture;
    const D3D12_RESOURCE_DESC desc = bb->GetDesc();
    const std::uint64_t bytes = static_cast<std::uint64_t>(fs->width) * fs->height * 4u;
    if (bytes == 0u || bytes > cfg.max_capture_bytes) {
        capture_skipped(fs, index, "frame capture skipped: back buffer exceeds max_capture_bytes");
        return;
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row_bytes = 0;
    UINT64 total = 0;
    fs->im->host->GetCopyableFootprints(&desc, 0u, 1u, 0u, &fp, &rows, &row_bytes, &total);
    if (total == 0u || total == ~0ULL || rows < fs->height) {
        capture_skipped(fs, index, "frame capture skipped: no copyable footprint");
        return;
    }
    if (fs->readback == nullptr || fs->readback_size < total) {
        fs->readback.Reset();
        fs->readback_size = 0u;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = total;
        rd.Height = 1u;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.SampleDesc.Count = 1u;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(fs->im->host->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                         nullptr, IID_PPV_ARGS(&fs->readback)))) {
            capture_skipped(fs, index, "frame capture skipped: readback allocation failed");
            return;
        }
        (void)fs->readback->SetName(L"pz.abi.console.capture_readback");
        fs->readback_size = total;
    }
    if (FAILED(fs->capture_allocator->Reset()) || FAILED(fs->list->Reset(fs->capture_allocator.Get(), nullptr))) {
        capture_skipped(fs, index, "frame capture skipped: capture command list reset failed");
        return;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = bb;
    b.Transition.Subresource = 0u;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    fs->list->ResourceBarrier(1u, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = fs->readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = bb;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0u;
    fs->list->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    fs->list->ResourceBarrier(1u, &b);
    if (FAILED(fs->list->Close())) {
        capture_skipped(fs, index, "frame capture skipped: capture command list close failed");
        return;
    }
    ID3D12CommandList* lists[1] = {fs->list.Get()};
    fs->queue->ExecuteCommandLists(1u, lists);
    const std::uint64_t value = ++fs->fence_value;
    if (FAILED(fs->queue->Signal(fs->fence.Get(), value)) || !wait_fence(fs, value, cfg.gpu_wait_timeout_ms)) {
        fs->gpu_stuck = true;
        capture_skipped(fs, index, "frame capture skipped: capture copy did not complete in time");
        return;
    }
    abi::FrameCapture cap{};
    cap.present_index = index;
    cap.swapchain_id = kSwapchainId;
    cap.width = fs->width;
    cap.height = fs->height;
    cap.dxgi_format = static_cast<std::uint32_t>(fs->format);
    try {
        cap.rgba8.resize(static_cast<std::size_t>(bytes));
    } catch (...) {
        capture_skipped(fs, index, "frame capture skipped: out of memory for RGBA8 conversion");
        return;
    }
    void* mapped = nullptr;
    const D3D12_RANGE read_range{0u, static_cast<SIZE_T>(total)};
    if (FAILED(fs->readback->Map(0u, &read_range, &mapped)) || mapped == nullptr) {
        capture_skipped(fs, index, "frame capture skipped: readback Map failed");
        return;
    }
    const bool bgra = fs->format == DXGI_FORMAT_B8G8R8A8_UNORM;
    for (std::uint32_t y = 0; y < fs->height; ++y) {
        const auto* row = static_cast<const std::uint8_t*>(mapped) + fp.Offset + static_cast<std::uint64_t>(y) * fp.Footprint.RowPitch;
        std::uint8_t* out = cap.rgba8.data() + static_cast<std::uint64_t>(y) * fs->width * 4u;
        for (std::uint32_t x = 0; x < fs->width; ++x) {
            out[x * 4u + 0u] = row[x * 4u + (bgra ? 2u : 0u)];
            out[x * 4u + 1u] = row[x * 4u + 1u];
            out[x * 4u + 2u] = row[x * 4u + (bgra ? 0u : 2u)];
            out[x * 4u + 3u] = row[x * 4u + 3u];
        }
    }
    const D3D12_RANGE written{0u, 0u};
    fs->readback->Unmap(0u, &written);
    cap.fnv1a64 = fnv1a(cap.rgba8);
    fs->observe([](abi::ConsolePresentation& o) { ++o.captures_delivered; });
    if (abi::FrameCaptureSink* const sink = fs->im->config.capture_sink; sink != nullptr) {
        sink->on_frame_captured(cap);
    }
}

struct PresentResult {
    HRESULT hr{S_OK};
    bool refused{false};
    bool reached_capture{false};
};

// A present refused before anything reached the host: recorded once per reason (the gap list).
PresentResult refused(HRESULT hr, const std::string& why) {
    note("d3d12_xs command queue PresentX: " + why);
    return PresentResult{hr, true, false};
}

// queue.rs `present`, under present_mu. `index`: this present's 0-based number.
PresentResult present_locked(FrameState* fs, QueueObject* q, UINT planes, const void* plane_parameters,
                             std::uint64_t index, bool selected) {
    Impl* const im = fs->im;
    if (planes == 0u || plane_parameters == nullptr) {
        return refused(E_INVALIDARG, "no plane (present refused)");
    }
    if (planes > 1u) {
        return refused(E_NOTIMPL, std::to_string(planes) +
                                      " planes: presenting more than one plane is not implemented (present refused)");
    }
    Plane plane{};
    std::memcpy(&plane, plane_parameters, sizeof(plane));
    if (plane.count != 1u || plane.resources == nullptr) {
        return refused(plane.count == 0u || plane.resources == nullptr ? E_INVALIDARG : E_NOTIMPL,
                       "a plane of " + std::to_string(plane.count) +
                           " resources: only a plane of one resource is implemented (present refused)");
    }
    if (q->kind != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        return refused(E_NOTIMPL, "on a command queue of type " + std::to_string(q->kind) +
                                      ": the host presents from a direct queue only (present refused)");
    }
    // The presented resource and a reference to its host resource for the copy.
    ComPtr<ID3D12Resource> source;
    D3D12_RESOURCE_DESC desc{};
    {
        std::lock_guard lk{im->mu};
        ResourceObject* const r = live_resource_locked(im, plane.resources[0]);
        if (r == nullptr || r->host == nullptr) {
            return refused(E_INVALIDARG, "of an object that is not a live console resource (present refused)");
        }
        source = r->host;
        desc = r->desc;
    }
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1u ||
        desc.SampleDesc.Count != 1u) {
        return refused(E_NOTIMPL, "of a resource that is not a single-sample 2D texture of one slice (present refused)");
    }
    const DXGI_FORMAT format = back_buffer_format(desc.Format);
    if (format == DXGI_FORMAT_UNKNOWN) {
        return refused(E_NOTIMPL, "of format " + std::to_string(static_cast<unsigned>(desc.Format)) +
                                      ": only 8-bit RGBA / BGRA (UNORM, UNORM_SRGB) is presented; 10-bit, HDR and "
                                      "other formats are not implemented (present refused)");
    }
    if (desc.Width == 0u || desc.Height == 0u || desc.Width > kMaxPlaneSide || desc.Height > kMaxPlaneSide) {
        return refused(E_INVALIDARG, "of a plane of an unpresentable size (present refused)");
    }
    const auto width = static_cast<std::uint32_t>(desc.Width);
    const std::uint32_t height = desc.Height;

    // The output: made by the first present that gets here (host.rs: our window when the title has none).
    if (!fs->output_tried) {
        fs->output_tried = true;
        fs->width = width;
        fs->height = height;
        fs->format = format;
        std::string why;
        HRESULT hr = E_FAIL;
        try {
            hr = make_output(fs, q->host, why);
        } catch (...) {
            why = "out of memory";
        }
        if (FAILED(hr)) {
            fs->output_failure = why;
            fs->output_hr = hr;
            fs->observe([&](abi::ConsolePresentation& o) { o.output_failure = why; });
            note("d3d12_xs command queue PresentX: the output could not be made: " + why);
            // What was made goes; later presents fail with the same reason.
            fs->gpu_stuck = false;
            release_output_locked(fs);
            return PresentResult{hr, false, false};
        }
        fs->observe([&](abi::ConsolePresentation& o) {
            o.output_established = true;
            o.window_visible = !im->config.hidden_window;
            o.swapchain_width = width;
            o.swapchain_height = height;
            o.swapchain_format = static_cast<std::uint32_t>(format);
            o.swapchain_buffers = kBuffers;
            o.swapchain_swap_effect = static_cast<std::uint32_t>(DXGI_SWAP_EFFECT_FLIP_DISCARD);  // make_output
        });
    }
    if (!fs->output_failure.empty()) {
        return PresentResult{fs->output_hr, false, false};
    }
    if (q->host != fs->queue.Get()) {
        return refused(E_NOTIMPL, "on another command queue than the one the output was made on is not implemented "
                                  "(present refused)");
    }
    if (width != fs->width || height != fs->height) {
        return refused(E_NOTIMPL, "of a " + std::to_string(width) + "x" + std::to_string(height) + " plane on a " +
                                      std::to_string(fs->width) + "x" + std::to_string(fs->height) +
                                      " output: scaling or changing the output size is not implemented (present refused)");
    }
    if (format != fs->format) {
        return refused(E_NOTIMPL, "of another format than the output's: changing the output format is not "
                                  "implemented (present refused)");
    }
    if (fs->gpu_stuck) {
        return PresentResult{E_FAIL, false, false};
    }

    // A back buffer the display let go of (bounded: the present goes on if the wait runs out).
    if (fs->latency != nullptr) {
        const HANDLE handles[2] = {fs->latency, im->exit_requested};
        const DWORD n = im->exit_requested != nullptr ? 2u : 1u;
        if (WaitForMultipleObjects(n, handles, FALSE, kLatencyWaitMs) != WAIT_OBJECT_0) {
            fs->observe([](abi::ConsolePresentation& o) { ++o.latency_wait_timeouts; });
        }
    }
    const UINT bi = fs->swapchain->GetCurrentBackBufferIndex();
    if (bi >= kBuffers) {
        return PresentResult{E_UNEXPECTED, false, false};
    }
    if (!wait_fence(fs, fs->slot_values[bi], kGpuWaitMs)) {
        fs->gpu_stuck = true;
        diagnose_frame("d3d12_xs command queue PresentX: the copy of an earlier present did not finish within 5 s");
        return PresentResult{E_FAIL, false, false};
    }
    ID3D12Resource* const bb = fs->buffers[bi].Get();
    // The presented resource into the back buffer, unscaled (queue.rs: the source in the common state).
    if (HRESULT hr = fs->allocators[bi]->Reset(); FAILED(hr)) {
        return PresentResult{hr, false, false};
    }
    if (HRESULT hr = fs->list->Reset(fs->allocators[bi].Get(), nullptr); FAILED(hr)) {
        return PresentResult{hr, false, false};
    }
    D3D12_RESOURCE_BARRIER b[2]{};
    b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource = source.Get();
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[1].Transition.pResource = bb;
    b[1].Transition.Subresource = 0u;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    fs->list->ResourceBarrier(2u, b);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = bb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0u;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = source.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0u;
    fs->list->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
    for (auto& t : b) {
        std::swap(t.Transition.StateBefore, t.Transition.StateAfter);
    }
    fs->list->ResourceBarrier(2u, b);
    if (HRESULT hr = fs->list->Close(); FAILED(hr)) {
        return PresentResult{hr, false, false};
    }
    ID3D12CommandList* lists[1] = {fs->list.Get()};
    fs->queue->ExecuteCommandLists(1u, lists);
    const std::uint64_t value = ++fs->fence_value;
    if (HRESULT hr = fs->queue->Signal(fs->fence.Get(), value); FAILED(hr)) {
        fs->gpu_stuck = true;
        return PresentResult{hr, false, false};
    }
    fs->slot_values[bi] = value;
    fs->sources[bi] = std::move(source);  // held until the slot's copy finished

    // Frame capture, then the present hook, then the host Present (dxgi_proxies.cpp observed_present).
    if (selected) {
        capture(fs, index, bb);
    }
    if (abi::PresentHook* const hook = im->config.present_hook; hook != nullptr) {
        fs->hook_used = true;
        fs->observe([](abi::ConsolePresentation& o) { ++o.present_hook_calls; });
        hook->before_present(abi::PresentHookFrame{fs->queue.Get(), fs->swapchain.Get(), kSwapchainId, index});
    }
    // The two presentation settings in force for this present: the configuration, or what the in-game
    // quick settings set since (read after the hook, which is where the menu changes them).
    const abi::PresentationControl* const control = im->config.presentation_control;
    const std::optional<bool> vsync = control != nullptr ? control->vsync(im->config.vsync) : im->config.vsync;
    const std::uint32_t fps_limit = control != nullptr ? control->fps_limit(im->config.fps_limit) : im->config.fps_limit;
    if (fs->limiter.fps_limit() != fps_limit) {
        fs->limiter.configure(fps_limit);  // a changed limit starts from this present
    }
    // graphics.fpsLimit: at least 1/N s since the previous host Present was released.
    const bool limited = fps_limit != 0u;
    if (limited) {
        const abi::FrameLimiter::Outcome w = fs->limiter.wait(im->exit_requested);
        if (w.waited) {
            fs->observe([&](abi::ConsolePresentation& o) {
                ++o.limiter_waits;
                o.limiter_waited_us += static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(w.waited_for).count());
                if (w.interrupted) {
                    ++o.limiter_interrupted;
                }
            });
        }
    }
    // Sync interval 0 unless graphics.vsync is configured: the title paces itself by the frame clock
    // (host/present.rs). vsync on: interval 1; off: interval 0, tearing when the swap chain allows it.
    UINT sync = 0u;
    UINT present_flags = 0u;
    if (vsync.has_value()) {
        if (*vsync) {
            sync = 1u;
        } else if (fs->swapchain_tearing) {
            present_flags = DXGI_PRESENT_ALLOW_TEARING;
        }
    }
    const HRESULT hr = fs->swapchain->Present(sync, present_flags);
    if (limited) {
        fs->limiter.released();
    }
    fs->observe([&](abi::ConsolePresentation& o) {
        o.vsync_configured = vsync.has_value();
        o.vsync_enabled = vsync.value_or(false);
        o.fps_limit = fps_limit;
        o.last_sync_interval = sync;
        o.last_present_flags = present_flags;
        if ((present_flags & DXGI_PRESENT_ALLOW_TEARING) != 0u) {
            ++o.presents_tearing;
        }
    });
    if (hr == DXGI_STATUS_OCCLUDED) {
        fs->observe([](abi::ConsolePresentation& o) { ++o.presents_occluded; });
    }
    return PresentResult{hr, false, true};
}

}  // namespace

// ---- frame.rs: the frame clock --------------------------------------------------------------------------

void make_frame_state(Impl* im) {
    auto fs = std::unique_ptr<FrameState, FrameStateDeleter>(new FrameState{});
    fs->im = im;
    fs->obs.debug_layer_requested = im->config.enable_debug_layer;
    fs->obs.vsync_configured = im->config.vsync.has_value();
    fs->obs.vsync_enabled = im->config.vsync.value_or(false);
    fs->obs.fps_limit = im->config.fps_limit;
    fs->limiter.configure(im->config.fps_limit);
    im->frame = std::move(fs);
}

void FrameStateDeleter::operator()(FrameState* p) const noexcept {
    if (p != nullptr) {
        // frame_shut_down_output ran in Impl::shut_down; the window thread must not outlive the state.
        close_window(p);
        delete p;
    }
}

namespace {

// frame.rs `restart`: a new interval from now, after the last tick handed out. Caller holds clock_mu.
void restart_locked(FrameState* fs, std::chrono::nanoseconds interval) noexcept {
    std::uint64_t first = 0u;
    for (const auto& t : fs->last) {
        first = std::max(first, t.load(std::memory_order_relaxed));
    }
    fs->clock_set = true;
    fs->start = Clock::now();
    fs->interval = interval;
    fs->first = first;
}

std::atomic<std::uint64_t>& last_of(FrameState* fs, UINT kind) noexcept {
    return fs->last[std::min<std::size_t>(kind, fs->last.size() - 1u)];
}

// frame.rs `next_tick`: the next tick after now and after the last one a wait for `kind` ended on, and
// how long until it.
std::pair<std::uint64_t, std::chrono::nanoseconds> next_tick(FrameState* fs, UINT kind) noexcept {
    std::lock_guard lk{fs->clock_mu};
    if (!fs->clock_set) {
        restart_locked(fs, kSixtieth);
        fs->first = 0u;
    }
    const std::uint64_t after = last_of(fs, kind).load(std::memory_order_relaxed) + 1u;
    if (fs->interval <= std::chrono::nanoseconds::zero()) {
        return {after, std::chrono::nanoseconds::zero()};
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - fs->start).count();
    const long long interval = std::max<long long>(1, fs->interval.count());
    const std::uint64_t tick = std::max<std::uint64_t>(fs->first + static_cast<std::uint64_t>(elapsed / interval) + 1u, after);
    const long long at = static_cast<long long>(tick - fs->first) * interval;
    return {tick, std::chrono::nanoseconds{std::max<long long>(0, at - elapsed)}};
}

}  // namespace

// 0x270 SetFrameIntervalX(output, length, period, flags) - frame.rs `set_interval`: a frame every
// `length` microseconds (0: a sixtieth of a second). The period (how many intervals a frame may take to
// reach the display) is not part of the rate; the output is the one window here.
HRESULT WINAPI device_set_frame_interval(void* /*self*/, void* /*output*/, UINT length_us, UINT /*period*/,
                                         UINT /*flags*/) noexcept {
    FrameState* const fs = frame_of(active());
    if (fs == nullptr) {
        return E_UNEXPECTED;
    }
    const std::chrono::nanoseconds interval =
        length_us == 0u ? kSixtieth : std::chrono::nanoseconds{std::chrono::microseconds{length_us}};
    {
        std::lock_guard lk{fs->clock_mu};
        restart_locked(fs, interval);
    }
    fs->observe([&](abi::ConsolePresentation& o) {
        o.frame_interval_us = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(interval).count());
    });
    return S_OK;
}

// 0x278 ScheduleFrameEventX(kind, offset, list, flags) - frame.rs `schedule`: every event is at the tick
// (offsets are ignored, as in the model).
HRESULT WINAPI device_schedule_frame_event(void* /*self*/, UINT /*kind*/, UINT /*offset_us*/, const void* /*list*/,
                                           UINT /*flags*/) noexcept {
    return S_OK;
}

// 0x280 WaitFrameEventX(kind, timeout, list, flags, token) - frame.rs `wait`: blocks until the next tick
// (or the time-out); an origin wait then hands out the new frame's token. Ticks are absolute, so lateness
// never accumulates. A blocking wait for an event that happened since the last wait for it ended (a frame
// took longer than a tick) ends at once, on the tick that passed. Also ends (as a time-out) when the
// guest process is asked to exit.
HRESULT WINAPI device_wait_frame_event(void* /*self*/, UINT kind, UINT timeout_ms, const void* /*list*/, UINT flags,
                                       UINT64* token) noexcept {
    Impl* const im = active();
    FrameState* const fs = frame_of(im);
    if (fs == nullptr) {
        return E_UNEXPECTED;
    }
    auto [tick, wait] = next_tick(fs, kind);
    const std::chrono::nanoseconds limit = std::chrono::milliseconds{timeout_ms};
    if (limit >= wait && tick > last_of(fs, kind).load(std::memory_order_relaxed) + 1u) {
        tick -= 1u;
        wait = std::chrono::nanoseconds::zero();
    }
    HRESULT hr = S_OK;
    if (wait > limit) {
        (void)sleep_for(im, limit);
        hr = kWaitTimedOut;
    } else if (!sleep_for(im, wait)) {
        hr = kWaitTimedOut;  // the guest process is to exit
    } else {
        std::atomic<std::uint64_t>& last = last_of(fs, kind);
        std::uint64_t seen = last.load(std::memory_order_relaxed);
        while (seen < tick && !last.compare_exchange_weak(seen, tick, std::memory_order_relaxed)) {
        }
    }
    // A frame begun on a time-out takes no tick. Tokens count frames (consecutive), not ticks.
    bool begun = false;
    if (kind == kOrigin && (hr == S_OK || (flags & kTokenOnTimeout) != 0u)) {
        const std::uint64_t frame = fs->frames.fetch_add(1u, std::memory_order_relaxed) + 1u;
        begun = true;
        if (token != nullptr) {
            *token = frame;
        }
    }
    fs->observe([&](abi::ConsolePresentation& o) {
        ++o.frame_event_waits;
        if (hr == kWaitTimedOut) {
            ++o.frame_event_timeouts;
        }
        if (begun) {
            ++o.frames_begun;
        }
    });
    return hr;
}

// 0x288 GetFrameStatisticsX(token, kinds, count, out) - frame.rs `statistics`: no statistics are kept,
// so none are returned.
HRESULT WINAPI device_frame_statistics(void* /*self*/, UINT64 /*token*/, UINT /*kinds*/, UINT* count,
                                       void* /*out*/) noexcept {
    if (count != nullptr) {
        *count = 0u;
    }
    return S_OK;
}

// ---- queue.rs: SuspendX, ResumeX, PresentX ---------------------------------------------------------------

// 0xa8 SuspendX(flags) - queue.rs `suspend_x`: on the console the queue is drained and the frame schedule
// dropped before the title acknowledges a suspend. Submissions here run as they come and nothing is lost
// on a host suspend, so it succeeds.
HRESULT WINAPI queue_suspend_x(void* /*self*/, UINT /*flags*/) noexcept {
    if (FrameState* const fs = frame_of(active()); fs != nullptr) {
        fs->observe([](abi::ConsolePresentation& o) { ++o.queue_suspends; });
    }
    return S_OK;
}

// 0xb0 ResumeX() - queue.rs `resume_x`: the end of a suspend.
HRESULT WINAPI queue_resume_x(void* /*self*/) noexcept {
    if (FrameState* const fs = frame_of(active()); fs != nullptr) {
        fs->observe([](abi::ConsolePresentation& o) { ++o.queue_resumes; });
    }
    return S_OK;
}

// 0xf0 PresentX(planes, plane parameters, parameters) - queue.rs `present`: the first plane's resource
// into the output's back buffer, then capture, present hook and host Present (file comment).
HRESULT WINAPI queue_present_x(void* self, UINT planes, const void* plane_parameters, const void* /*parameters*/) noexcept {
    Impl* const im = active();
    FrameState* const fs = frame_of(im);
    if (fs == nullptr) {
        return E_UNEXPECTED;
    }
    const std::uint64_t index = fs->present_counter.fetch_add(1u, std::memory_order_relaxed);
    fs->observe([](abi::ConsolePresentation& o) { ++o.presents_attempted; });
    const bool selected = selected_for_capture(fs, index);
    PresentResult r{};
    try {
        bool live = false;
        {
            std::lock_guard lk{im->mu};
            live = holds(im->queues, self);
        }
        if (!live) {
            r = refused(E_INVALIDARG, "on an object that is not a live console command queue (present refused)");
        } else {
            std::lock_guard lk{fs->present_mu};
            if (fs->output_shut) {
                r = PresentResult{E_UNEXPECTED, false, false};
            } else {
                r = present_locked(fs, static_cast<QueueObject*>(self), planes, plane_parameters, index, selected);
            }
        }
    } catch (...) {
        r = PresentResult{E_OUTOFMEMORY, false, false};
    }
    if (selected && !r.reached_capture) {
        capture_skipped(fs, index, "frame capture skipped: the present did not reach the host (" +
                                       hex32(static_cast<std::uint32_t>(r.hr)) + ")");
    }
    if (FAILED(r.hr)) {
        observe_device_removed(fs);
    }
    fs->observe([&](abi::ConsolePresentation& o) {
        if (SUCCEEDED(r.hr)) {
            ++o.presents_succeeded;
        } else {
            ++o.presents_failed;
            o.last_present_failure = static_cast<std::int32_t>(r.hr);
            if (r.refused) {
                ++o.presents_refused;
            }
        }
    });
    drain_info_queue(fs);
    if (selected) {
        if (abi::FrameCaptureSink* const sink = im->config.capture_sink; sink != nullptr) {
            ID3D12Device* const device = im->host.Get();
            const HRESULT reason = device != nullptr ? device->GetDeviceRemovedReason() : E_UNEXPECTED;
            sink->on_present_completed(index, kSwapchainId, static_cast<std::int32_t>(r.hr),
                                       static_cast<std::int32_t>(reason));
        }
    }
    // The title sees a success code as S_OK (DXGI_STATUS_OCCLUDED is the host's business).
    return SUCCEEDED(r.hr) ? S_OK : r.hr;
}

// ---- host device, guest exit, observations ----------------------------------------------------------------

void frame_host_device_created(Impl* im, IUnknown* adapter, bool debug) noexcept {
    FrameState* const fs = frame_of(im);
    if (fs == nullptr) {
        return;
    }
    DXGI_ADAPTER_DESC1 desc{};
    ComPtr<IDXGIAdapter1> a1;
    const bool described = adapter != nullptr && SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(&a1))) &&
                           SUCCEEDED(a1->GetDesc1(&desc));
    if (debug && im->host != nullptr) {
        std::lock_guard lk{fs->debug_mu};
        (void)im->host.As(&fs->info);
    }
    std::string name;
    try {
        name = described ? utf8(desc.Description) : std::string{};
    } catch (...) {
    }
    const bool active_debug = fs->info != nullptr;
    fs->observe([&](abi::ConsolePresentation& o) {
        o.host_device_created = true;
        o.adapter_description = std::move(name);
        o.adapter_vendor_id = desc.VendorId;
        o.adapter_device_id = desc.DeviceId;
        o.software_adapter = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u ||
                             (desc.VendorId == 0x1414u && desc.DeviceId == 0x8cu);
        o.debug_layer_active = active_debug;
        o.requested_feature_level = static_cast<std::uint32_t>(kHostFeatureLevel);
    });
}

void frame_shut_down_output(Impl* im) noexcept {
    FrameState* const fs = frame_of(im);
    if (fs == nullptr) {
        return;
    }
    std::lock_guard lk{fs->present_mu};
    if (fs->output_shut) {
        return;
    }
    fs->output_shut = true;
    // What the output's queue was given finishes first (the present copies, capture and hook work).
    if (fs->queue != nullptr && fs->fence != nullptr && !fs->gpu_stuck) {
        const std::uint64_t value = ++fs->fence_value;
        if (FAILED(fs->queue->Signal(fs->fence.Get(), value)) || !wait_fence(fs, value, kGpuWaitMs)) {
            fs->gpu_stuck = true;
        }
    }
    // The present hook lets go of everything it made on the device (present_hook.hpp), before any device
    // object goes; then, as for a desktop swap chain going away, the swap chain it saw.
    if (abi::PresentHook* const hook = im->config.present_hook; hook != nullptr) {
        hook->on_guest_exit();
        fs->observe([](abi::ConsolePresentation& o) { o.present_hook_exit_notified = true; });
        if (fs->hook_used) {
            hook->on_swapchain_released(kSwapchainId);
        }
    }
    release_output_locked(fs);
    drain_info_queue(fs);
}

void frame_before_host_release(Impl* im) noexcept {
    FrameState* const fs = frame_of(im);
    if (fs == nullptr) {
        return;
    }
    drain_info_queue(fs);
    observe_device_removed(fs);
    std::lock_guard lk{fs->debug_mu};
    fs->info.Reset();
}

void frame_host_device_released(Impl* im, ULONG references_left) noexcept {
    if (FrameState* const fs = frame_of(im); fs != nullptr) {
        fs->observe([&](abi::ConsolePresentation& o) {
            o.host_device_references_left = static_cast<std::uint32_t>(references_left);
        });
    }
}

abi::ConsolePresentation frame_observations(const Impl* im) {
    const FrameState* const fs = im != nullptr ? im->frame.get() : nullptr;
    if (fs == nullptr) {
        return {};
    }
    std::lock_guard lk{fs->obs_mu};
    abi::ConsolePresentation o = fs->obs;
    o.torn_down = im->shut.load(std::memory_order_acquire);
    return o;
}

}  // namespace detail

}  // namespace pz::abi::console_gpu
