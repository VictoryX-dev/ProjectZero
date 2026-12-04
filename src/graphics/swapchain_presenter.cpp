// SPDX-License-Identifier: GPL-3.0-or-later
#include <pz/graphics/swapchain_presenter.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "pz/core/scope.hpp"
#include "pz/memory/os_memory_interface.hpp"

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kSwapchainWindowClass[] = L"ProjectZeroM6SwapchainWindow";
std::once_flag g_window_class_once;
bool g_window_class_registered = false;

[[nodiscard]] std::wstring utf8_to_wide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    (void)MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

struct WindowAtomics {
    std::atomic<bool> close_requested{false};
    std::atomic<bool> minimized{false};
    std::atomic<bool> has_pending_resize{false};
    std::atomic<std::uint32_t> pending_w{0};
    std::atomic<std::uint32_t> pending_h{0};
};

LRESULT CALLBACK pz_swapchain_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* atomics = reinterpret_cast<WindowAtomics*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (atomics != nullptr) {
        switch (msg) {
            case WM_CLOSE:
                atomics->close_requested.store(true, std::memory_order_release);
                return 0;
            case WM_SIZE: {
                const UINT w = LOWORD(lp);
                const UINT h = HIWORD(lp);
                const bool is_min = (wp == SIZE_MINIMIZED) || (w == 0) || (h == 0);
                atomics->minimized.store(is_min, std::memory_order_release);
                if (!is_min) {
                    atomics->pending_w.store(w, std::memory_order_release);
                    atomics->pending_h.store(h, std::memory_order_release);
                    atomics->has_pending_resize.store(true, std::memory_order_release);
                }
                return 0;
            }
            default:
                break;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool ensure_window_class_registered() noexcept {
    std::call_once(g_window_class_once, []() noexcept {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = pz_swapchain_wndproc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kSwapchainWindowClass;
        const ATOM atom = RegisterClassExW(&wc);
        g_window_class_registered = (atom != 0) || (GetLastError() == ERROR_CLASS_ALREADY_EXISTS);
    });
    return g_window_class_registered;
}

struct BackBufferSlot {
    ComPtr<ID3D12Resource> resource{};
    CpuDescriptorHandle rtv_handle{};
};

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct SwapchainPresenter::Impl {
    D3d12DeviceContext& device;
    GpuQueueContext& direct_queue;
    DescriptorSystem& descriptors;

    SwapchainConfig config{};
    mutable memory::ContentionMutex mutex{};  // Level 0.3

    WindowAtomics win_state{};
    HWND hwnd{nullptr};
    bool owns_hwnd{false};
    bool headless_offscreen{false};
    bool tearing_supported{false};
    bool shut_down{false};
    std::atomic<bool> occluded{false};

    UINT swapchain_flags{0};
    ComPtr<IDXGISwapChain3> swapchain{};
    HANDLE frame_latency_waitable{nullptr};

    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t buffer_count{3};
    std::uint32_t headless_index{0};
    std::uint64_t max_presented_epoch{0};

    std::vector<BackBufferSlot> buffers{};

    Impl(D3d12DeviceContext& dev, GpuQueueContext& dq, DescriptorSystem& desc) noexcept
        : device(dev), direct_queue(dq), descriptors(desc) {}

    void release_back_buffers_unlocked() noexcept {
        for (auto& slot : buffers) {
            if (slot.rtv_handle.is_valid()) {
                (void)descriptors.free_cpu_descriptor(slot.rtv_handle);
                slot.rtv_handle = CpuDescriptorHandle{};
            }
            slot.resource.Reset();
        }
        buffers.clear();
    }

    [[nodiscard]] core::Status acquire_swapchain_buffers_unlocked() noexcept {
        try {
            buffers.resize(buffer_count);
            for (std::uint32_t i = 0; i < buffer_count; ++i) {
                if (headless_offscreen) {
                    D3D12_HEAP_PROPERTIES hp{};
                    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                    D3D12_RESOURCE_DESC rd{};
                    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    rd.Width = width;
                    rd.Height = height;
                    rd.DepthOrArraySize = 1;
                    rd.MipLevels = 1;
                    rd.Format = static_cast<DXGI_FORMAT>(config.dxgi_format);
                    rd.SampleDesc.Count = 1;
                    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

                    D3D12_CLEAR_VALUE cv{};
                    cv.Format = rd.Format;
                    cv.Color[3] = 1.0f;

                    const HRESULT hr = device.native_device()->CreateCommittedResource(
                        &hp,
                        D3D12_HEAP_FLAG_NONE,
                        &rd,
                        D3D12_RESOURCE_STATE_PRESENT,
                        &cv,
                        IID_PPV_ARGS(&buffers[i].resource));
                    if (FAILED(hr)) {
                        release_back_buffers_unlocked();
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::PlatformWin32,
                            "CreateCommittedResource failed for headless offscreen back-buffer",
                            static_cast<std::uint32_t>(hr)));
                    }
                } else {
                    const HRESULT hr = swapchain->GetBuffer(i, IID_PPV_ARGS(&buffers[i].resource));
                    if (FAILED(hr)) {
                        release_back_buffers_unlocked();
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::PlatformWin32,
                            "IDXGISwapChain3::GetBuffer failed",
                            static_cast<std::uint32_t>(hr)));
                    }
                }

                auto rtv_res = descriptors.allocate_cpu_descriptor(DescriptorHeapKind::Rtv);
                if (!rtv_res.has_value()) {
                    release_back_buffers_unlocked();
                    return std::unexpected(rtv_res.error());
                }
                buffers[i].rtv_handle = *rtv_res;

                D3D12_RENDER_TARGET_VIEW_DESC rtv_desc{};
                rtv_desc.Format = static_cast<DXGI_FORMAT>(config.dxgi_format);
                rtv_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                auto st = descriptors.create_rtv(
                    buffers[i].rtv_handle, buffers[i].resource.Get(), &rtv_desc);
                if (!st.has_value()) {
                    release_back_buffers_unlocked();
                    return st;
                }
            }
            return {};
        } catch (...) {
            release_back_buffers_unlocked();
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "out of memory allocating back-buffer slots"));
        }
    }
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void SwapchainPresenter::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

SwapchainPresenter::SwapchainPresenter(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

SwapchainPresenter::~SwapchainPresenter() noexcept {
    (void)shutdown();
}

core::Result<std::unique_ptr<SwapchainPresenter>> SwapchainPresenter::create(
    D3d12DeviceContext& device,
    GpuQueueContext& direct_queue,
    DescriptorSystem& descriptors,
    const SwapchainConfig& config) noexcept {
    if (config.width == 0 || config.height == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "SwapchainConfig width and height must be non-zero"));
    }
    if (config.buffer_count < 2 || config.buffer_count > 3) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "SwapchainConfig buffer_count must be 2 or 3 for flip-model DXGI"));
    }
    if (config.max_frame_latency < 1 || config.max_frame_latency > 3) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "SwapchainConfig max_frame_latency must be 1..3"));
    }

    try {
        std::unique_ptr<Impl, ImplDeleter> impl(new Impl(device, direct_queue, descriptors));
        impl->config = config;
        impl->width = config.width;
        impl->height = config.height;
        impl->buffer_count = config.buffer_count;
        impl->headless_offscreen = config.headless_offscreen_fallback;

        if (!impl->headless_offscreen) {
            if (config.external_hwnd != nullptr) {
                impl->hwnd = static_cast<HWND>(config.external_hwnd);
                impl->owns_hwnd = false;
            } else {
                if (!ensure_window_class_registered()) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::PlatformWin32,
                        "RegisterClassExW failed for SwapchainPresenter window",
                        static_cast<std::uint32_t>(GetLastError())));
                }
                RECT rc{0, 0, static_cast<LONG>(config.width), static_cast<LONG>(config.height)};
                const DWORD style = WS_OVERLAPPEDWINDOW;
                AdjustWindowRect(&rc, style, FALSE);
                const std::wstring title = utf8_to_wide(config.window_title);
                impl->hwnd = CreateWindowExW(
                    0,
                    kSwapchainWindowClass,
                    title.empty() ? L"Project Zero" : title.c_str(),
                    style,
                    CW_USEDEFAULT,
                    CW_USEDEFAULT,
                    rc.right - rc.left,
                    rc.bottom - rc.top,
                    nullptr,
                    nullptr,
                    GetModuleHandleW(nullptr),
                    nullptr);
                if (impl->hwnd == nullptr) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::PlatformWin32,
                        "CreateWindowExW failed for SwapchainPresenter",
                        static_cast<std::uint32_t>(GetLastError())));
                }
                impl->owns_hwnd = true;
                SetWindowLongPtrW(
                    impl->hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&impl->win_state));
                if (config.create_visible_window) {
                    ShowWindow(impl->hwnd, SW_SHOWNOACTIVATE);
                    UpdateWindow(impl->hwnd);
                }
            }

            ComPtr<IDXGIFactory6> factory;
            const UINT factory_flags = device.debug_layer_active() ? DXGI_CREATE_FACTORY_DEBUG : 0u;
            HRESULT hr = CreateDXGIFactory2(factory_flags, IID_PPV_ARGS(&factory));
            if (FAILED(hr)) {
                if (impl->owns_hwnd && impl->hwnd != nullptr) {
                    SetWindowLongPtrW(impl->hwnd, GWLP_USERDATA, 0);
                    DestroyWindow(impl->hwnd);
                    impl->hwnd = nullptr;
                }
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PlatformWin32,
                    "CreateDXGIFactory2 failed for SwapchainPresenter",
                    static_cast<std::uint32_t>(hr)));
            }

            BOOL tearing = FALSE;
            ComPtr<IDXGIFactory5> factory5;
            if (SUCCEEDED(factory.As(&factory5))) {
                if (SUCCEEDED(factory5->CheckFeatureSupport(
                        DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) {
                    impl->tearing_supported = (tearing == TRUE) && config.allow_tearing;
                }
            }

            UINT sc_flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
            if (impl->tearing_supported) {
                sc_flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
            }
            impl->swapchain_flags = sc_flags;

            DXGI_SWAP_CHAIN_DESC1 sc_desc{};
            sc_desc.Width = config.width;
            sc_desc.Height = config.height;
            sc_desc.Format = static_cast<DXGI_FORMAT>(config.dxgi_format);
            sc_desc.Stereo = FALSE;
            sc_desc.SampleDesc.Count = 1;
            sc_desc.SampleDesc.Quality = 0;
            sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sc_desc.BufferCount = config.buffer_count;
            sc_desc.Scaling = DXGI_SCALING_STRETCH;
            sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            sc_desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            sc_desc.Flags = sc_flags;

            ComPtr<IDXGISwapChain1> sc1;
            hr = factory->CreateSwapChainForHwnd(
                direct_queue.native_queue(),
                impl->hwnd,
                &sc_desc,
                nullptr,
                nullptr,
                &sc1);
            if (FAILED(hr)) {
                if (impl->owns_hwnd && impl->hwnd != nullptr) {
                    SetWindowLongPtrW(impl->hwnd, GWLP_USERDATA, 0);
                    DestroyWindow(impl->hwnd);
                    impl->hwnd = nullptr;
                }
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PlatformWin32,
                    "CreateSwapChainForHwnd failed",
                    static_cast<std::uint32_t>(hr)));
            }

            (void)factory->MakeWindowAssociation(impl->hwnd, DXGI_MWA_NO_ALT_ENTER);

            hr = sc1.As(&impl->swapchain);
            if (FAILED(hr)) {
                if (impl->owns_hwnd && impl->hwnd != nullptr) {
                    SetWindowLongPtrW(impl->hwnd, GWLP_USERDATA, 0);
                    DestroyWindow(impl->hwnd);
                    impl->hwnd = nullptr;
                }
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PlatformWin32,
                    "QueryInterface IDXGISwapChain3 failed",
                    static_cast<std::uint32_t>(hr)));
            }

            (void)impl->swapchain->SetMaximumFrameLatency(config.max_frame_latency);
            impl->frame_latency_waitable = impl->swapchain->GetFrameLatencyWaitableObject();
        }

        if (auto st = impl->acquire_swapchain_buffers_unlocked(); !st.has_value()) {
            if (impl->frame_latency_waitable != nullptr) {
                CloseHandle(impl->frame_latency_waitable);
                impl->frame_latency_waitable = nullptr;
            }
            impl->swapchain.Reset();
            if (impl->owns_hwnd && impl->hwnd != nullptr) {
                SetWindowLongPtrW(impl->hwnd, GWLP_USERDATA, 0);
                DestroyWindow(impl->hwnd);
                impl->hwnd = nullptr;
            }
            return std::unexpected(st.error());
        }

        return std::unique_ptr<SwapchainPresenter>(new SwapchainPresenter(std::move(impl)));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory creating SwapchainPresenter"));
    }
}

bool SwapchainPresenter::pump_window_messages() noexcept {
    if (!impl_ || impl_->headless_offscreen || impl_->hwnd == nullptr) {
        return true;
    }
    MSG msg{};
    while (PeekMessageW(&msg, impl_->hwnd, 0, 0, PM_REMOVE) != FALSE) {
        if (msg.message == WM_QUIT) {
            impl_->win_state.close_requested.store(true, std::memory_order_release);
            return false;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return !impl_->win_state.close_requested.load(std::memory_order_acquire);
}

bool SwapchainPresenter::is_minimized() const noexcept {
    if (!impl_ || impl_->headless_offscreen) {
        return false;
    }
    return impl_->win_state.minimized.load(std::memory_order_acquire);
}

bool SwapchainPresenter::is_occluded() const noexcept {
    return impl_ && impl_->occluded.load(std::memory_order_acquire);
}

bool SwapchainPresenter::is_headless_offscreen() const noexcept {
    return impl_ && impl_->headless_offscreen;
}

bool SwapchainPresenter::tearing_supported() const noexcept {
    return impl_ && impl_->tearing_supported;
}

bool SwapchainPresenter::consume_pending_resize(
    std::uint32_t& out_width,
    std::uint32_t& out_height) noexcept {
    if (!impl_) {
        return false;
    }
    if (!impl_->win_state.has_pending_resize.exchange(false, std::memory_order_acq_rel)) {
        return false;
    }
    out_width = impl_->win_state.pending_w.load(std::memory_order_acquire);
    out_height = impl_->win_state.pending_h.load(std::memory_order_acquire);
    return out_width > 0 && out_height > 0;
}

core::Status SwapchainPresenter::wait_for_frame_latency(core::Duration timeout) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "SwapchainPresenter is shut down"));
    }
    if (impl_->headless_offscreen || impl_->frame_latency_waitable == nullptr) {
        return {};
    }

    const std::uint64_t ms = (timeout.nanoseconds + 999'999ULL) / 1'000'000ULL;
    const DWORD wait_ms = (ms >= static_cast<std::uint64_t>(INFINITE))
                              ? (INFINITE - 1u)
                              : static_cast<DWORD>(ms);
    // Strictly outside all locks!
    const DWORD res = WaitForSingleObjectEx(impl_->frame_latency_waitable, wait_ms, TRUE);
    if (res == WAIT_OBJECT_0 || res == WAIT_IO_COMPLETION) {
        return {};
    }
    if (res == WAIT_TIMEOUT) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "timed out waiting on DXGI frame latency waitable object"));
    }
    return std::unexpected(core::Error::make(
        core::ErrorCategory::PlatformWin32,
        "WaitForSingleObjectEx failed on DXGI frame latency handle",
        static_cast<std::uint32_t>(GetLastError())));
}

core::Result<BackBufferTarget> SwapchainPresenter::acquire_back_buffer() noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "SwapchainPresenter is shut down"));
    }
    std::lock_guard lock(impl_->mutex);
    if (impl_->shut_down || impl_->buffers.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "SwapchainPresenter has no active back buffers"));
    }

    const std::uint32_t idx = impl_->headless_offscreen
                                  ? impl_->headless_index
                                  : impl_->swapchain->GetCurrentBackBufferIndex();
    if (idx >= impl_->buffers.size()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "swapchain back-buffer index out of range"));
    }

    return BackBufferTarget{
        .buffer_index = idx,
        .resource = impl_->buffers[idx].resource.Get(),
        .rtv_handle = impl_->buffers[idx].rtv_handle,
        .width = impl_->width,
        .height = impl_->height,
        .is_headless_offscreen = impl_->headless_offscreen,
    };
}

core::Result<PresentTimings> SwapchainPresenter::present(
    std::uint64_t submitted_direct_epoch,
    bool override_vsync,
    bool vsync_value) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "SwapchainPresenter is shut down"));
    }

    ComPtr<IDXGISwapChain3> sc;
    bool use_vsync = true;
    bool allow_tearing = false;
    bool headless = false;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->shut_down) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "SwapchainPresenter is shut down"));
        }
        if (submitted_direct_epoch > impl_->max_presented_epoch) {
            impl_->max_presented_epoch = submitted_direct_epoch;
        }
        use_vsync = override_vsync ? vsync_value : impl_->config.vsync;
        allow_tearing = impl_->tearing_supported && !use_vsync;
        headless = impl_->headless_offscreen;
        sc = impl_->swapchain;
        if (headless) {
            impl_->headless_index = (impl_->headless_index + 1u) % impl_->buffer_count;
        }
    }

    PresentTimings timings{};
    if (headless || !sc) {
        return timings;
    }

    const UINT sync_interval = use_vsync ? 1u : 0u;
    const UINT present_flags = allow_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    timings.tearing_used = allow_tearing;

    // Call Present() strictly outside internal locks!
    const auto t0 = core::MonotonicClock::now();
    const HRESULT hr = sc->Present(sync_interval, present_flags);
    const auto t1 = core::MonotonicClock::now();
    timings.present_call_ns = core::elapsed_between(t0, t1).nanoseconds;

    if (hr == DXGI_STATUS_OCCLUDED) {
        impl_->occluded.store(true, std::memory_order_release);
        timings.occluded = true;
        return timings;
    }
    impl_->occluded.store(false, std::memory_order_release);

    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        timings.device_lost = true;
        (void)impl_->device.check_device_health();
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "IDXGISwapChain3::Present reported device removed/reset",
            static_cast<std::uint32_t>(hr)));
    }
    if (FAILED(hr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "IDXGISwapChain3::Present failed",
            static_cast<std::uint32_t>(hr)));
    }

    DXGI_FRAME_STATISTICS fs{};
    if (SUCCEEDED(sc->GetFrameStatistics(&fs))) {
        timings.frame_statistics_valid = true;
        timings.present_count = fs.PresentCount;
        timings.present_refresh_count = fs.PresentRefreshCount;
        timings.sync_refresh_count = fs.SyncRefreshCount;
        const std::uint64_t freq = core::MonotonicClock::frequency_hz();
        if (freq > 0 && fs.SyncQPCTime.QuadPart > 0) {
            const auto ticks = static_cast<std::uint64_t>(fs.SyncQPCTime.QuadPart);
            const std::uint64_t secs = ticks / freq;
            const std::uint64_t rem = ticks % freq;
            timings.observed_sync_qpc_ns = secs * 1'000'000'000ULL + (rem * 1'000'000'000ULL) / freq;
        }
    }

    return timings;
}

core::Status SwapchainPresenter::resize(
    std::uint32_t new_width,
    std::uint32_t new_height) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "SwapchainPresenter is shut down"));
    }
    if (new_width == 0 || new_height == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "SwapchainPresenter::resize requires non-zero width and height"));
    }

    // Step 1: Signal a fresh flush epoch AFTER any prior DXGI Present() and wait strictly outside locks
    // so both submitted command lists AND DXGI's internal Present() GPU work are 100% idle!
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->shut_down) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "SwapchainPresenter is shut down"));
        }
    }
    if (auto flush_ep = impl_->direct_queue.signal_epoch(); flush_ep.has_value()) {
        auto wait_st = impl_->direct_queue.wait_for_epoch_cpu(*flush_ep);
        if (!wait_st.has_value()) {
            return wait_st;
        }
    } else {
        auto wait_st = impl_->direct_queue.wait_for_idle_cpu();
        if (!wait_st.has_value()) {
            return wait_st;
        }
    }

    // Step 2: Release ALL back-buffer ComPtrs & RTVs BEFORE ResizeBuffers!
    std::lock_guard lock(impl_->mutex);
    if (impl_->shut_down) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "SwapchainPresenter is shut down"));
    }
    impl_->release_back_buffers_unlocked();

    if (!impl_->headless_offscreen && impl_->swapchain) {
        const HRESULT hr = impl_->swapchain->ResizeBuffers(
            impl_->buffer_count,
            new_width,
            new_height,
            static_cast<DXGI_FORMAT>(impl_->config.dxgi_format),
            impl_->swapchain_flags);
        if (FAILED(hr)) {
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                (void)impl_->device.check_device_health();
            }
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IDXGISwapChain3::ResizeBuffers failed",
                static_cast<std::uint32_t>(hr)));
        }
    }

    impl_->width = new_width;
    impl_->height = new_height;
    impl_->headless_index = 0;
    return impl_->acquire_swapchain_buffers_unlocked();
}

std::uint32_t SwapchainPresenter::width() const noexcept {
    if (!impl_) {
        return 0;
    }
    std::lock_guard lock(impl_->mutex);
    return impl_->width;
}

std::uint32_t SwapchainPresenter::height() const noexcept {
    if (!impl_) {
        return 0;
    }
    std::lock_guard lock(impl_->mutex);
    return impl_->height;
}

std::uint32_t SwapchainPresenter::buffer_count() const noexcept {
    return impl_ ? impl_->buffer_count : 0;
}

std::uint32_t SwapchainPresenter::dxgi_format() const noexcept {
    return impl_ ? impl_->config.dxgi_format : 0;
}

void* SwapchainPresenter::native_hwnd() const noexcept {
    return impl_ ? static_cast<void*>(impl_->hwnd) : nullptr;
}

IDXGISwapChain3* SwapchainPresenter::native_swapchain() const noexcept {
    return impl_ ? impl_->swapchain.Get() : nullptr;
}

void* SwapchainPresenter::frame_latency_waitable_handle() const noexcept {
    return impl_ ? static_cast<void*>(impl_->frame_latency_waitable) : nullptr;
}

core::Status SwapchainPresenter::save_rgba8_png(
    std::string_view file_path,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t row_pitch_bytes,
    std::span<const std::byte> rgba8_pixels) noexcept {
    if (file_path.empty() || width == 0 || height == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "save_rgba8_png requires non-empty path and non-zero dimensions"));
    }
    const std::uint64_t tight_row = static_cast<std::uint64_t>(width) * 4ULL;
    if (row_pitch_bytes < tight_row) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "save_rgba8_png row_pitch_bytes < width * 4"));
    }
    const std::uint64_t required_src =
        static_cast<std::uint64_t>(height - 1u) * static_cast<std::uint64_t>(row_pitch_bytes) +
        tight_row;
    if (rgba8_pixels.size() < required_src) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "save_rgba8_png pixel span is smaller than required image size"));
    }

    try {
        const std::filesystem::path out_path(file_path);
        if (out_path.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(out_path.parent_path(), ec);
        }

        const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool should_uninit = SUCCEEDED(co_hr);
        if (FAILED(co_hr) && co_hr != RPC_E_CHANGED_MODE) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "CoInitializeEx failed for WIC PNG encoding",
                static_cast<std::uint32_t>(co_hr)));
        }
        auto uninit_guard = core::make_scope_exit([should_uninit]() noexcept {
            if (should_uninit) {
                CoUninitialize();
            }
        });

        ComPtr<IWICImagingFactory> factory;
        HRESULT hr = CoCreateInstance(
            CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        if (FAILED(hr)) {
            hr = CoCreateInstance(
                CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        }
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "CoCreateInstance(IWICImagingFactory) failed",
                static_cast<std::uint32_t>(hr)));
        }

        ComPtr<IWICStream> stream;
        hr = factory->CreateStream(&stream);
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IWICImagingFactory::CreateStream failed",
                static_cast<std::uint32_t>(hr)));
        }

        const std::wstring wpath = out_path.wstring();
        hr = stream->InitializeFromFilename(wpath.c_str(), GENERIC_WRITE);
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IWICStream::InitializeFromFilename failed",
                static_cast<std::uint32_t>(hr)));
        }

        ComPtr<IWICBitmapEncoder> encoder;
        hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IWICImagingFactory::CreateEncoder(PNG) failed",
                static_cast<std::uint32_t>(hr)));
        }

        hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IWICBitmapEncoder::Initialize failed",
                static_cast<std::uint32_t>(hr)));
        }

        ComPtr<IWICBitmapFrameEncode> frame;
        hr = encoder->CreateNewFrame(&frame, nullptr);
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IWICBitmapEncoder::CreateNewFrame failed",
                static_cast<std::uint32_t>(hr)));
        }

        hr = frame->Initialize(nullptr);
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IWICBitmapFrameEncode::Initialize failed",
                static_cast<std::uint32_t>(hr)));
        }

        hr = frame->SetSize(width, height);
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IWICBitmapFrameEncode::SetSize failed",
                static_cast<std::uint32_t>(hr)));
        }

        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppRGBA;
        hr = frame->SetPixelFormat(&fmt);
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IWICBitmapFrameEncode::SetPixelFormat failed",
                static_cast<std::uint32_t>(hr)));
        }

        const bool convert_bgra = (fmt == GUID_WICPixelFormat32bppBGRA) || (fmt == GUID_WICPixelFormat32bppBGR);
        std::vector<BYTE> tight_buf(static_cast<std::size_t>(tight_row * height));
        for (std::uint32_t y = 0; y < height; ++y) {
            const auto* src_row = reinterpret_cast<const BYTE*>(
                rgba8_pixels.data() + static_cast<std::size_t>(y) * row_pitch_bytes);
            BYTE* dst_row = tight_buf.data() + static_cast<std::size_t>(y) * tight_row;
            if (!convert_bgra) {
                std::memcpy(dst_row, src_row, static_cast<std::size_t>(tight_row));
            } else {
                for (std::uint32_t x = 0; x < width; ++x) {
                    dst_row[x * 4u + 0u] = src_row[x * 4u + 2u];
                    dst_row[x * 4u + 1u] = src_row[x * 4u + 1u];
                    dst_row[x * 4u + 2u] = src_row[x * 4u + 0u];
                    dst_row[x * 4u + 3u] = src_row[x * 4u + 3u];
                }
            }
        }

        hr = frame->WritePixels(
            height,
            static_cast<UINT>(tight_row),
            static_cast<UINT>(tight_buf.size()),
            tight_buf.data());
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IWICBitmapFrameEncode::WritePixels failed",
                static_cast<std::uint32_t>(hr)));
        }

        hr = frame->Commit();
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IWICBitmapFrameEncode::Commit failed",
                static_cast<std::uint32_t>(hr)));
        }

        hr = encoder->Commit();
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "IWICBitmapEncoder::Commit failed",
                static_cast<std::uint32_t>(hr)));
        }

        return {};
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "exception encoding WIC PNG"));
    }
}

core::Status SwapchainPresenter::capture_resource_to_png(
    D3d12DeviceContext& device,
    GpuMemoryManager& gpu_memory,
    GpuQueueContext& direct_queue,
    CommandContextPool& command_pool,
    ID3D12Resource* src_texture,
    std::uint32_t width,
    std::uint32_t height,
    GpuResourceState current_state,
    std::string_view file_path) noexcept {
    if (src_texture == nullptr || width == 0 || height == 0 || file_path.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid arguments to SwapchainPresenter::capture_resource_to_png"));
    }

    const D3D12_RESOURCE_DESC tex_desc = src_texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT num_rows = 0;
    UINT64 row_size = 0;
    UINT64 total_bytes = 0;
    device.native_device()->GetCopyableFootprints(
        &tex_desc, 0, 1, 0, &fp, &num_rows, &row_size, &total_bytes);
    if (total_bytes == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "GetCopyableFootprints returned 0 bytes"));
    }

    GpuBufferDesc rb_desc{};
    rb_desc.size = core::ByteSize{total_bytes};
    rb_desc.domain = GpuHeapDomain::Readback;
    rb_desc.use_placed_suballocation = false;
    rb_desc.debug_name = "png_capture_readback";
    auto rb_id = gpu_memory.create_buffer(rb_desc);
    if (!rb_id.has_value()) {
        return std::unexpected(rb_id.error());
    }

    std::uint64_t submitted_epoch = 0;
    bool wait_succeeded = false;
    auto rb_guard = core::make_scope_exit([&]() noexcept {
        if (submitted_epoch != 0 && !wait_succeeded) {
            const memory::FenceDependency dep{direct_queue.domain_id(), submitted_epoch};
            (void)gpu_memory.retire_resource(*rb_id, std::span<const memory::FenceDependency>{&dep, 1});
        } else {
            (void)gpu_memory.retire_resource(*rb_id, {});
        }
    });

    auto rb_info = gpu_memory.query_resource(*rb_id);
    if (!rb_info.has_value() || rb_info->resource == nullptr || rb_info->mapped_cpu_ptr == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "failed to query readback buffer for PNG capture"));
    }

    auto lease = command_pool.acquire_context(GpuQueueType::Direct, false);
    if (!lease.has_value()) {
        return std::unexpected(lease.error());
    }

    auto& rec = lease->recorder();
    if (current_state != GpuResourceState::CopySource) {
        rec.transition_resource(src_texture, current_state, GpuResourceState::CopySource);
    }

    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = rb_info->resource;
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst_loc.PlacedFootprint = fp;

    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = src_texture;
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src_loc.SubresourceIndex = 0;

    rec.copy_texture_region(dst_loc, 0, 0, 0, src_loc, nullptr);

    if (current_state != GpuResourceState::CopySource) {
        rec.transition_resource(src_texture, GpuResourceState::CopySource, current_state);
    }

    auto tk = command_pool.submit_and_recycle(std::move(*lease), direct_queue);
    if (!tk.has_value()) {
        return std::unexpected(tk.error());
    }
    submitted_epoch = tk->epoch;

    auto wait_st = direct_queue.wait_for_epoch_cpu(tk->epoch);
    if (!wait_st.has_value()) {
        return wait_st;
    }
    wait_succeeded = true;

    return save_rgba8_png(
        file_path,
        width,
        height,
        fp.Footprint.RowPitch,
        std::span<const std::byte>{rb_info->mapped_cpu_ptr, static_cast<std::size_t>(total_bytes)});
}

core::Status SwapchainPresenter::shutdown() noexcept {
    if (!impl_) {
        return {};
    }

    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->shut_down) {
            return {};
        }
    }

    // Signal a fresh flush epoch AFTER any prior DXGI Present() and wait strictly outside locks!
    core::Status drain_st{};
    if (auto flush_ep = impl_->direct_queue.signal_epoch(); flush_ep.has_value()) {
        drain_st = impl_->direct_queue.wait_for_epoch_cpu(*flush_ep);
    } else {
        drain_st = impl_->direct_queue.wait_for_idle_cpu();
    }

    std::lock_guard lock(impl_->mutex);
    if (impl_->shut_down) {
        return drain_st;
    }
    impl_->shut_down = true;
    impl_->release_back_buffers_unlocked();
    impl_->swapchain.Reset();

    if (impl_->frame_latency_waitable != nullptr) {
        CloseHandle(impl_->frame_latency_waitable);
        impl_->frame_latency_waitable = nullptr;
    }
    if (impl_->owns_hwnd && impl_->hwnd != nullptr) {
        SetWindowLongPtrW(impl_->hwnd, GWLP_USERDATA, 0);
        DestroyWindow(impl_->hwnd);
        impl_->hwnd = nullptr;
        impl_->owns_hwnd = false;
    }
    return drain_st;
}

}  // namespace pz::graphics
