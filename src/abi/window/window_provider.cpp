// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-057 / M11-A spec section 2.4: USER32/GDI32 window provider.
//
// Design notes (clean-room, from public Win32 documentation):
//  * Guest classes are registered with the host using a provider trampoline as the window
//    procedure; the guest WNDPROC is kept in the provider's tables and called through
//    CallWindowProc. This lets the provider observe window creation/destruction, detach guest
//    code before teardown, and destroy windows on their owner thread at guest exit.
//  * The guest's HINSTANCE (its image base) is passed to the host unchanged. Empirically
//    (Windows 11, 10.0.26300) RegisterClassEx/CreateWindowEx accept a non-OS-loaded module
//    base; CREATESTRUCT::hInstance and GWLP_HINSTANCE report the value the guest passed.
//  * Headless mode strips WS_VISIBLE and never forwards show/activate/focus requests. Hidden
//    windows never receive WM_PAINT from the host, so GetMessage/PeekMessage synthesize it for
//    windows the guest has shown and not validated, only when no other message is retrievable.
//
// Lock level 5.6 (leaf): State::mu is never held across guest code, host calls that dispatch
// messages, or waits.
//
// Guest exit inside a callback (ADR-055): the runtime ends a guest thread by restoring a context
// captured in the thread's host base frame, so every frame above it - including provider frames
// that called into the guest (window procedures reached through CreateWindowEx, SendMessage,
// DispatchMessage, DestroyWindow, ...) - is abandoned without running destructors. No provider
// frame that can reach guest code therefore owns anything: the State reference a call needs is
// pinned in thread-local storage (released when the thread's outermost provider call returns,
// when the thread ends, or when a later call finds the earlier frames abandoned), and per-call
// bookkeeping (window reservations) lives in State keyed by thread. Each provider call records a
// frame marker (the address of its return address); a later call whose marker is not below a
// recorded one proves that frame abandoned, because a live caller frame always lies above (at a
// higher address than) the frames it calls.

#include "pz/abi/window_provider.hpp"

#include <windows.h>

#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/log.hpp"
#include "pz/exec/host_imports.hpp"
#include "../core/blocking_mark.hpp"  // V3B-20: the message waits are blocking points

namespace pz::abi {

namespace {

constexpr std::string_view kSubsystem = "abi.window";
constexpr std::string_view kUser32 = "USER32.dll";
constexpr std::string_view kGdi32 = "GDI32.dll";

constexpr WPARAM kWakeCookie = static_cast<WPARAM>(0x505A57414B45ULL);     // "PZWAKE"
constexpr WPARAM kDestroyCookie = static_cast<WPARAM>(0x505A44455354ULL);  // "PZDEST"
constexpr LRESULT kDestroyAck = static_cast<LRESULT>(0x505A4F4BULL);

std::atomic<UINT> g_wake_msg{0};
std::atomic<UINT> g_destroy_msg{0};

void diag(std::string_view detail, core::ErrorCategory ec = core::ErrorCategory::UnsupportedFeature,
          std::uint64_t code = 0) noexcept {
    core::CompatibilityDiagnostics::instance().record(
        core::DiagnosticCategory::UnsupportedGraphicsCommandOrState, ec, kSubsystem, detail, code);
}

[[nodiscard]] std::string narrow(const wchar_t* w, std::size_t max_chars) noexcept {
    std::string out;
    if (w == nullptr) {
        return out;
    }
    try {
        std::size_t len = 0;
        while (len < max_chars && w[len] != L'\0') {
            ++len;
        }
        if (len == 0) {
            return out;
        }
        const int need = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
        if (need <= 0) {
            return out;
        }
        out.resize(static_cast<std::size_t>(need));
        WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), out.data(), need, nullptr, nullptr);
    } catch (...) {
        out.clear();
    }
    return out;
}

[[nodiscard]] std::string bounded(const char* s, std::size_t max_chars) noexcept {
    std::string out;
    if (s == nullptr) {
        return out;
    }
    try {
        std::size_t len = 0;
        while (len < max_chars && s[len] != '\0') {
            ++len;
        }
        out.assign(s, len);
    } catch (...) {
        out.clear();
    }
    return out;
}

[[nodiscard]] bool is_special_hwnd(HWND h) noexcept {
    return h == HWND_BROADCAST || h == HWND_MESSAGE || h == HWND_TOP || h == HWND_BOTTOM ||
           h == HWND_TOPMOST || h == HWND_NOTOPMOST;
}

}  // namespace

struct WindowProvider::State {
    struct ClassRecord {
        ATOM atom{0};
        HINSTANCE hinstance{nullptr};
        bool unicode{true};
        WNDPROC guest_proc{nullptr};
        UINT style{0};
    };

    struct WindowRecord {
        HWND hwnd{nullptr};
        HWND parent{nullptr};
        DWORD owner_tid{0};
        bool unicode{true};
        bool guest_class{false};   // Created from a class registered through this provider.
        WNDPROC guest_proc{nullptr};
        WNDPROC host_proc_saved{nullptr};  // Original host proc of a subclassed system window.
        UINT class_style{0};
        bool shown{false};
        bool dirty{false};
        bool iconic{false};
        bool maximized{false};
        std::uint64_t paint_seq{0};
    };

    struct ThreadRecord {
        DWORD tid{0};
        HANDLE handle{nullptr};
        std::uint32_t reserved_windows{0};  // CreateWindowEx calls of this thread in flight.
    };

    State() noexcept { g_live_states.fetch_add(1u, std::memory_order_relaxed); }
    ~State() { g_live_states.fetch_sub(1u, std::memory_order_relaxed); }
    State(const State&) = delete;
    State& operator=(const State&) = delete;

    static inline std::atomic<std::uint32_t> g_live_states{0};

    WindowProviderConfig cfg{};

    mutable std::mutex mu{};
    // Incremented by every on_guest_process_exit: reservations recorded by frames of an earlier
    // attachment are ignored when those frames are later found abandoned.
    std::uint64_t generation{1};
    bool attached{false};
    bool exiting{false};
    GuestProcessServices* process{nullptr};
    ImportLedgerSink* ledger{nullptr};
    WindowMode mode{WindowMode::Headless};
    HANDLE exit_event{nullptr};
    std::uintptr_t guest_base{0};

    std::unordered_map<HWND, WindowRecord> windows{};
    std::uint32_t reserved_windows{0};
    std::vector<ClassRecord> classes{};
    std::uint32_t reserved_classes{0};
    std::vector<ThreadRecord> threads{};

    HWND foreground{nullptr};
    HWND active{nullptr};
    HWND focus{nullptr};
    HCURSOR cursor{nullptr};
    int cursor_display_count{0};
    std::uint64_t paint_counter{0};

    // The in-game overlay holds the keyboard and the mouse (set_input_withheld): see trampoline_proc.
    std::atomic<bool> input_withheld{false};
    std::atomic<std::uint64_t> input_messages_withheld{0};

    std::atomic<std::uint64_t> classes_registered{0};
    std::atomic<std::uint64_t> classes_unregistered{0};
    std::atomic<std::uint64_t> windows_created{0};
    std::atomic<std::uint64_t> windows_destroyed{0};
    std::atomic<std::uint64_t> synthesized_paints{0};
    std::atomic<std::uint64_t> callback_boundary_faults{0};
    std::atomic<std::uint64_t> quota_rejections{0};
    std::atomic<std::uint64_t> rejected_calls{0};
    std::atomic<std::uint64_t> message_boxes_suppressed{0};
    std::atomic<std::uint64_t> exit_cancellations{0};
    std::atomic<std::uint64_t> leaked_at_exit{0};
    std::atomic<std::uint64_t> abandoned_frames{0};
    std::atomic<std::uint64_t> untracked_frames{0};
    std::atomic<std::uint64_t> thread_teardowns{0};
    std::atomic<std::uint64_t> stale_records_pruned{0};
    std::atomic<std::uint32_t> pinned_threads{0};

    [[nodiscard]] bool headless() const noexcept { return mode == WindowMode::Headless; }

    [[nodiscard]] bool exit_requested() const noexcept {
        return exit_event != nullptr && WaitForSingleObject(exit_event, 0) == WAIT_OBJECT_0;
    }

    // --- Unlocked helpers (caller holds mu) -------------------------------------------------
    [[nodiscard]] WindowRecord* find_locked(HWND h) noexcept {
        const auto it = windows.find(h);
        return it == windows.end() ? nullptr : &it->second;
    }
    [[nodiscard]] const WindowRecord* find_locked(HWND h) const noexcept {
        const auto it = windows.find(h);
        return it == windows.end() ? nullptr : &it->second;
    }
    [[nodiscard]] ClassRecord* find_class_locked(ATOM atom) noexcept {
        for (auto& c : classes) {
            if (c.atom == atom) {
                return &c;
            }
        }
        return nullptr;
    }
    // Effective visibility: the window and every tracked ancestor are shown.
    [[nodiscard]] bool effectively_shown_locked(const WindowRecord& rec) const noexcept {
        const WindowRecord* cur = &rec;
        for (std::uint32_t depth = 0; depth < 64u && cur != nullptr; ++depth) {
            if (!cur->shown) {
                return false;
            }
            if (cur->parent == nullptr) {
                return true;
            }
            cur = find_locked(cur->parent);
        }
        return true;
    }
    [[nodiscard]] bool is_descendant_locked(const WindowRecord& rec, HWND ancestor) const noexcept {
        const WindowRecord* cur = &rec;
        for (std::uint32_t depth = 0; depth < 64u && cur != nullptr; ++depth) {
            if (cur->hwnd == ancestor) {
                return true;
            }
            if (cur->parent == nullptr) {
                return false;
            }
            cur = find_locked(cur->parent);
        }
        return false;
    }
    [[nodiscard]] HWND top_level_locked(HWND h) const noexcept {
        const WindowRecord* cur = find_locked(h);
        for (std::uint32_t depth = 0; depth < 64u && cur != nullptr; ++depth) {
            if (cur->parent == nullptr) {
                return cur->hwnd;
            }
            const WindowRecord* next = find_locked(cur->parent);
            if (next == nullptr) {
                return cur->hwnd;
            }
            cur = next;
        }
        return h;
    }

    void forget_window_locked(HWND h) noexcept {
        if (windows.erase(h) != 0u) {
            windows_destroyed.fetch_add(1u, std::memory_order_relaxed);
        }
        if (foreground == h) foreground = nullptr;
        if (active == h) active = nullptr;
        if (focus == h) focus = nullptr;
    }

    [[nodiscard]] ThreadRecord* find_thread_locked(DWORD tid) noexcept {
        for (auto& t : threads) {
            if (t.tid == tid) {
                return &t;
            }
        }
        return nullptr;
    }

    [[nodiscard]] bool thread_owns_windows_locked(DWORD tid) const noexcept {
        for (const auto& [h, rec] : windows) {
            if (rec.owner_tid == tid) {
                return true;
            }
        }
        return false;
    }

    // Drops owner-thread records that own nothing (no window, no reservation). Keeps the table
    // bounded by max_windows: every remaining record owns a window or a reservation.
    void prune_idle_threads_locked() noexcept {
        for (auto it = threads.begin(); it != threads.end();) {
            if (it->reserved_windows == 0u && !thread_owns_windows_locked(it->tid)) {
                if (it->handle != nullptr) {
                    CloseHandle(it->handle);
                }
                it = threads.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Registers the calling thread as a window owner (duplicated handle for liveness checks).
    // Returns nullptr when the bounded table cannot take the thread.
    [[nodiscard]] ThreadRecord* note_owner_thread_locked() noexcept {
        const DWORD tid = GetCurrentThreadId();
        if (ThreadRecord* t = find_thread_locked(tid); t != nullptr) {
            return t;
        }
        if (threads.size() >= cfg.max_windows) {
            prune_idle_threads_locked();
            if (threads.size() >= cfg.max_windows) {
                return nullptr;
            }
        }
        HANDLE dup = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &dup,
                            SYNCHRONIZE | THREAD_QUERY_LIMITED_INFORMATION, FALSE, 0) == 0) {
            dup = nullptr;
        }
        try {
            threads.push_back(ThreadRecord{tid, dup, 0u});
            return &threads.back();
        } catch (...) {
            if (dup != nullptr) {
                CloseHandle(dup);
            }
            return nullptr;
        }
    }

    // Releases one window reservation of `tid` taken under attachment `gen` (no-op for a reservation
    // of an earlier attachment: on_guest_process_exit already discarded it).
    void release_reservation_locked(DWORD tid, std::uint64_t gen) noexcept {
        if (gen != generation) {
            return;
        }
        if (ThreadRecord* t = find_thread_locked(tid); t != nullptr && t->reserved_windows != 0u) {
            --t->reserved_windows;
            if (reserved_windows != 0u) {
                --reserved_windows;
            }
        }
    }

    // Reconciles records left behind by threads that ended or by guest frames that were abandoned
    // (a window record whose host window is gone; reservations of a thread that has ended).
    void prune_stale_locked() noexcept {
        for (auto it = windows.begin(); it != windows.end();) {
            DWORD pid = 0;
            const bool gone = IsWindow(it->first) == FALSE ||
                              GetWindowThreadProcessId(it->first, &pid) != it->second.owner_tid ||
                              pid != GetCurrentProcessId();
            if (gone) {
                const HWND h = it->first;
                it = windows.erase(it);
                windows_destroyed.fetch_add(1u, std::memory_order_relaxed);
                stale_records_pruned.fetch_add(1u, std::memory_order_relaxed);
                if (foreground == h) foreground = nullptr;
                if (active == h) active = nullptr;
                if (focus == h) focus = nullptr;
            } else {
                ++it;
            }
        }
        for (auto& t : threads) {
            // Zero-timeout liveness poll (not a blocking wait).
            if (t.reserved_windows != 0u && t.handle != nullptr && WaitForSingleObject(t.handle, 0) == WAIT_OBJECT_0) {
                reserved_windows = reserved_windows >= t.reserved_windows ? reserved_windows - t.reserved_windows : 0u;
                t.reserved_windows = 0;
                stale_records_pruned.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        prune_idle_threads_locked();
    }
    [[nodiscard]] bool owner_thread_alive_locked(DWORD tid) const noexcept {
        for (const auto& t : threads) {
            if (t.tid == tid) {
                return t.handle != nullptr && WaitForSingleObject(t.handle, 0) == WAIT_TIMEOUT;
            }
        }
        return false;
    }
};

namespace {

using State = WindowProvider::State;

// Process-wide active provider (guest imports are context-free function pointers).
SRWLOCK g_active_lock = SRWLOCK_INIT;
std::shared_ptr<State>* g_active_slot = nullptr;  // Guarded by g_active_lock; heap-held to avoid
                                                  // static destruction order issues.

[[nodiscard]] std::shared_ptr<State> active_state() noexcept {
    AcquireSRWLockShared(&g_active_lock);
    std::shared_ptr<State> out = (g_active_slot != nullptr) ? *g_active_slot : nullptr;
    ReleaseSRWLockShared(&g_active_lock);
    return out;
}

[[nodiscard]] bool set_active_state(const std::shared_ptr<State>& st) noexcept {
    AcquireSRWLockExclusive(&g_active_lock);
    bool ok = true;
    if (g_active_slot == nullptr) {
        g_active_slot = new (std::nothrow) std::shared_ptr<State>();
    }
    if (g_active_slot == nullptr) {
        ok = false;
    } else if (st != nullptr && *g_active_slot != nullptr && *g_active_slot != st) {
        ok = false;
    } else {
        *g_active_slot = st;
    }
    ReleaseSRWLockExclusive(&g_active_lock);
    return ok;
}

void clear_active_state(const State* expected) noexcept {
    AcquireSRWLockExclusive(&g_active_lock);
    if (g_active_slot != nullptr && g_active_slot->get() == expected) {
        g_active_slot->reset();
    }
    ReleaseSRWLockExclusive(&g_active_lock);
}

[[nodiscard]] const State* active_state_raw() noexcept {
    AcquireSRWLockShared(&g_active_lock);
    const State* out = (g_active_slot != nullptr) ? g_active_slot->get() : nullptr;
    ReleaseSRWLockShared(&g_active_lock);
    return out;
}

// --- Per-thread provider call frames (see the file header) ------------------------------------

constexpr std::uint32_t kMaxTrackedFrames = 256u;

struct OpenFrame {
    std::uintptr_t marker;
    std::uint64_t reservation_generation;  // 0: the frame holds no window reservation.
};

void release_pin(std::shared_ptr<State>& pin) noexcept {
    if (pin != nullptr) {
        pin->pinned_threads.fetch_sub(1u, std::memory_order_relaxed);
        pin.reset();  // May destroy State: no lock is held here.
    }
}

struct ThreadCalls {
    std::shared_ptr<State> pin{};  // The State the thread's open frames use.
    std::uint32_t depth{0};
    OpenFrame frames[kMaxTrackedFrames]{};

    ThreadCalls() noexcept = default;
    ThreadCalls(const ThreadCalls&) = delete;
    ThreadCalls& operator=(const ThreadCalls&) = delete;
    // Thread end: every frame still recorded was abandoned (the thread was ended from inside a
    // guest callback); their reservations are released and the State reference dropped.
    ~ThreadCalls() {
        pop_to(~static_cast<std::uintptr_t>(0u), 0u);
        release_pin(pin);
    }

    // Pops every frame at or below `marker`. Frames strictly below `self_marker` (or all of them
    // when self_marker is 0) are counted as abandoned; their reservations are released.
    void pop_to(std::uintptr_t marker, std::uintptr_t self_marker) noexcept {
        while (depth > 0u && frames[depth - 1u].marker <= marker) {
            const OpenFrame f = frames[--depth];
            const bool self = self_marker != 0u && f.marker == self_marker;
            if (pin != nullptr) {
                if (!self) {
                    pin->abandoned_frames.fetch_add(1u, std::memory_order_relaxed);
                }
                if (f.reservation_generation != 0u) {
                    std::lock_guard lk(pin->mu);
                    pin->release_reservation_locked(GetCurrentThreadId(), f.reservation_generation);
                }
            }
            if (self) {
                break;
            }
        }
    }
};

thread_local ThreadCalls t_calls;

// The address of the caller's return-address slot: strictly decreasing with call depth.
#define PZ_FRAME_MARKER reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress())

// One provider call. Owns nothing that must be released when the call returns: if the frame is
// abandoned, the record it left is reconciled by the next call on the thread, by thread end, or
// by on_guest_thread_exit. Create it only in entry points (never in a helper another entry point
// calls), with PZ_FRAME_MARKER evaluated in that entry point.
class CallScope {
public:
    explicit CallScope(std::uintptr_t marker) noexcept : marker_(marker) {
        ThreadCalls& tc = t_calls;
        tc.pop_to(marker_, 0u);  // Anything recorded at or below this frame was abandoned.
        if (tc.depth == 0u) {
            if (tc.pin.get() != active_state_raw()) {
                release_pin(tc.pin);
                tc.pin = active_state();
                if (tc.pin != nullptr) {
                    tc.pin->pinned_threads.fetch_add(1u, std::memory_order_relaxed);
                }
            }
            st_ = tc.pin.get();
        } else {
            // Nested in an open frame: only the State those frames pinned is guaranteed alive.
            st_ = (tc.pin.get() == active_state_raw()) ? tc.pin.get() : nullptr;
        }
        if (tc.pin != nullptr && tc.depth < kMaxTrackedFrames) {
            index_ = tc.depth;
            tc.frames[tc.depth++] = OpenFrame{marker_, 0u};
            pushed_ = true;
        } else if (tc.depth == 0u) {
            release_pin(tc.pin);
        } else if (st_ != nullptr) {
            // Deeper than the frame record: the call works; it just leaves no frame record (see
            // hold_reservation_locked).
            st_->untracked_frames.fetch_add(1u, std::memory_order_relaxed);
        }
    }

    ~CallScope() {
        ThreadCalls& tc = t_calls;
        if (pushed_) {
            tc.pop_to(marker_, marker_);
        }
        if (tc.depth == 0u) {
            release_pin(tc.pin);
        }
    }

    CallScope(const CallScope&) = delete;
    CallScope& operator=(const CallScope&) = delete;

    [[nodiscard]] State* state() const noexcept { return st_; }

    // Records a window reservation on this frame (caller holds st->mu and has incremented the
    // counters). A frame nested deeper than kMaxTrackedFrames has no record: its reservation is
    // then kept on the thread record only. That is sufficient, because a frame can only be
    // abandoned by the end of its thread (ADR-055), and a thread's reservations are released by
    // on_guest_thread_exit, by thread-end pruning and by on_guest_process_exit; the frame record
    // only lets them be released earlier (by the next call / thread-local destruction).
    void hold_reservation_locked(std::uint64_t generation) noexcept {
        if (pushed_) {
            t_calls.frames[index_].reservation_generation = generation;
        }
    }
    void drop_reservation_locked() noexcept {
        if (pushed_) {
            t_calls.frames[index_].reservation_generation = 0u;
        }
    }

private:
    std::uintptr_t marker_{0};
    std::uint32_t index_{0};
    bool pushed_{false};
    State* st_{nullptr};
};

void ensure_private_messages() noexcept {
    if (g_wake_msg.load(std::memory_order_acquire) == 0u) {
        g_wake_msg.store(RegisterWindowMessageW(L"ProjectZero.Abi.Window.Wake.v1"), std::memory_order_release);
    }
    if (g_destroy_msg.load(std::memory_order_acquire) == 0u) {
        g_destroy_msg.store(RegisterWindowMessageW(L"ProjectZero.Abi.Window.Destroy.v1"), std::memory_order_release);
    }
}

[[nodiscard]] bool is_wake_message(const MSG& m) noexcept {
    const UINT wake = g_wake_msg.load(std::memory_order_relaxed);
    return wake != 0u && m.message == wake && m.wParam == kWakeCookie;
}

template <bool W>
LRESULT host_def_window_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) noexcept {
    if constexpr (W) {
        return DefWindowProcW(h, m, wp, lp);
    } else {
        return DefWindowProcA(h, m, wp, lp);
    }
}

// Not noexcept: a C++ exception a guest window procedure throws on a same-thread send (a direct,
// user-mode call natively) propagates to the guest frames above, as natively (D-5).
template <bool W>
LRESULT host_send_message(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if constexpr (W) {
        return SendMessageW(h, m, wp, lp);
    } else {
        return SendMessageA(h, m, wp, lp);
    }
}

LRESULT send_for_window(bool unicode, HWND h, UINT m, WPARAM wp, LPARAM lp) noexcept {
    return unicode ? host_send_message<true>(h, m, wp, lp) : host_send_message<false>(h, m, wp, lp);
}

// Delivers a message that Windows sends from kernel mode (UpdateWindow's WM_PAINT, ShowWindow's
// WM_SHOWWINDOW) but that headless mode synthesizes with a same-thread SendMessage, which calls the
// window procedure directly in user mode. A frame of this function between a trampoline and the
// guest is therefore a kernel-callback boundary for the trampoline's fault guard (D-5): it is
// found by its code range during the guard's virtual unwind. Never inlined, and never a tail call
// (the counter update after the send keeps the frame on the stack while the guest runs).
thread_local std::uint32_t t_emulated_kernel_sends = 0;

__declspec(noinline) LRESULT send_as_kernel_callback(bool unicode, HWND h, UINT m, WPARAM wp, LPARAM lp) noexcept {
    ++t_emulated_kernel_sends;
    const LRESULT r = send_for_window(unicode, h, m, wp, lp);
    --t_emulated_kernel_sends;
    return r;
}

// Posts a private wake message so a thread blocked in our GetMessage re-evaluates paint state.
void wake_owner_if_foreign(HWND h, DWORD owner_tid) noexcept {
    if (owner_tid != 0u && owner_tid != GetCurrentThreadId()) {
        const UINT wake = g_wake_msg.load(std::memory_order_relaxed);
        if (wake != 0u) {
            PostMessageW(h, wake, kWakeCookie, 0);
        }
    }
}

// --- Guest faults inside window procedures (D-5, W2B-14) ---------------------------------------
//
// Natively an exception that leaves a window procedure entered through a kernel callback
// (ntdll!KiUserCallbackDispatcher: WM_PAINT dispatched from the queue, UpdateWindow, SetWindowPos,
// CreateWindowEx, a SendMessage made inside such a callback, ...) is not propagated across the
// kernel transition: the process's unhandled-exception filter is consulted with the original
// exception and the process then ends with STATUS_FATAL_USER_CALLBACK_EXCEPTION (measured on
// Windows 11 10.0.26300, see the D-5 report). In the host that would end the host process. An
// exception that leaves a window procedure called directly in user mode (DispatchMessage of a
// posted message, a same-thread SendMessage outside a kernel callback) propagates normally to the
// guest frames above, which may handle it.
//
// The trampoline therefore calls the guest window procedure under an SEH filter that virtually
// unwinds from the exception context past the trampoline frame and classifies the first frame
// that decides where the exception goes:
//   * a frame in ntdll!KiUserCallbackDispatcher, or in send_as_kernel_callback (a message the
//     provider delivers where Windows would deliver it from kernel mode): a kernel-callback
//     boundary. The guest fault filter is applied exactly as on the base-frame path; unless it
//     continues execution, the guest thread and process end with
//     STATUS_FATAL_USER_CALLBACK_EXCEPTION (the fault record keeps the original code and address)
//     through the ADR-055 anchored exit path, and the host survives.
//   * a frame in the guest image: the exception continues unchanged; a guest handler further up
//     still sees it, and if it passes further guest frames to an outer trampoline, that trampoline
//     judges it again from its own frame.
//   * any other frame (USER32, NTDLL, other system code, and host frames of the provider or the
//     runtime, e.g. pz_SendMessageW / pz_UpdateWindow and the non-inlined send helpers between
//     send_as_kernel_callback and USER32 in unoptimised builds): skipped.
// Anything the unwind cannot prove (no unwind progress, a frame outside the thread's stack, the
// step limit) leaves the exception unchanged.
constexpr DWORD kFatalUserCallbackException = 0xC000041DUL;  // STATUS_FATAL_USER_CALLBACK_EXCEPTION
constexpr std::uint32_t kMaxGuardUnwindSteps = 512u;

struct CodeRange {
    std::atomic<std::uintptr_t> lo{0};
    std::atomic<std::uintptr_t> hi{0};
    [[nodiscard]] bool contains(std::uintptr_t pc) const noexcept {
        const std::uintptr_t l = lo.load(std::memory_order_acquire);
        return l != 0u && pc >= l && pc < hi.load(std::memory_order_relaxed);
    }
    void set(std::uintptr_t l, std::uintptr_t h) noexcept {
        hi.store(h, std::memory_order_relaxed);
        lo.store(l, std::memory_order_release);
    }
};

CodeRange g_kernel_callback_dispatcher{};  // ntdll!KiUserCallbackDispatcher.
CodeRange g_emulated_kernel_send{};        // send_as_kernel_callback.


// True if [p, p + n) lies in one committed, readable region (a system call; no user-mode lock).
[[nodiscard]] bool readable(std::uintptr_t p, std::size_t n) noexcept {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(p), &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u || mbi.Protect == 0u) {
        return false;
    }
    const auto end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return p + n >= p && p + n <= end;
}

// Extent [base, base + SizeOfImage) of a mapped PE image, or 0 if `base` does not hold valid headers.
[[nodiscard]] std::uintptr_t image_end(std::uintptr_t base) noexcept {
    if (base == 0u || !readable(base, sizeof(IMAGE_DOS_HEADER))) {
        return 0u;
    }
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 4096 ||
        !readable(base + static_cast<std::uintptr_t>(dos->e_lfanew), sizeof(IMAGE_NT_HEADERS64))) {
        return 0u;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<std::uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return 0u;
    }
    return base + nt->OptionalHeader.SizeOfImage;
}

// The code range of the function containing `fn` (an incremental-linking jump thunk is followed).
void set_function_range(CodeRange& out, const void* fn) noexcept {
    auto pc = reinterpret_cast<std::uintptr_t>(fn);
    for (int hop = 0; hop < 2 && pc != 0u; ++hop) {
        const auto* code = reinterpret_cast<const unsigned char*>(pc);
        if (code[0] != 0xE9u) {
            break;  // Not a "jmp rel32" thunk.
        }
        std::int32_t rel = 0;
        std::memcpy(&rel, code + 1, sizeof(rel));
        pc = pc + 5u + static_cast<std::uintptr_t>(static_cast<std::intptr_t>(rel));
    }
    DWORD64 image_base = 0;
    const PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(static_cast<DWORD64>(pc), &image_base, nullptr);
    if (f != nullptr) {
        out.set(static_cast<std::uintptr_t>(image_base + f->BeginAddress),
                static_cast<std::uintptr_t>(image_base + f->EndAddress));
    }
}

// Process-wide constants, computed once (by attach) outside any SEH filter.
void init_fault_guard_ranges() noexcept {
    if (g_kernel_callback_dispatcher.lo.load(std::memory_order_acquire) == 0u) {
        if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"); ntdll != nullptr) {
            if (const FARPROC kucd = GetProcAddress(ntdll, "KiUserCallbackDispatcher"); kucd != nullptr) {
                set_function_range(g_kernel_callback_dispatcher, reinterpret_cast<const void*>(kucd));
            }
        }
    }
    if (g_emulated_kernel_send.lo.load(std::memory_order_acquire) == 0u) {
        set_function_range(g_emulated_kernel_send, reinterpret_cast<const void*>(&send_as_kernel_callback));
    }
}

enum class FaultRoute : std::uint8_t { Direct, KernelCallback, Unknown };

// Virtually unwinds a copy of the exception context until the frame above the trampoline frame
// (the frame whose return-address slot is `guard_marker`, i.e. call_guest_proc_guarded, and the
// trampoline that called it are skipped), then classifies frames as described above. Runs inside
// an SEH filter: no locks taken here, no allocation, reads only the thread's own stack.
[[nodiscard]] FaultRoute route_of_exception(const CONTEXT& at, std::uintptr_t guard_marker, std::uintptr_t guest_lo,
                                            std::uintptr_t guest_hi) noexcept {
    if (g_kernel_callback_dispatcher.lo.load(std::memory_order_acquire) == 0u) {
        return FaultRoute::Unknown;  // No boundary can be recognised: leave the exception alone.
    }
    ULONG_PTR stack_lo = 0;
    ULONG_PTR stack_hi = 0;
    GetCurrentThreadStackLimits(&stack_lo, &stack_hi);
    CONTEXT c = at;
    bool past_guard = false;
    bool past_trampoline = false;
    for (std::uint32_t step = 0; step < kMaxGuardUnwindSteps; ++step) {
        const auto pc = static_cast<std::uintptr_t>(c.Rip);
        const auto sp = static_cast<std::uintptr_t>(c.Rsp);
        if (pc == 0u || sp < stack_lo || sp >= stack_hi) {
            return FaultRoute::Unknown;
        }
        if (past_trampoline) {
            if (g_kernel_callback_dispatcher.contains(pc) || g_emulated_kernel_send.contains(pc)) {
                return FaultRoute::KernelCallback;
            }
            if (guest_lo != 0u && pc >= guest_lo && pc < guest_hi) {
                return FaultRoute::Direct;
            }
        }
        DWORD64 image_base = 0;
        const PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(static_cast<DWORD64>(pc), &image_base, nullptr);
        if (f == nullptr) {
            // Leaf function: the return address is on top of the stack.
            if (sp > stack_hi - sizeof(DWORD64)) {
                return FaultRoute::Unknown;
            }
            c.Rip = *reinterpret_cast<const DWORD64*>(sp);
            c.Rsp = static_cast<DWORD64>(sp + sizeof(DWORD64));
        } else {
            void* handler_data = nullptr;
            DWORD64 establisher = 0;
            (void)RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, static_cast<DWORD64>(pc), f, &c, &handler_data,
                                   &establisher, nullptr);
        }
        if (static_cast<std::uintptr_t>(c.Rsp) <= sp) {
            return FaultRoute::Unknown;  // No progress: unwind data cannot be trusted.
        }
        if (!past_guard) {
            past_guard = static_cast<std::uintptr_t>(c.Rsp) > guard_marker;  // Now in the trampoline.
        } else if (!past_trampoline) {
            past_trampoline = true;  // Now in the trampoline's caller.
        }
    }
    return FaultRoute::Unknown;
}

// Everything the guarded call needs; plain data (the guarded function cannot unwind objects).
struct GuestProcCall {
    WNDPROC proc;
    HWND hwnd;
    UINT msg;
    WPARAM wp;
    LPARAM lp;
    bool unicode;
    State* st;
    GuestProcessServices* process;
    std::uintptr_t marker;  // Return-address slot of call_guest_proc_guarded.
};

LONG guest_proc_fault_filter(EXCEPTION_POINTERS* ep, GuestProcCall* call) noexcept {
    if (ep == nullptr || ep->ExceptionRecord == nullptr || ep->ContextRecord == nullptr || call->process == nullptr) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const std::uintptr_t guest_lo = call->process->guest_image_base();
    const std::uintptr_t guest_hi = image_end(guest_lo);
    if (route_of_exception(*ep->ContextRecord, call->marker, guest_lo, guest_hi) != FaultRoute::KernelCallback) {
        return EXCEPTION_CONTINUE_SEARCH;  // Propagates as natively (or as before, if unproven).
    }
    // The exception is about to cross a kernel-callback boundary: the guest's unhandled-exception
    // filter is consulted first, as natively and as on the base-frame path. (If that filter ends
    // the process itself - ExitProcess, terminate - it does not return here.)
    if (call->st != nullptr) {
        call->st->callback_boundary_faults.fetch_add(1u, std::memory_order_relaxed);
    }
    const std::int32_t verdict = call->process->filter_guest_fault(ep);
    if (verdict == EXCEPTION_CONTINUE_EXECUTION) {
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    // Native exit status of this path; the fault record keeps the original code and address.
    (void)call->process->end_guest_thread_for_fault(kFatalUserCallbackException,
                                                    static_cast<std::uint32_t>(ep->ExceptionRecord->ExceptionCode));
    // Returned: not an anchored guest thread of the process (filter_guest_fault did nothing either).
    // Guest window procedures run on guest threads, so this is not expected; leave the exception
    // unchanged.
    if (call->st != nullptr) {
        call->st->callback_boundary_faults.fetch_sub(1u, std::memory_order_relaxed);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// Calls the guest window procedure under the fault guard. No C++ object lives in this frame, and
// nothing is caught here: the filter either lets the exception continue, resumes execution, or
// ends the guest thread.
__declspec(noinline) LRESULT call_guest_proc_guarded(GuestProcCall* call) {
    call->marker = PZ_FRAME_MARKER;
    __try {
        return call->unicode ? CallWindowProcW(call->proc, call->hwnd, call->msg, call->wp, call->lp)
                             : CallWindowProcA(call->proc, call->hwnd, call->msg, call->wp, call->lp);
    } __except (guest_proc_fault_filter(GetExceptionInformation(), call)) {
        return 0;  // Unreachable: the filter never returns EXCEPTION_EXECUTE_HANDLER.
    }
}

// --- Window procedure trampoline ---------------------------------------------------------------

// Messages that carry the person's keyboard or mouse input to a window: the ones that start or continue an
// action. The key-up and button-up messages are not among them: a release that reaches a title that never saw
// the press is harmless, a press without its release would leave a key stuck.
constexpr bool is_withheld_input_message(UINT msg) noexcept {
    switch (msg) {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
        case WM_CHAR:
        case WM_SYSCHAR:
        case WM_DEADCHAR:
        case WM_SYSDEADCHAR:
        case WM_UNICHAR:
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONDBLCLK:
        case WM_XBUTTONDOWN:
        case WM_XBUTTONDBLCLK:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
        case WM_INPUT:
            return true;
        default:
            return false;
    }
}

template <bool W>
LRESULT CALLBACK trampoline_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    const UINT destroy_msg = g_destroy_msg.load(std::memory_order_relaxed);
    if (destroy_msg != 0u && msg == destroy_msg && wp == kDestroyCookie) {
        // Guest-exit teardown on the owner thread (sent by on_guest_process_exit).
        DestroyWindow(hwnd);
        return kDestroyAck;
    }
    const UINT wake_msg = g_wake_msg.load(std::memory_order_relaxed);
    if (wake_msg != 0u && msg == wake_msg && wp == kWakeCookie) {
        return 0;
    }

    // Nothing owning lives in this frame across the guest call below (ADR-055 exit path).
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    WNDPROC proc = nullptr;
    bool unicode = W;
    GuestProcessServices* process = nullptr;
    if (st != nullptr) {
        bool known = false;
        {
            std::lock_guard lk(st->mu);
            process = st->process;
            if (const auto* rec = st->find_locked(hwnd); rec != nullptr) {
                known = true;
                proc = rec->guest_proc;
                unicode = rec->unicode;
            }
        }
        if (!known) {
            // First message of a window created from a guest class (WM_GETMINMAXINFO or
            // WM_NCCREATE arrive before CreateWindowEx returns).
            const ATOM atom = static_cast<ATOM>(GetClassWord(hwnd, GCW_ATOM));
            const HWND parent = GetAncestor(hwnd, GA_PARENT);
            const HWND desktop = GetDesktopWindow();
            std::lock_guard lk(st->mu);
            if (const auto* cls = st->find_class_locked(atom);
                cls != nullptr && st->attached && !st->exiting && st->note_owner_thread_locked() != nullptr) {
                State::WindowRecord rec{};
                rec.hwnd = hwnd;
                rec.parent = (parent == desktop || parent == nullptr) ? nullptr : parent;
                if (rec.parent != nullptr && st->find_locked(rec.parent) == nullptr) {
                    rec.parent = nullptr;  // Message-only or foreign parent: treat as top level.
                }
                rec.owner_tid = GetCurrentThreadId();
                rec.unicode = cls->unicode;
                rec.guest_class = true;
                rec.guest_proc = cls->guest_proc;
                rec.class_style = cls->style;
                try {
                    st->windows.emplace(hwnd, rec);
                    st->windows_created.fetch_add(1u, std::memory_order_relaxed);
                    proc = rec.guest_proc;
                    unicode = rec.unicode;
                } catch (...) {
                    proc = cls->guest_proc;  // Still deliver to the guest; tracking failed.
                    unicode = cls->unicode;
                }
            }
        }
    }

    LRESULT result = 0;
    if (st != nullptr && st->input_withheld.load(std::memory_order_relaxed) && is_withheld_input_message(msg)) {
        // The overlay (a menu, a dialog) holds the input: the guest never sees this message. The system's own
        // handling stays (Alt+F4 for WM_SYSKEYDOWN, the cleanup WM_INPUT needs).
        st->input_messages_withheld.fetch_add(1u, std::memory_order_relaxed);
        result = DefWindowProcW(hwnd, msg, wp, lp);
    } else if (proc != nullptr) {
        // Guarded: a guest fault must not cross a kernel-callback boundary (D-5, see above).
        GuestProcCall call{proc, hwnd, msg, wp, lp, unicode, st, process, 0u};
        result = call_guest_proc_guarded(&call);
    } else {
        result = unicode ? DefWindowProcW(hwnd, msg, wp, lp) : DefWindowProcA(hwnd, msg, wp, lp);
    }

    if (msg == WM_NCDESTROY && st != nullptr) {
        std::lock_guard lk(st->mu);
        st->forget_window_locked(hwnd);
    }
    return result;
}

// --- Class registration -----------------------------------------------------------------------

template <bool W>
using WndClassEx = std::conditional_t<W, WNDCLASSEXW, WNDCLASSEXA>;
template <bool W>
using WndClass = std::conditional_t<W, WNDCLASSW, WNDCLASSA>;

template <bool W>
ATOM register_class_ex_impl(const WndClassEx<W>* wc) noexcept {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return 0;
    }
    if (wc == nullptr || wc->cbSize != sizeof(WndClassEx<W>)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    if (wc->lpszMenuName != nullptr) {
        st->rejected_calls.fetch_add(1u, std::memory_order_relaxed);
        diag("RegisterClass: class menus are out of scope for M11-A (ADR-057); registration refused");
        SetLastError(ERROR_NOT_SUPPORTED);
        return 0;
    }
    std::uint64_t reserved_gen = 0;
    {
        std::lock_guard lk(st->mu);
        if (!st->attached || st->exiting) {
            SetLastError(ERROR_INVALID_STATE);
            return 0;
        }
        if (st->classes.size() + st->reserved_classes >= st->cfg.max_classes) {
            st->quota_rejections.fetch_add(1u, std::memory_order_relaxed);
            diag("RegisterClass: per-guest window class limit reached", core::ErrorCategory::OutOfBounds,
                 st->cfg.max_classes);
            SetLastError(ERROR_NOT_ENOUGH_QUOTA);
            return 0;
        }
        ++st->reserved_classes;
        reserved_gen = st->generation;
    }

    WndClassEx<W> host = *wc;
    host.lpfnWndProc = &trampoline_proc<W>;
    ATOM atom = 0;
    if constexpr (W) {
        atom = RegisterClassExW(&host);
    } else {
        atom = RegisterClassExA(&host);
    }
    const DWORD err = GetLastError();

    std::lock_guard lk(st->mu);
    if (reserved_gen == st->generation && st->reserved_classes != 0u) {
        --st->reserved_classes;  // Not when guest exit already reset the counters meanwhile.
    }
    if (atom != 0) {
        try {
            st->classes.push_back(State::ClassRecord{atom, wc->hInstance, W, wc->lpfnWndProc, wc->style});
            st->classes_registered.fetch_add(1u, std::memory_order_relaxed);
        } catch (...) {
            // Cannot track it: undo so nothing outlives the guest untracked.
            if constexpr (W) {
                UnregisterClassW(reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(atom)), wc->hInstance);
            } else {
                UnregisterClassA(reinterpret_cast<LPCSTR>(static_cast<ULONG_PTR>(atom)), wc->hInstance);
            }
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return 0;
        }
    } else {
        SetLastError(err);
    }
    return atom;
}

template <bool W>
ATOM register_class_impl(const WndClass<W>* wc) noexcept {
    if (wc == nullptr) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    WndClassEx<W> ex{};
    ex.cbSize = sizeof(ex);
    ex.style = wc->style;
    ex.lpfnWndProc = wc->lpfnWndProc;
    ex.cbClsExtra = wc->cbClsExtra;
    ex.cbWndExtra = wc->cbWndExtra;
    ex.hInstance = wc->hInstance;
    ex.hIcon = wc->hIcon;
    ex.hCursor = wc->hCursor;
    ex.hbrBackground = wc->hbrBackground;
    ex.lpszMenuName = wc->lpszMenuName;
    ex.lpszClassName = wc->lpszClassName;
    ex.hIconSm = nullptr;
    return register_class_ex_impl<W>(&ex);
}

template <bool W>
BOOL unregister_class_impl(std::conditional_t<W, LPCWSTR, LPCSTR> name, HINSTANCE hinst) noexcept {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return FALSE;
    }
    ATOM atom = 0;
    if (IS_INTRESOURCE(name)) {
        atom = static_cast<ATOM>(reinterpret_cast<std::uintptr_t>(name) & 0xFFFFu);
    } else {
        WndClassEx<W> info{};
        info.cbSize = sizeof(info);
        if constexpr (W) {
            atom = static_cast<ATOM>(GetClassInfoExW(hinst, name, &info));
        } else {
            atom = static_cast<ATOM>(GetClassInfoExA(hinst, name, &info));
        }
    }
    {
        std::lock_guard lk(st->mu);
        if (atom == 0 || st->find_class_locked(atom) == nullptr) {
            st->rejected_calls.fetch_add(1u, std::memory_order_relaxed);
            SetLastError(ERROR_CLASS_DOES_NOT_EXIST);
            return FALSE;
        }
    }
    BOOL ok = FALSE;
    if constexpr (W) {
        ok = UnregisterClassW(name, hinst);
    } else {
        ok = UnregisterClassA(name, hinst);
    }
    if (ok != FALSE) {
        std::lock_guard lk(st->mu);
        auto& v = st->classes;
        v.erase(std::remove_if(v.begin(), v.end(), [&](const State::ClassRecord& c) { return c.atom == atom; }),
                v.end());
        st->classes_unregistered.fetch_add(1u, std::memory_order_relaxed);
    }
    return ok;
}

// --- Window creation / destruction ------------------------------------------------------------

template <bool W>
HWND create_window_impl(DWORD ex_style, std::conditional_t<W, LPCWSTR, LPCSTR> class_name,
                        std::conditional_t<W, LPCWSTR, LPCSTR> window_name, DWORD style, int x, int y,
                        int width, int height, HWND parent, HMENU menu, HINSTANCE hinst, LPVOID param) noexcept {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return nullptr;
    }
    const bool child = (style & WS_CHILD) != 0u;
    if (!child && menu != nullptr) {
        st->rejected_calls.fetch_add(1u, std::memory_order_relaxed);
        diag("CreateWindowEx: window menus are out of scope for M11-A (ADR-057)");
        SetLastError(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    const bool requested_visible = (style & WS_VISIBLE) != 0u;
    std::uint64_t reservation_generation = 0;  // Attachment the reservation below belongs to.
    {
        std::lock_guard lk(st->mu);
        if (!st->attached || st->exiting) {
            SetLastError(ERROR_INVALID_STATE);
            return nullptr;
        }
        if (parent != nullptr && parent != HWND_MESSAGE && st->find_locked(parent) == nullptr) {
            st->rejected_calls.fetch_add(1u, std::memory_order_relaxed);
            diag("CreateWindowEx: parent/owner window is not owned by the guest");
            SetLastError(ERROR_INVALID_WINDOW_HANDLE);
            return nullptr;
        }
        if (st->windows.size() + st->reserved_windows >= st->cfg.max_windows) {
            // Records left by threads that ended, or by windows destroyed while their guest
            // callback was abandoned, do not count against the guest.
            st->prune_stale_locked();
        }
        State::ThreadRecord* owner = nullptr;
        if (st->windows.size() + st->reserved_windows >= st->cfg.max_windows ||
            (owner = st->note_owner_thread_locked()) == nullptr) {
            st->quota_rejections.fetch_add(1u, std::memory_order_relaxed);
            diag("CreateWindowEx: per-guest window limit reached", core::ErrorCategory::OutOfBounds,
                 st->cfg.max_windows);
            SetLastError(ERROR_NOT_ENOUGH_QUOTA);
            return nullptr;
        }
        // The reservation is recorded on this call's frame and on the thread record, never only
        // in this frame: if a guest callback below ends the thread, it is reconciled later.
        scope.hold_reservation_locked(st->generation);
        ++st->reserved_windows;
        ++owner->reserved_windows;
        reservation_generation = st->generation;
    }

    DWORD host_style = style;
    if (st->headless()) {
        host_style &= ~static_cast<DWORD>(WS_VISIBLE);
    }
    HWND hwnd = nullptr;
    if constexpr (W) {
        hwnd = CreateWindowExW(ex_style, class_name, window_name, host_style, x, y, width, height, parent, menu,
                               hinst, param);
    } else {
        hwnd = CreateWindowExA(ex_style, class_name, window_name, host_style, x, y, width, height, parent, menu,
                               hinst, param);
    }
    const DWORD err = GetLastError();

    bool send_show = false;
    bool unicode = W;
    bool untrackable = false;
    {
        std::lock_guard lk(st->mu);
        // With the generation captured at reservation time: if the provider was detached (and
        // possibly re-attached) while CreateWindowEx ran, the reservation was already discarded
        // and this must not release one of the new attachment.
        st->release_reservation_locked(GetCurrentThreadId(), reservation_generation);
        scope.drop_reservation_locked();
        if (hwnd != nullptr && IsWindow(hwnd) != FALSE) {
            State::WindowRecord* rec = st->find_locked(hwnd);
            if (rec == nullptr) {
                // System class (no trampoline): track for ownership and cleanup.
                State::WindowRecord fresh{};
                fresh.hwnd = hwnd;
                fresh.parent = (parent == HWND_MESSAGE || !child) ? nullptr : parent;
                fresh.owner_tid = GetCurrentThreadId();
                fresh.unicode = W;
                fresh.guest_class = false;
                try {
                    rec = &st->windows.emplace(hwnd, fresh).first->second;
                    st->windows_created.fetch_add(1u, std::memory_order_relaxed);
                } catch (...) {
                    rec = nullptr;
                }
            }
            if (rec == nullptr) {
                untrackable = true;
            } else if (parent == HWND_MESSAGE) {
                rec->parent = nullptr;
            }
            if (rec != nullptr) {
                if (requested_visible) {
                    rec->shown = true;
                    rec->dirty = true;
                    send_show = st->headless();
                }
                unicode = rec->unicode;
            }
        }
    }
    if (hwnd == nullptr) {
        SetLastError(err);
        return nullptr;
    }
    if (untrackable) {
        // Destroy it rather than leak an unowned window (no lock held: this dispatches).
        DestroyWindow(hwnd);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    if (send_show && IsWindow(hwnd) != FALSE) {
        send_as_kernel_callback(unicode, hwnd, WM_SHOWWINDOW, TRUE, 0);
    }
    return hwnd;
}

// Returns true (and fills unicode/owner) if hwnd is tracked by the provider.
[[nodiscard]] bool lookup(State& st, HWND hwnd, bool* unicode = nullptr, DWORD* owner = nullptr) noexcept {
    std::lock_guard lk(st.mu);
    const auto* rec = st.find_locked(hwnd);
    if (rec == nullptr) {
        return false;
    }
    if (unicode != nullptr) *unicode = rec->unicode;
    if (owner != nullptr) *owner = rec->owner_tid;
    return true;
}

[[nodiscard]] bool reject_foreign(State& st, std::string_view what) noexcept {
    st.rejected_calls.fetch_add(1u, std::memory_order_relaxed);
    diag(what, core::ErrorCategory::PermissionDenied);
    SetLastError(ERROR_ACCESS_DENIED);
    return false;
}

BOOL WINAPI pz_DestroyWindow(HWND hwnd) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return FALSE;
    }
    if (!lookup(*st, hwnd)) {
        (void)reject_foreign(*st, "DestroyWindow: window is not owned by the guest");
        return FALSE;
    }
    const BOOL ok = DestroyWindow(hwnd);
    if (ok != FALSE || IsWindow(hwnd) == FALSE) {
        // System-class windows have no trampoline to observe WM_NCDESTROY.
        std::lock_guard lk(st->mu);
        st->forget_window_locked(hwnd);
    }
    return ok;
}

// --- Show / activation / focus (tracked in headless mode) -------------------------------------

[[nodiscard]] bool activating_show_cmd(int cmd) noexcept {
    return cmd == SW_SHOWNORMAL || cmd == SW_SHOW || cmd == SW_SHOWMAXIMIZED || cmd == SW_SHOWMINIMIZED ||
           cmd == SW_RESTORE || cmd == SW_SHOWDEFAULT;
}

// Applies a ShowWindow command to tracked state. Returns -1 for unknown commands, otherwise the
// previous visibility (0/1).
int apply_show_locked(State& st, State::WindowRecord& rec, int cmd) noexcept {
    const bool was = rec.shown;
    switch (cmd) {
        case SW_HIDE:
            rec.shown = false;
            break;
        case SW_SHOWMINIMIZED:
        case SW_MINIMIZE:
        case SW_SHOWMINNOACTIVE:
        case SW_FORCEMINIMIZE:
            rec.shown = true;
            rec.iconic = true;
            rec.maximized = false;
            break;
        case SW_SHOWMAXIMIZED:
            rec.shown = true;
            rec.iconic = false;
            rec.maximized = true;
            break;
        case SW_RESTORE:
        case SW_SHOWNORMAL:
        case SW_SHOWDEFAULT:
            rec.shown = true;
            rec.iconic = false;
            rec.maximized = false;
            break;
        case SW_SHOW:
        case SW_SHOWNA:
        case SW_SHOWNOACTIVATE:
            rec.shown = true;
            break;
        default:
            return -1;
    }
    if (rec.shown && (!was || cmd == SW_RESTORE)) {
        rec.dirty = true;  // Showing (or restoring) a window invalidates it entirely.
    }
    if (!rec.shown) {
        if (st.foreground == rec.hwnd) st.foreground = nullptr;
        if (st.active == rec.hwnd) st.active = nullptr;
        if (st.focus == rec.hwnd) st.focus = nullptr;
    } else if (activating_show_cmd(cmd) && rec.parent == nullptr) {
        st.foreground = rec.hwnd;
        st.active = rec.hwnd;
        st.focus = rec.hwnd;
    }
    return was ? 1 : 0;
}

// ShowWindow for a caller that already holds a CallScope (DefWindowProc, SetWindowPos,
// SetWindowLongPtr) and for the entry point below.
BOOL show_window_core(State* st, HWND hwnd, int cmd) noexcept {
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return FALSE;
    }
    if (!st->headless()) {
        if (!lookup(*st, hwnd)) {
            (void)reject_foreign(*st, "ShowWindow: window is not owned by the guest");
            return FALSE;
        }
        const BOOL prev = ShowWindow(hwnd, cmd);
        std::lock_guard lk(st->mu);
        if (auto* rec = st->find_locked(hwnd); rec != nullptr) {
            (void)apply_show_locked(*st, *rec, cmd);
        }
        return prev;
    }
    int prev = 0;
    bool unicode = true;
    bool changed = false;
    bool now_shown = false;
    {
        std::lock_guard lk(st->mu);
        auto* rec = st->find_locked(hwnd);
        if (rec == nullptr) {
            (void)reject_foreign(*st, "ShowWindow: window is not owned by the guest");
            return FALSE;
        }
        prev = apply_show_locked(*st, *rec, cmd);
        if (prev < 0) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        now_shown = rec->shown;
        changed = (prev == 1) != now_shown;
        unicode = rec->unicode;
    }
    if (changed) {
        send_as_kernel_callback(unicode, hwnd, WM_SHOWWINDOW, now_shown ? TRUE : FALSE, 0);
    }
    return prev == 1 ? TRUE : FALSE;
}

BOOL WINAPI pz_ShowWindow(HWND hwnd, int cmd) {
    CallScope scope{PZ_FRAME_MARKER};
    return show_window_core(scope.state(), hwnd, cmd);
}

BOOL WINAPI pz_SetForegroundWindow(HWND hwnd) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        return FALSE;
    }
    if (!st->headless()) {
        return lookup(*st, hwnd) ? SetForegroundWindow(hwnd) : FALSE;
    }
    std::lock_guard lk(st->mu);
    if (st->find_locked(hwnd) == nullptr) {
        st->rejected_calls.fetch_add(1u, std::memory_order_relaxed);
        return FALSE;
    }
    const HWND top = st->top_level_locked(hwnd);
    st->foreground = top;
    st->active = top;
    st->focus = hwnd;
    return TRUE;
}

HWND WINAPI pz_GetForegroundWindow() {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        return nullptr;
    }
    if (!st->headless()) {
        return GetForegroundWindow();
    }
    std::lock_guard lk(st->mu);
    return st->foreground;
}

HWND WINAPI pz_GetActiveWindow() {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        return nullptr;
    }
    if (!st->headless()) {
        return GetActiveWindow();
    }
    std::lock_guard lk(st->mu);
    return st->active;
}

HWND WINAPI pz_GetFocus() {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        return nullptr;
    }
    if (!st->headless()) {
        return GetFocus();
    }
    std::lock_guard lk(st->mu);
    return st->focus;
}

HWND WINAPI pz_SetFocus(HWND hwnd) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return nullptr;
    }
    if (!st->headless()) {
        if (hwnd != nullptr && !lookup(*st, hwnd)) {
            (void)reject_foreign(*st, "SetFocus: window is not owned by the guest");
            return nullptr;
        }
        return SetFocus(hwnd);
    }
    std::lock_guard lk(st->mu);
    const HWND prev = st->focus;
    if (hwnd == nullptr) {
        st->focus = nullptr;
        return prev;
    }
    if (st->find_locked(hwnd) == nullptr) {
        st->rejected_calls.fetch_add(1u, std::memory_order_relaxed);
        SetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }
    st->focus = hwnd;
    st->active = st->top_level_locked(hwnd);
    return prev;
}

BOOL WINAPI pz_IsWindowVisible(HWND hwnd) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st != nullptr && st->headless()) {
        std::lock_guard lk(st->mu);
        if (const auto* rec = st->find_locked(hwnd); rec != nullptr) {
            return st->effectively_shown_locked(*rec) ? TRUE : FALSE;
        }
    }
    return IsWindowVisible(hwnd);
}

BOOL WINAPI pz_IsIconic(HWND hwnd) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st != nullptr && st->headless()) {
        std::lock_guard lk(st->mu);
        if (const auto* rec = st->find_locked(hwnd); rec != nullptr) {
            return rec->iconic ? TRUE : FALSE;
        }
    }
    return IsIconic(hwnd);
}

// --- Paint -------------------------------------------------------------------------------------

void mark_dirty(State& st, HWND hwnd) noexcept {
    DWORD owner = 0;
    {
        std::lock_guard lk(st.mu);
        auto* rec = st.find_locked(hwnd);
        if (rec == nullptr || !rec->guest_class) {
            return;
        }
        rec->dirty = true;
        owner = rec->owner_tid;
    }
    wake_owner_if_foreign(hwnd, owner);
}

void mark_all_dirty(State& st) noexcept {
    std::vector<std::pair<HWND, DWORD>> wake;
    {
        std::lock_guard lk(st.mu);
        for (auto& [h, rec] : st.windows) {
            if (rec.guest_class) {
                rec.dirty = true;
                try {
                    wake.emplace_back(h, rec.owner_tid);
                } catch (...) {
                }
            }
        }
    }
    for (const auto& [h, tid] : wake) {
        wake_owner_if_foreign(h, tid);
    }
}

void mark_clean(State& st, HWND hwnd) noexcept {
    std::lock_guard lk(st.mu);
    if (auto* rec = st.find_locked(hwnd); rec != nullptr) {
        rec->dirty = false;
    }
}

[[nodiscard]] bool rect_covers_client(HWND hwnd, const RECT* r) noexcept {
    if (r == nullptr) {
        return true;
    }
    RECT client{};
    if (GetClientRect(hwnd, &client) == FALSE) {
        return true;
    }
    return r->left <= client.left && r->top <= client.top && r->right >= client.right && r->bottom >= client.bottom;
}

HDC WINAPI pz_BeginPaint(HWND hwnd, LPPAINTSTRUCT ps) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return nullptr;
    }
    bool was_dirty = false;
    {
        std::lock_guard lk(st->mu);
        auto* rec = st->find_locked(hwnd);
        if (rec == nullptr) {
            (void)reject_foreign(*st, "BeginPaint: window is not owned by the guest");
            return nullptr;
        }
        was_dirty = rec->dirty;
        rec->dirty = false;
    }
    HDC dc = BeginPaint(hwnd, ps);
    if (dc != nullptr && ps != nullptr && was_dirty && st->headless() && IsRectEmpty(&ps->rcPaint) != FALSE) {
        // The host update region of a hidden window is empty; report the synthesized one.
        GetClientRect(hwnd, &ps->rcPaint);
    }
    return dc;
}

BOOL WINAPI pz_InvalidateRect(HWND hwnd, const RECT* rect, BOOL erase) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return FALSE;
    }
    if (hwnd == nullptr) {
        // Documented: NULL invalidates all windows. Confined to the guest's own windows.
        mark_all_dirty(*st);
        return TRUE;
    }
    if (!lookup(*st, hwnd)) {
        (void)reject_foreign(*st, "InvalidateRect: window is not owned by the guest");
        return FALSE;
    }
    const BOOL ok = InvalidateRect(hwnd, rect, erase);
    if (ok != FALSE && (rect == nullptr || IsRectEmpty(rect) == FALSE)) {
        mark_dirty(*st, hwnd);
    }
    return ok;
}

BOOL WINAPI pz_ValidateRect(HWND hwnd, const RECT* rect) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return FALSE;
    }
    if (hwnd == nullptr) {
        // Documented: a NULL hWnd behaves like InvalidateRect(NULL, ...).
        mark_all_dirty(*st);
        return TRUE;
    }
    if (!lookup(*st, hwnd)) {
        (void)reject_foreign(*st, "ValidateRect: window is not owned by the guest");
        return FALSE;
    }
    const BOOL ok = ValidateRect(hwnd, rect);
    if (ok != FALSE && rect_covers_client(hwnd, rect)) {
        mark_clean(*st, hwnd);
    }
    return ok;
}

BOOL WINAPI pz_UpdateWindow(HWND hwnd) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return FALSE;
    }
    if (!st->headless()) {
        return lookup(*st, hwnd) ? UpdateWindow(hwnd) : FALSE;
    }
    bool send = false;
    bool unicode = true;
    {
        std::lock_guard lk(st->mu);
        const auto* rec = st->find_locked(hwnd);
        if (rec == nullptr) {
            (void)reject_foreign(*st, "UpdateWindow: window is not owned by the guest");
            return FALSE;
        }
        send = rec->guest_class && rec->dirty && st->effectively_shown_locked(*rec) && !rec->iconic;
        unicode = rec->unicode;
    }
    if (send) {
        // Documented: UpdateWindow sends WM_PAINT directly, bypassing the queue.
        st->synthesized_paints.fetch_add(1u, std::memory_order_relaxed);
        send_as_kernel_callback(unicode, hwnd, WM_PAINT, 0, 0);
    }
    return TRUE;
}

// Picks a window owned by the calling thread that is shown, unvalidated and matches the filter.
[[nodiscard]] bool try_synthesize_paint(State& st, HWND filter, UINT min_msg, UINT max_msg, MSG* out) noexcept {
    if (!st.headless()) {
        return false;
    }
    if (!(min_msg == 0u && max_msg == 0u) && !(min_msg <= WM_PAINT && WM_PAINT <= max_msg)) {
        return false;
    }
    if (filter == reinterpret_cast<HWND>(static_cast<LONG_PTR>(-1))) {
        return false;  // Thread messages only.
    }
    const DWORD tid = GetCurrentThreadId();
    for (std::uint32_t attempt = 0; attempt < 8u; ++attempt) {
        HWND chosen = nullptr;
        {
            std::lock_guard lk(st.mu);
            const State::WindowRecord* best = nullptr;
            for (const auto& [h, rec] : st.windows) {
                if (rec.owner_tid != tid || !rec.guest_class || !rec.dirty || rec.iconic) {
                    continue;
                }
                if (filter != nullptr && !st.is_descendant_locked(rec, filter)) {
                    continue;
                }
                if (!st.effectively_shown_locked(rec)) {
                    continue;
                }
                if (best == nullptr || rec.paint_seq < best->paint_seq) {
                    best = &rec;
                }
            }
            if (best == nullptr) {
                return false;
            }
            chosen = best->hwnd;
            st.find_locked(chosen)->paint_seq = ++st.paint_counter;
        }
        if (IsWindow(chosen) == FALSE) {
            std::lock_guard lk(st.mu);
            st.forget_window_locked(chosen);
            continue;
        }
        *out = MSG{};
        out->hwnd = chosen;
        out->message = WM_PAINT;
        out->time = GetTickCount();
        st.synthesized_paints.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }
    return false;
}

// --- Message retrieval -------------------------------------------------------------------------

template <bool W>
BOOL host_peek(MSG* m, HWND h, UINT mn, UINT mx, UINT flags) noexcept {
    if constexpr (W) {
        return PeekMessageW(m, h, mn, mx, flags);
    } else {
        return PeekMessageA(m, h, mn, mx, flags);
    }
}

// Host PeekMessage that swallows the provider's private wake messages.
template <bool W>
BOOL peek_host_filtered(MSG* m, HWND h, UINT mn, UINT mx, UINT flags) noexcept {
    for (std::uint32_t i = 0; i < 4096u; ++i) {
        if (host_peek<W>(m, h, mn, mx, flags) == FALSE) {
            return FALSE;
        }
        if (!is_wake_message(*m)) {
            return TRUE;
        }
        if ((flags & PM_REMOVE) == 0u) {
            MSG drop{};
            const UINT wake = g_wake_msg.load(std::memory_order_relaxed);
            host_peek<W>(&drop, m->hwnd, wake, wake, PM_REMOVE | PM_NOYIELD);
        }
    }
    return FALSE;
}

// Delivers pending cross-thread sent messages (and only those) to this thread's windows.
template <bool W>
void process_sent_messages() noexcept {
    MSG ignored{};
    (void)host_peek<W>(&ignored, nullptr, 0u, 0u, PM_NOREMOVE | PM_QS_SENDMESSAGE);
}

void make_quit(MSG* m) noexcept {
    *m = MSG{};
    m->message = WM_QUIT;
    m->time = GetTickCount();
}

template <bool W>
BOOL get_message_impl(LPMSG msg, HWND hwnd, UINT mn, UINT mx) noexcept {
    if (msg == nullptr) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return -1;
    }
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return -1;
    }
    for (;;) {
        // Exit first: a guest that keeps its own queue non-empty (self-posting loops, timers)
        // must still observe the exit request. Sent messages are still processed, so teardown
        // messages from other threads are never starved.
        if (st->exit_requested()) {
            process_sent_messages<W>();
            st->exit_cancellations.fetch_add(1u, std::memory_order_relaxed);
            make_quit(msg);
            return FALSE;
        }
        if (peek_host_filtered<W>(msg, hwnd, mn, mx, PM_REMOVE) != FALSE) {
            return msg->message == WM_QUIT ? FALSE : TRUE;
        }
        if (try_synthesize_paint(*st, hwnd, mn, mx, msg)) {
            return TRUE;
        }
        HANDLE handles[1] = {st->exit_event};
        const DWORD count = (st->exit_event != nullptr) ? 1u : 0u;
        // No MWMO_INPUTAVAILABLE: the Peek above marked queued input as seen, so only new
        // input (or the exit event) wakes us; filtered-out messages do not cause spinning.
        const DWORD r = detail::marked_msg_wait(count, count != 0u ? handles : nullptr, INFINITE, QS_ALLINPUT, 0);
        if (r == WAIT_FAILED) {
            return -1;
        }
    }
}

template <bool W>
BOOL peek_message_impl(LPMSG msg, HWND hwnd, UINT mn, UINT mx, UINT flags) noexcept {
    if (msg == nullptr) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return FALSE;
    }
    if (st->exit_requested()) {
        process_sent_messages<W>();
        st->exit_cancellations.fetch_add(1u, std::memory_order_relaxed);
        make_quit(msg);
        return TRUE;
    }
    if (peek_host_filtered<W>(msg, hwnd, mn, mx, flags) != FALSE) {
        return TRUE;
    }
    const UINT qs = flags & 0xFFFF0000u;
    if (qs == 0u || (qs & PM_QS_PAINT) == PM_QS_PAINT) {
        if (try_synthesize_paint(*st, hwnd, mn, mx, msg)) {
            return TRUE;
        }
    }
    return FALSE;
}

BOOL WINAPI pz_GetMessageW(LPMSG msg, HWND hwnd, UINT mn, UINT mx) {
    return get_message_impl<true>(msg, hwnd, mn, mx);
}
BOOL WINAPI pz_GetMessageA(LPMSG msg, HWND hwnd, UINT mn, UINT mx) {
    return get_message_impl<false>(msg, hwnd, mn, mx);
}
BOOL WINAPI pz_PeekMessageW(LPMSG msg, HWND hwnd, UINT mn, UINT mx, UINT flags) {
    return peek_message_impl<true>(msg, hwnd, mn, mx, flags);
}
BOOL WINAPI pz_PeekMessageA(LPMSG msg, HWND hwnd, UINT mn, UINT mx, UINT flags) {
    return peek_message_impl<false>(msg, hwnd, mn, mx, flags);
}

[[nodiscard]] bool paint_pending_for_thread(State& st) noexcept {
    if (!st.headless()) {
        return false;
    }
    const DWORD tid = GetCurrentThreadId();
    std::lock_guard lk(st.mu);
    for (const auto& [h, rec] : st.windows) {
        if (rec.owner_tid == tid && rec.guest_class && rec.dirty && !rec.iconic && st.effectively_shown_locked(rec)) {
            return true;
        }
    }
    return false;
}

DWORD WINAPI pz_MsgWaitForMultipleObjectsEx(DWORD count, const HANDLE* handles, DWORD ms, DWORD wake_mask,
                                            DWORD flags) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return WAIT_FAILED;
    }
    if (count > MAXIMUM_WAIT_OBJECTS - 1u || (count != 0u && handles == nullptr)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return WAIT_FAILED;
    }
    const DWORD input_index = WAIT_OBJECT_0 + count;
    if ((wake_mask & QS_PAINT) != 0u && paint_pending_for_thread(*st)) {
        return input_index;  // A synthesized WM_PAINT is retrievable now.
    }
    if (st->exit_requested()) {
        return input_index;  // Retrieval will deliver WM_QUIT.
    }
    const bool wait_all = (flags & MWMO_WAITALL) != 0u;
    if (!wait_all && st->exit_event != nullptr && count + 1u <= MAXIMUM_WAIT_OBJECTS - 1u) {
        HANDLE merged[MAXIMUM_WAIT_OBJECTS] = {};
        for (DWORD i = 0; i < count; ++i) {
            merged[i] = handles[i];
        }
        merged[count] = st->exit_event;
        const DWORD r = detail::marked_msg_wait(count + 1u, merged, ms, wake_mask, flags);
        if (r == WAIT_OBJECT_0 + count || r == WAIT_OBJECT_0 + count + 1u) {
            return input_index;  // Exit request or input: both resolve through message retrieval.
        }
        return r;
    }
    // MWMO_WAITALL (or no exit event): wait in bounded slices so cancellation is honoured.
    const ULONGLONG start = GetTickCount64();
    for (;;) {
        DWORD slice = 50u;
        if (ms != INFINITE) {
            const ULONGLONG elapsed = GetTickCount64() - start;
            if (elapsed >= ms) {
                slice = 0u;
            } else if (ms - elapsed < slice) {
                slice = static_cast<DWORD>(ms - elapsed);
            }
        }
        const DWORD r = detail::marked_msg_wait(count, handles, slice, wake_mask, flags);
        if (r != WAIT_TIMEOUT) {
            return r;
        }
        if (st->exit_requested()) {
            return input_index;
        }
        if (ms != INFINITE && GetTickCount64() - start >= ms) {
            return WAIT_TIMEOUT;
        }
    }
}

DWORD WINAPI pz_MsgWaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL wait_all, DWORD ms,
                                          DWORD wake_mask) {
    return pz_MsgWaitForMultipleObjectsEx(count, handles, ms, wake_mask, wait_all != FALSE ? MWMO_WAITALL : 0u);
}

// WaitMessage (WP-G2, additive): yields until a message is available for this thread. Interposed
// (not forwarded) because the host WaitMessage knows neither the synthesized headless WM_PAINT
// (it would block forever while a shown window is invalid) nor the guest exit request. Same rules
// as GetMessage's wait: a pending synthesized paint or an exit request returns immediately (the
// next retrieval delivers WM_PAINT / WM_QUIT); otherwise wait for new input or the exit event.
BOOL WINAPI pz_WaitMessage() {
    // Delegates to the interposed wait so this frame owns nothing (the callee opens the CallScope),
    // and so an exit request is honoured even when the provider has no exit event to wait on.
    return pz_MsgWaitForMultipleObjectsEx(0u, nullptr, INFINITE, QS_ALLINPUT, 0u) == WAIT_FAILED ? FALSE : TRUE;
}

// --- Window procedure default handling ---------------------------------------------------------

template <bool W>
LRESULT def_window_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st != nullptr && st->headless() && msg == WM_SYSCOMMAND) {
        const UINT cmd = static_cast<UINT>(wp & 0xFFF0u);
        int show = -1;
        switch (cmd) {
            case SC_MINIMIZE:
                show = SW_MINIMIZE;
                break;
            case SC_MAXIMIZE:
                show = SW_SHOWMAXIMIZED;
                break;
            case SC_RESTORE:
                show = SW_RESTORE;
                break;
            case SC_MONITORPOWER:
            case SC_SCREENSAVE:
            case SC_TASKLIST:
            case SC_KEYMENU:
            case SC_MOUSEMENU:
            case SC_MOVE:
            case SC_SIZE:
            case SC_HOTKEY:
                return 0;  // Desktop-affecting system commands are inert in headless mode.
            default:
                break;
        }
        if (show >= 0) {
            (void)show_window_core(st, hwnd, show);
            return 0;
        }
    }
    const LRESULT r = host_def_window_proc<W>(hwnd, msg, wp, lp);
    if (msg == WM_PAINT && st != nullptr) {
        mark_clean(*st, hwnd);  // DefWindowProc validates the update region.
    }
    return r;
}

LRESULT WINAPI pz_DefWindowProcW(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    return def_window_proc_impl<true>(h, m, wp, lp);
}
LRESULT WINAPI pz_DefWindowProcA(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    return def_window_proc_impl<false>(h, m, wp, lp);
}

// --- Messages to windows ----------------------------------------------------------------------

// Not noexcept (see host_send_message): a guest C++ exception from a same-thread send reaches the
// guest's handler; the frame record this call leaves is reconciled as abandoned by the next call.
template <bool W>
LRESULT send_message_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return 0;
    }
    if (hwnd == HWND_BROADCAST || !lookup(*st, hwnd)) {
        (void)reject_foreign(*st, "SendMessage: target is not a guest-owned window (broadcast refused)");
        return 0;
    }
    return host_send_message<W>(hwnd, msg, wp, lp);
}

template <bool W>
BOOL post_message_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return FALSE;
    }
    if (hwnd != nullptr && (hwnd == HWND_BROADCAST || !lookup(*st, hwnd))) {
        (void)reject_foreign(*st, "PostMessage: target is not a guest-owned window (broadcast refused)");
        return FALSE;
    }
    if constexpr (W) {
        return PostMessageW(hwnd, msg, wp, lp);
    } else {
        return PostMessageA(hwnd, msg, wp, lp);
    }
}

LRESULT WINAPI pz_SendMessageW(HWND h, UINT m, WPARAM wp, LPARAM lp) { return send_message_impl<true>(h, m, wp, lp); }
LRESULT WINAPI pz_SendMessageA(HWND h, UINT m, WPARAM wp, LPARAM lp) { return send_message_impl<false>(h, m, wp, lp); }
BOOL WINAPI pz_PostMessageW(HWND h, UINT m, WPARAM wp, LPARAM lp) { return post_message_impl<true>(h, m, wp, lp); }
BOOL WINAPI pz_PostMessageA(HWND h, UINT m, WPARAM wp, LPARAM lp) { return post_message_impl<false>(h, m, wp, lp); }

// --- Geometry ----------------------------------------------------------------------------------

[[nodiscard]] SIZE client_size(HWND h) noexcept {
    RECT r{};
    GetClientRect(h, &r);
    return SIZE{r.right - r.left, r.bottom - r.top};
}

void note_resize(State& st, HWND hwnd, SIZE before, SIZE after, bool redraw_allowed) noexcept {
    if (!redraw_allowed || (before.cx == after.cx && before.cy == after.cy)) {
        return;
    }
    bool invalidate = after.cx > before.cx || after.cy > before.cy;
    {
        std::lock_guard lk(st.mu);
        if (const auto* rec = st.find_locked(hwnd); rec != nullptr) {
            invalidate = invalidate || (rec->class_style & (CS_HREDRAW | CS_VREDRAW)) != 0u;
        }
    }
    if (invalidate) {
        mark_dirty(st, hwnd);
    }
}

BOOL WINAPI pz_SetWindowPos(HWND hwnd, HWND after, int x, int y, int cx, int cy, UINT flags) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return FALSE;
    }
    if (!lookup(*st, hwnd)) {
        (void)reject_foreign(*st, "SetWindowPos: window is not owned by the guest");
        return FALSE;
    }
    if (after != nullptr && !is_special_hwnd(after) && !lookup(*st, after)) {
        (void)reject_foreign(*st, "SetWindowPos: insert-after window is not owned by the guest");
        return FALSE;
    }
    UINT host_flags = flags;
    int show_cmd = -1;
    if (st->headless()) {
        if ((flags & SWP_SHOWWINDOW) != 0u) {
            show_cmd = SW_SHOWNA;
        } else if ((flags & SWP_HIDEWINDOW) != 0u) {
            show_cmd = SW_HIDE;
        }
        host_flags &= ~static_cast<UINT>(SWP_SHOWWINDOW | SWP_HIDEWINDOW);
        host_flags |= SWP_NOACTIVATE;
    }
    const SIZE before = client_size(hwnd);
    const BOOL ok = SetWindowPos(hwnd, after, x, y, cx, cy, host_flags);
    if (ok != FALSE) {
        note_resize(*st, hwnd, before, client_size(hwnd), (flags & SWP_NOREDRAW) == 0u);
        if (show_cmd >= 0) {
            (void)show_window_core(st, hwnd, show_cmd);
        }
    }
    return ok;
}

BOOL WINAPI pz_MoveWindow(HWND hwnd, int x, int y, int w, int h, BOOL repaint) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return FALSE;
    }
    if (!lookup(*st, hwnd)) {
        (void)reject_foreign(*st, "MoveWindow: window is not owned by the guest");
        return FALSE;
    }
    const SIZE before = client_size(hwnd);
    const BOOL ok = MoveWindow(hwnd, x, y, w, h, repaint);
    if (ok != FALSE && repaint != FALSE) {
        const SIZE after = client_size(hwnd);
        if (before.cx != after.cx || before.cy != after.cy) {
            mark_dirty(*st, hwnd);  // bRepaint: the window receives WM_PAINT.
        }
    }
    return ok;
}

template <bool W>
BOOL set_window_text_impl(HWND hwnd, std::conditional_t<W, LPCWSTR, LPCSTR> text) noexcept {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return FALSE;
    }
    if (!lookup(*st, hwnd)) {
        (void)reject_foreign(*st, "SetWindowText: window is not owned by the guest");
        return FALSE;
    }
    if constexpr (W) {
        return SetWindowTextW(hwnd, text);
    } else {
        return SetWindowTextA(hwnd, text);
    }
}

BOOL WINAPI pz_SetWindowTextW(HWND h, LPCWSTR t) { return set_window_text_impl<true>(h, t); }
BOOL WINAPI pz_SetWindowTextA(HWND h, LPCSTR t) { return set_window_text_impl<false>(h, t); }

// --- Window longs ------------------------------------------------------------------------------

template <bool W>
LONG_PTR host_get_long_ptr(HWND h, int i) noexcept {
    if constexpr (W) {
        return GetWindowLongPtrW(h, i);
    } else {
        return GetWindowLongPtrA(h, i);
    }
}
template <bool W>
LONG_PTR host_set_long_ptr(HWND h, int i, LONG_PTR v) noexcept {
    if constexpr (W) {
        return SetWindowLongPtrW(h, i, v);
    } else {
        return SetWindowLongPtrA(h, i, v);
    }
}

// Adjusts a host style value to the guest-visible one (tracked WS_VISIBLE / WS_MINIMIZE /
// WS_MAXIMIZE in headless mode).
[[nodiscard]] LONG_PTR guest_style_locked(const State& st, const State::WindowRecord& rec, LONG_PTR host_style) noexcept {
    if (!st.headless()) {
        return host_style;
    }
    LONG_PTR s = host_style & ~static_cast<LONG_PTR>(WS_VISIBLE | WS_MINIMIZE | WS_MAXIMIZE);
    if (rec.shown) s |= WS_VISIBLE;
    if (rec.iconic) s |= WS_MINIMIZE;
    if (rec.maximized) s |= WS_MAXIMIZE;
    return s;
}

template <bool W>
LONG_PTR get_window_long_ptr_impl(HWND hwnd, int index) noexcept {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st != nullptr && (index == GWLP_WNDPROC || index == GWL_STYLE)) {
        const LONG_PTR host_value = host_get_long_ptr<W>(hwnd, index);
        std::lock_guard lk(st->mu);
        if (const auto* rec = st->find_locked(hwnd); rec != nullptr) {
            if (index == GWLP_WNDPROC) {
                if (rec->guest_proc != nullptr) {
                    return reinterpret_cast<LONG_PTR>(rec->guest_proc);
                }
                return host_value;
            }
            return guest_style_locked(*st, *rec, host_value);
        }
        return host_value;
    }
    return host_get_long_ptr<W>(hwnd, index);
}

template <bool W>
LONG_PTR set_window_long_ptr_core(State* st, HWND hwnd, int index, LONG_PTR value) noexcept {
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return 0;
    }
    bool unicode = W;
    if (!lookup(*st, hwnd, &unicode)) {
        (void)reject_foreign(*st, "SetWindowLongPtr: window is not owned by the guest");
        return 0;
    }
    if (index == GWLP_WNDPROC) {
        if (value == 0) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return 0;
        }
        // Keep the trampoline installed on the host; the guest-visible procedure lives in the
        // provider table (so teardown can detach guest code).
        bool need_install = false;
        WNDPROC previous = nullptr;
        {
            std::lock_guard lk(st->mu);
            auto* rec = st->find_locked(hwnd);
            if (rec == nullptr) {
                SetLastError(ERROR_INVALID_WINDOW_HANDLE);
                return 0;
            }
            if (!rec->guest_class && rec->guest_proc == nullptr) {
                need_install = true;
            } else {
                previous = rec->guest_proc;
                rec->guest_proc = reinterpret_cast<WNDPROC>(value);
            }
        }
        if (need_install) {
            // Subclassing a system-class window: route it through the trampoline from now on and
            // hand the original host procedure back to the guest (it calls it via CallWindowProc).
            const LONG_PTR host_prev = host_set_long_ptr<W>(
                hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(W ? reinterpret_cast<WNDPROC>(&trampoline_proc<true>)
                                                                 : reinterpret_cast<WNDPROC>(&trampoline_proc<false>)));
            if (host_prev == 0) {
                return 0;
            }
            std::lock_guard lk(st->mu);
            if (auto* rec = st->find_locked(hwnd); rec != nullptr) {
                rec->guest_proc = reinterpret_cast<WNDPROC>(value);
                rec->host_proc_saved = reinterpret_cast<WNDPROC>(host_prev);
                rec->unicode = W;
            }
            return host_prev;
        }
        return reinterpret_cast<LONG_PTR>(previous);
    }
    if (index == GWL_STYLE && st->headless()) {
        const bool want_visible = (value & WS_VISIBLE) != 0;
        LONG_PTR prev_guest = 0;
        bool was_shown = false;
        const LONG_PTR host_prev = host_set_long_ptr<W>(hwnd, index, value & ~static_cast<LONG_PTR>(WS_VISIBLE));
        {
            std::lock_guard lk(st->mu);
            auto* rec = st->find_locked(hwnd);
            if (rec == nullptr) {
                return host_prev;
            }
            prev_guest = guest_style_locked(*st, *rec, host_prev);
            was_shown = rec->shown;
        }
        if (want_visible != was_shown) {
            (void)show_window_core(st, hwnd, want_visible ? SW_SHOWNA : SW_HIDE);
        }
        return prev_guest;
    }
    return host_set_long_ptr<W>(hwnd, index, value);
}

template <bool W>
LONG_PTR set_window_long_ptr_impl(HWND hwnd, int index, LONG_PTR value) noexcept {
    CallScope scope{PZ_FRAME_MARKER};
    return set_window_long_ptr_core<W>(scope.state(), hwnd, index, value);
}

LONG_PTR WINAPI pz_GetWindowLongPtrW(HWND h, int i) { return get_window_long_ptr_impl<true>(h, i); }
LONG_PTR WINAPI pz_GetWindowLongPtrA(HWND h, int i) { return get_window_long_ptr_impl<false>(h, i); }
LONG_PTR WINAPI pz_SetWindowLongPtrW(HWND h, int i, LONG_PTR v) { return set_window_long_ptr_impl<true>(h, i, v); }
LONG_PTR WINAPI pz_SetWindowLongPtrA(HWND h, int i, LONG_PTR v) { return set_window_long_ptr_impl<false>(h, i, v); }

template <bool W>
LONG get_window_long_impl(HWND hwnd, int index) noexcept {
    if (index == GWL_STYLE) {
        return static_cast<LONG>(get_window_long_ptr_impl<W>(hwnd, index));
    }
    if constexpr (W) {
        return GetWindowLongW(hwnd, index);
    } else {
        return GetWindowLongA(hwnd, index);
    }
}

template <bool W>
LONG set_window_long_impl(HWND hwnd, int index, LONG value) noexcept {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr) {
        SetLastError(ERROR_INVALID_STATE);
        return 0;
    }
    if (!lookup(*st, hwnd)) {
        (void)reject_foreign(*st, "SetWindowLong: window is not owned by the guest");
        return 0;
    }
    if (index == GWL_STYLE) {
        return static_cast<LONG>(set_window_long_ptr_core<W>(st, hwnd, index, static_cast<LONG_PTR>(value)));
    }
    if constexpr (W) {
        return SetWindowLongW(hwnd, index, value);
    } else {
        return SetWindowLongA(hwnd, index, value);
    }
}

LONG WINAPI pz_GetWindowLongW(HWND h, int i) { return get_window_long_impl<true>(h, i); }
LONG WINAPI pz_GetWindowLongA(HWND h, int i) { return get_window_long_impl<false>(h, i); }
LONG WINAPI pz_SetWindowLongW(HWND h, int i, LONG v) { return set_window_long_impl<true>(h, i, v); }
LONG WINAPI pz_SetWindowLongA(HWND h, int i, LONG v) { return set_window_long_impl<false>(h, i, v); }

// --- Resources, cursor, keyboard, message box ---------------------------------------------------

template <bool W, bool Cursor>
auto load_resource_impl(HINSTANCE hinst, std::conditional_t<W, LPCWSTR, LPCSTR> name) noexcept
    -> std::conditional_t<Cursor, HCURSOR, HICON> {
    if (hinst != nullptr) {
        CallScope scope{PZ_FRAME_MARKER};
        if (State* const st = scope.state(); st != nullptr) {
            st->rejected_calls.fetch_add(1u, std::memory_order_relaxed);
        }
        diag(Cursor ? "LoadCursor: guest module resources are not supported in M11-A"
                    : "LoadIcon: guest module resources are not supported in M11-A",
             core::ErrorCategory::UnsupportedFeature,
             IS_INTRESOURCE(name) ? static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(name)) : 0u);
        SetLastError(ERROR_RESOURCE_DATA_NOT_FOUND);
        return nullptr;
    }
    if constexpr (Cursor) {
        if constexpr (W) {
            return LoadCursorW(nullptr, name);
        } else {
            return LoadCursorA(nullptr, name);
        }
    } else {
        if constexpr (W) {
            return LoadIconW(nullptr, name);
        } else {
            return LoadIconA(nullptr, name);
        }
    }
}

HCURSOR WINAPI pz_LoadCursorW(HINSTANCE h, LPCWSTR n) { return load_resource_impl<true, true>(h, n); }
HCURSOR WINAPI pz_LoadCursorA(HINSTANCE h, LPCSTR n) { return load_resource_impl<false, true>(h, n); }
HICON WINAPI pz_LoadIconW(HINSTANCE h, LPCWSTR n) { return load_resource_impl<true, false>(h, n); }
HICON WINAPI pz_LoadIconA(HINSTANCE h, LPCSTR n) { return load_resource_impl<false, false>(h, n); }

HCURSOR WINAPI pz_SetCursor(HCURSOR cursor) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr || !st->headless()) {
        return SetCursor(cursor);
    }
    std::lock_guard lk(st->mu);
    const HCURSOR prev = st->cursor;
    st->cursor = cursor;
    return prev;
}

int WINAPI pz_ShowCursor(BOOL show) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr || !st->headless()) {
        return ShowCursor(show);
    }
    std::lock_guard lk(st->mu);
    st->cursor_display_count += (show != FALSE) ? 1 : -1;
    return st->cursor_display_count;
}

SHORT WINAPI pz_GetKeyState(int key) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr || !st->headless()) {
        return GetKeyState(key);
    }
    return 0;  // Headless: no keyboard input reaches the guest.
}

SHORT WINAPI pz_GetAsyncKeyState(int key) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st == nullptr || !st->headless()) {
        return GetAsyncKeyState(key);
    }
    return 0;  // Headless: the user's physical keyboard is never observed.
}

// Headless message boxes resolve to their default button (MB_DEFBUTTONn), which is IDOK for
// MB_OK/MB_OKCANCEL.
[[nodiscard]] int default_button_result(UINT type) noexcept {
    static constexpr int kOk[] = {IDOK};
    static constexpr int kOkCancel[] = {IDOK, IDCANCEL};
    static constexpr int kAbortRetryIgnore[] = {IDABORT, IDRETRY, IDIGNORE};
    static constexpr int kYesNoCancel[] = {IDYES, IDNO, IDCANCEL};
    static constexpr int kYesNo[] = {IDYES, IDNO};
    static constexpr int kRetryCancel[] = {IDRETRY, IDCANCEL};
    static constexpr int kCancelTryContinue[] = {IDCANCEL, IDTRYAGAIN, IDCONTINUE};
    const int* buttons = kOk;
    std::size_t n = 1;
    switch (type & MB_TYPEMASK) {
        case MB_OKCANCEL: buttons = kOkCancel; n = 2; break;
        case MB_ABORTRETRYIGNORE: buttons = kAbortRetryIgnore; n = 3; break;
        case MB_YESNOCANCEL: buttons = kYesNoCancel; n = 3; break;
        case MB_YESNO: buttons = kYesNo; n = 2; break;
        case MB_RETRYCANCEL: buttons = kRetryCancel; n = 2; break;
        case MB_CANCELTRYCONTINUE: buttons = kCancelTryContinue; n = 3; break;
        default: break;
    }
    std::size_t def = 0;
    switch (type & MB_DEFMASK) {
        case MB_DEFBUTTON2: def = 1; break;
        case MB_DEFBUTTON3: def = 2; break;
        default: break;
    }
    return buttons[def < n ? def : 0];
}

void log_message_box(const std::string& caption, const std::string& text) noexcept {
    try {
        std::string line = "MessageBox suppressed (headless): [";
        line += caption;
        line += "] ";
        line += text;
        core::DiagnosticsSystem::log(core::LogLevel::Warn, kSubsystem, line);
    } catch (...) {
    }
    diag("MessageBox suppressed in headless mode; default button returned");
}

int WINAPI pz_MessageBoxW(HWND hwnd, LPCWSTR text, LPCWSTR caption, UINT type) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st != nullptr && !st->headless()) {
        return MessageBoxW(lookup(*st, hwnd) ? hwnd : nullptr, text, caption, type);
    }
    if (st != nullptr) st->message_boxes_suppressed.fetch_add(1u, std::memory_order_relaxed);
    log_message_box(narrow(caption, 128u), narrow(text, 384u));
    return default_button_result(type);
}

int WINAPI pz_MessageBoxA(HWND hwnd, LPCSTR text, LPCSTR caption, UINT type) {
    CallScope scope{PZ_FRAME_MARKER};
    State* const st = scope.state();
    if (st != nullptr && !st->headless()) {
        return MessageBoxA(lookup(*st, hwnd) ? hwnd : nullptr, text, caption, type);
    }
    if (st != nullptr) st->message_boxes_suppressed.fetch_add(1u, std::memory_order_relaxed);
    log_message_box(bounded(caption, 128u), bounded(text, 384u));
    return default_button_result(type);
}

// --- Thin W/A entry points -----------------------------------------------------------------------

ATOM WINAPI pz_RegisterClassExW(const WNDCLASSEXW* wc) { return register_class_ex_impl<true>(wc); }
ATOM WINAPI pz_RegisterClassExA(const WNDCLASSEXA* wc) { return register_class_ex_impl<false>(wc); }
ATOM WINAPI pz_RegisterClassW(const WNDCLASSW* wc) { return register_class_impl<true>(wc); }
ATOM WINAPI pz_RegisterClassA(const WNDCLASSA* wc) { return register_class_impl<false>(wc); }
BOOL WINAPI pz_UnregisterClassW(LPCWSTR n, HINSTANCE h) { return unregister_class_impl<true>(n, h); }
BOOL WINAPI pz_UnregisterClassA(LPCSTR n, HINSTANCE h) { return unregister_class_impl<false>(n, h); }
HWND WINAPI pz_CreateWindowExW(DWORD ex, LPCWSTR cls, LPCWSTR name, DWORD style, int x, int y, int w, int h,
                               HWND parent, HMENU menu, HINSTANCE hinst, LPVOID param) {
    return create_window_impl<true>(ex, cls, name, style, x, y, w, h, parent, menu, hinst, param);
}
HWND WINAPI pz_CreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR name, DWORD style, int x, int y, int w, int h,
                               HWND parent, HMENU menu, HINSTANCE hinst, LPVOID param) {
    return create_window_impl<false>(ex, cls, name, style, x, y, w, h, parent, menu, hinst, param);
}

// Exact-prototype guarantee: every interposed entry point has the host function's type.
#define PZ_ASSERT_PROTO(fn) static_assert(std::is_same_v<decltype(&pz_##fn), decltype(&::fn)>, #fn)
PZ_ASSERT_PROTO(RegisterClassExW);
PZ_ASSERT_PROTO(RegisterClassExA);
PZ_ASSERT_PROTO(RegisterClassW);
PZ_ASSERT_PROTO(RegisterClassA);
PZ_ASSERT_PROTO(UnregisterClassW);
PZ_ASSERT_PROTO(UnregisterClassA);
PZ_ASSERT_PROTO(CreateWindowExW);
PZ_ASSERT_PROTO(CreateWindowExA);
PZ_ASSERT_PROTO(DestroyWindow);
PZ_ASSERT_PROTO(ShowWindow);
PZ_ASSERT_PROTO(UpdateWindow);
PZ_ASSERT_PROTO(GetMessageW);
PZ_ASSERT_PROTO(GetMessageA);
PZ_ASSERT_PROTO(PeekMessageW);
PZ_ASSERT_PROTO(PeekMessageA);
PZ_ASSERT_PROTO(DefWindowProcW);
PZ_ASSERT_PROTO(DefWindowProcA);
PZ_ASSERT_PROTO(PostMessageW);
PZ_ASSERT_PROTO(PostMessageA);
PZ_ASSERT_PROTO(SendMessageW);
PZ_ASSERT_PROTO(SendMessageA);
PZ_ASSERT_PROTO(BeginPaint);
PZ_ASSERT_PROTO(ValidateRect);
PZ_ASSERT_PROTO(InvalidateRect);
PZ_ASSERT_PROTO(SetWindowPos);
PZ_ASSERT_PROTO(MoveWindow);
PZ_ASSERT_PROTO(SetWindowTextW);
PZ_ASSERT_PROTO(SetWindowTextA);
PZ_ASSERT_PROTO(GetWindowLongPtrW);
PZ_ASSERT_PROTO(GetWindowLongPtrA);
PZ_ASSERT_PROTO(SetWindowLongPtrW);
PZ_ASSERT_PROTO(SetWindowLongPtrA);
PZ_ASSERT_PROTO(GetWindowLongW);
PZ_ASSERT_PROTO(GetWindowLongA);
PZ_ASSERT_PROTO(SetWindowLongW);
PZ_ASSERT_PROTO(SetWindowLongA);
PZ_ASSERT_PROTO(LoadCursorW);
PZ_ASSERT_PROTO(LoadCursorA);
PZ_ASSERT_PROTO(LoadIconW);
PZ_ASSERT_PROTO(LoadIconA);
PZ_ASSERT_PROTO(SetCursor);
PZ_ASSERT_PROTO(ShowCursor);
PZ_ASSERT_PROTO(SetForegroundWindow);
PZ_ASSERT_PROTO(SetFocus);
PZ_ASSERT_PROTO(GetForegroundWindow);
PZ_ASSERT_PROTO(GetActiveWindow);
PZ_ASSERT_PROTO(GetFocus);
PZ_ASSERT_PROTO(IsWindowVisible);
PZ_ASSERT_PROTO(IsIconic);
PZ_ASSERT_PROTO(GetKeyState);
PZ_ASSERT_PROTO(GetAsyncKeyState);
PZ_ASSERT_PROTO(MessageBoxW);
PZ_ASSERT_PROTO(MessageBoxA);
PZ_ASSERT_PROTO(MsgWaitForMultipleObjects);
PZ_ASSERT_PROTO(MsgWaitForMultipleObjectsEx);
#undef PZ_ASSERT_PROTO

// --- Symbol table -------------------------------------------------------------------------------

struct InterposedEntry {
    std::string_view module;
    std::string_view name;
    void* fn;
};

#define PZ_ENTRY(mod, fn) InterposedEntry{mod, #fn, reinterpret_cast<void*>(&pz_##fn)}
const InterposedEntry kInterposed[] = {
    PZ_ENTRY(kUser32, RegisterClassExW),   PZ_ENTRY(kUser32, RegisterClassExA),
    PZ_ENTRY(kUser32, RegisterClassW),     PZ_ENTRY(kUser32, RegisterClassA),
    PZ_ENTRY(kUser32, UnregisterClassW),   PZ_ENTRY(kUser32, UnregisterClassA),
    PZ_ENTRY(kUser32, CreateWindowExW),    PZ_ENTRY(kUser32, CreateWindowExA),
    PZ_ENTRY(kUser32, DestroyWindow),      PZ_ENTRY(kUser32, ShowWindow),
    PZ_ENTRY(kUser32, UpdateWindow),       PZ_ENTRY(kUser32, GetMessageW),
    PZ_ENTRY(kUser32, GetMessageA),        PZ_ENTRY(kUser32, PeekMessageW),
    PZ_ENTRY(kUser32, PeekMessageA),       PZ_ENTRY(kUser32, DefWindowProcW),
    PZ_ENTRY(kUser32, DefWindowProcA),     PZ_ENTRY(kUser32, PostMessageW),
    PZ_ENTRY(kUser32, PostMessageA),       PZ_ENTRY(kUser32, SendMessageW),
    PZ_ENTRY(kUser32, SendMessageA),       PZ_ENTRY(kUser32, BeginPaint),
    PZ_ENTRY(kUser32, ValidateRect),       PZ_ENTRY(kUser32, InvalidateRect),
    PZ_ENTRY(kUser32, SetWindowPos),       PZ_ENTRY(kUser32, MoveWindow),
    PZ_ENTRY(kUser32, SetWindowTextW),     PZ_ENTRY(kUser32, SetWindowTextA),
    PZ_ENTRY(kUser32, GetWindowLongPtrW),  PZ_ENTRY(kUser32, GetWindowLongPtrA),
    PZ_ENTRY(kUser32, SetWindowLongPtrW),  PZ_ENTRY(kUser32, SetWindowLongPtrA),
    PZ_ENTRY(kUser32, GetWindowLongW),     PZ_ENTRY(kUser32, GetWindowLongA),
    PZ_ENTRY(kUser32, SetWindowLongW),     PZ_ENTRY(kUser32, SetWindowLongA),
    PZ_ENTRY(kUser32, LoadCursorW),        PZ_ENTRY(kUser32, LoadCursorA),
    PZ_ENTRY(kUser32, LoadIconW),          PZ_ENTRY(kUser32, LoadIconA),
    PZ_ENTRY(kUser32, SetCursor),          PZ_ENTRY(kUser32, ShowCursor),
    PZ_ENTRY(kUser32, SetForegroundWindow), PZ_ENTRY(kUser32, SetFocus),
    PZ_ENTRY(kUser32, GetForegroundWindow), PZ_ENTRY(kUser32, GetActiveWindow),
    PZ_ENTRY(kUser32, GetFocus),           PZ_ENTRY(kUser32, IsWindowVisible),
    PZ_ENTRY(kUser32, IsIconic),           PZ_ENTRY(kUser32, GetKeyState),
    PZ_ENTRY(kUser32, GetAsyncKeyState),   PZ_ENTRY(kUser32, MessageBoxW),
    PZ_ENTRY(kUser32, MessageBoxA),        PZ_ENTRY(kUser32, MsgWaitForMultipleObjects),
    PZ_ENTRY(kUser32, MsgWaitForMultipleObjectsEx),
    PZ_ENTRY(kUser32, WaitMessage),  // WP-G2
};
#undef PZ_ENTRY

struct ForwardedEntry {
    std::string_view module;
    const char* name;
};

// Pure functions without desktop, file-system or guest-state side effects: bound to the host
// export loaded from the system directory.
const ForwardedEntry kForwarded[] = {
    {kUser32, "TranslateMessage"},   {kUser32, "DispatchMessageW"},  {kUser32, "DispatchMessageA"},
    {kUser32, "PostQuitMessage"},    {kUser32, "EndPaint"},          {kUser32, "GetClientRect"},
    {kUser32, "GetWindowRect"},      {kUser32, "AdjustWindowRect"},  {kUser32, "AdjustWindowRectEx"},
    {kUser32, "GetSystemMetrics"},   {kUser32, "GetDC"},             {kUser32, "ReleaseDC"},
    {kUser32, "IsWindow"},           {kUser32, "GetMonitorInfoW"},   {kUser32, "MonitorFromWindow"},
    {kUser32, "CallWindowProcW"},    {kUser32, "CallWindowProcA"},   {kGdi32, "GetStockObject"},
};

// Deliberately unsupported in M11-A (spec 2.4): recorded as Rejected, never bound.
const ForwardedEntry kRejected[] = {
    {kUser32, "DialogBoxParamW"},    {kUser32, "DialogBoxParamA"},    {kUser32, "CreateDialogParamW"},
    {kUser32, "CreateDialogParamA"}, {kUser32, "CreateMenu"},         {kUser32, "SetMenu"},
    {kUser32, "LoadMenuW"},          {kUser32, "TrackPopupMenu"},     {kUser32, "SetWindowsHookExW"},
    {kUser32, "SetWindowsHookExA"},  {kUser32, "RegisterRawInputDevices"}, {kUser32, "GetRawInputData"},
    {kUser32, "OpenClipboard"},      {kUser32, "SetClipboardData"},   {kUser32, "GetClipboardData"},
    {kUser32, "SetCursorPos"},       {kUser32, "ClipCursor"},         {kUser32, "SendInput"},
    {kUser32, "ChangeDisplaySettingsW"}, {kUser32, "ChangeDisplaySettingsExW"}, {kUser32, "ExitWindowsEx"},
    {kGdi32, "BitBlt"},              {kGdi32, "CreateCompatibleDC"},  {kGdi32, "TextOutW"},
};

void ledger_record(ImportLedgerSink* ledger, std::string_view module, std::string_view name,
                   ImportDisposition disp) noexcept {
    if (ledger == nullptr) {
        return;
    }
    ImportRecord rec{};
    rec.provider = WindowProvider::kProviderName;
    rec.module_name = module;
    rec.symbol_name = name;
    rec.disposition = disp;
    ledger->record(rec);
}

[[nodiscard]] HMODULE system_module(const wchar_t* name) noexcept {
    // Loaded once per host process from the system directory only, never freed (host
    // forwarded addresses stay valid for the process lifetime).
    return LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

}  // namespace

// =================================================================================================

WindowProvider::WindowProvider(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}

WindowProvider::~WindowProvider() {
    on_guest_process_exit();
}

core::Result<std::unique_ptr<WindowProvider>> WindowProvider::create(const WindowProviderConfig& config) noexcept {
    if (config.max_windows == 0u || config.max_windows > WindowProviderConfig::kHardMaxWindows ||
        config.max_classes == 0u || config.max_classes > WindowProviderConfig::kHardMaxClasses) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "WindowProviderConfig limits out of range"));
    }
    try {
        auto st = std::make_shared<State>();
        st->cfg = config;
        st->windows.reserve(config.max_windows);
        st->classes.reserve(config.max_classes);
        return std::unique_ptr<WindowProvider>(new WindowProvider(std::move(st)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM creating WindowProvider"));
    }
}

core::Status WindowProvider::attach(const AbiProviderContext& ctx) noexcept {
    if (ctx.registry == nullptr || ctx.process == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "WindowProvider::attach requires registry and process"));
    }
    {
        std::lock_guard lk(state_->mu);
        if (state_->attached) {
            return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                     "WindowProvider already attached"));
        }
    }
    const HMODULE user32 = system_module(L"user32.dll");
    const HMODULE gdi32 = system_module(L"gdi32.dll");
    if (user32 == nullptr || gdi32 == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32,
                                                 "user32.dll/gdi32.dll not loadable from the system directory",
                                                 GetLastError()));
    }
    ensure_private_messages();
    init_fault_guard_ranges();
    if (g_wake_msg.load() == 0u || g_destroy_msg.load() == 0u) {
        return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32,
                                                 "RegisterWindowMessageW failed", GetLastError()));
    }
    if (!set_active_state(state_)) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                 "another WindowProvider is attached in this host process"));
    }
    {
        std::lock_guard lk(state_->mu);
        state_->process = ctx.process;
        state_->ledger = ctx.ledger;
        state_->mode = ctx.process->window_mode();
        state_->exit_event = static_cast<HANDLE>(ctx.process->exit_requested_event());
        state_->guest_base = ctx.process->guest_image_base();
        state_->attached = true;
        state_->exiting = false;
        state_->foreground = state_->active = state_->focus = nullptr;
        state_->cursor = nullptr;
        state_->cursor_display_count = 0;
    }

    auto fail = [&](const core::Error& e) -> core::Status {
        on_guest_process_exit();
        return std::unexpected(e);
    };
    try {
        for (const auto& e : kInterposed) {
            if (auto s = ctx.registry->register_symbol(
                    e.module, e.name, core::HostVirtAddr{reinterpret_cast<std::uintptr_t>(e.fn)});
                !s.has_value()) {
                return fail(s.error());
            }
            ledger_record(ctx.ledger, e.module, e.name, ImportDisposition::Interposed);
        }
        for (const auto& e : kForwarded) {
            const HMODULE mod = (e.module == kGdi32) ? gdi32 : user32;
            const FARPROC fn = GetProcAddress(mod, e.name);
            if (fn == nullptr) {
                ledger_record(ctx.ledger, e.module, e.name, ImportDisposition::Rejected);
                core::CompatibilityDiagnostics::instance().record(
                    core::DiagnosticCategory::UnresolvedImportSymbol, core::ErrorCategory::UnsupportedFeature,
                    kSubsystem, e.name);
                continue;
            }
            if (auto s = ctx.registry->register_symbol(
                    e.module, e.name, core::HostVirtAddr{reinterpret_cast<std::uintptr_t>(fn)});
                !s.has_value()) {
                return fail(s.error());
            }
            ledger_record(ctx.ledger, e.module, e.name, ImportDisposition::HostForwarded);
        }
        for (const auto& e : kRejected) {
            ledger_record(ctx.ledger, e.module, e.name, ImportDisposition::Rejected);
        }
    } catch (const std::bad_alloc&) {
        return fail(core::Error::make(core::ErrorCategory::OutOfMemory, "OOM registering USER32 symbols"));
    }
    return core::Status{};
}

void WindowProvider::on_guest_process_exit() noexcept {
    State& st = *state_;
    struct Victim {
        HWND hwnd;
        DWORD owner;
        bool unicode;
        bool top_level;
    };
    std::vector<Victim> victims;
    std::vector<State::ClassRecord> classes;
    {
        std::lock_guard lk(st.mu);
        if (!st.attached) {
            return;
        }
        st.exiting = true;
        try {
            victims.reserve(st.windows.size());
            for (auto& [h, rec] : st.windows) {
                rec.guest_proc = nullptr;  // Detach guest code: no guest frames run during teardown.
                victims.push_back(Victim{h, rec.owner_tid, rec.unicode, rec.parent == nullptr});
            }
            classes = st.classes;
        } catch (...) {
            // Fall through with whatever was captured; leftovers are reported below.
        }
    }

    const DWORD self = GetCurrentThreadId();
    const UINT destroy_msg = g_destroy_msg.load();
    // Owner threads that did not answer a destroy request in time (blocked, e.g. inside a guest
    // callback): their remaining windows are not waited for again, so teardown is bounded by
    // one timeout per owner thread. The queued request still destroys the window if the owner
    // ever processes it.
    std::vector<DWORD> unresponsive;
    auto destroy_one = [&](const Victim& v) {
        if (IsWindow(v.hwnd) == FALSE) {
            return;
        }
        DWORD pid = 0;
        if (GetWindowThreadProcessId(v.hwnd, &pid) != v.owner || pid != GetCurrentProcessId()) {
            return;  // Handle reused by someone else: never touch it.
        }
        if (v.owner == self) {
            // Works also when this thread's guest callbacks were abandoned by the exit path
            // (measured: DestroyWindow succeeds from the anchor frame after an abandoned
            // WM_CREATE, WM_CLOSE, WM_DESTROY or nested SendMessage).
            DestroyWindow(v.hwnd);
            return;
        }
        if (std::find(unresponsive.begin(), unresponsive.end(), v.owner) != unresponsive.end()) {
            return;
        }
        bool alive = false;
        {
            std::lock_guard lk(st.mu);
            alive = st.owner_thread_alive_locked(v.owner);
            if (alive) {
                if (auto* rec = st.find_locked(v.hwnd); rec != nullptr && !rec->guest_class) {
                    // System-class window: route through the trampoline so it can be destroyed
                    // on its owner thread.
                    rec->guest_proc = nullptr;
                }
            }
        }
        if (!alive) {
            return;  // The OS destroys a thread's windows when the thread ends.
        }
        const LONG_PTR proc = GetWindowLongPtrW(v.hwnd, GWLP_WNDPROC);
        if (proc != reinterpret_cast<LONG_PTR>(&trampoline_proc<true>) &&
            proc != reinterpret_cast<LONG_PTR>(&trampoline_proc<false>)) {
            SetWindowLongPtrW(v.hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&trampoline_proc<true>));
        }
        DWORD_PTR ack = 0;
        if (SendMessageTimeoutW(v.hwnd, destroy_msg, kDestroyCookie, 0, SMTO_BLOCK | SMTO_ERRORONEXIT,
                                st.cfg.cross_thread_destroy_timeout_ms, &ack) == 0 &&
            IsWindow(v.hwnd) != FALSE) {
            try {
                unresponsive.push_back(v.owner);
            } catch (...) {
            }
        }
    };
    for (const auto& v : victims) {
        if (v.top_level) destroy_one(v);
    }
    for (const auto& v : victims) {
        if (!v.top_level) destroy_one(v);
    }

    std::uint64_t leaked = 0;
    for (const auto& v : victims) {
        DWORD pid = 0;
        if (IsWindow(v.hwnd) != FALSE && GetWindowThreadProcessId(v.hwnd, &pid) == v.owner &&
            pid == GetCurrentProcessId()) {
            ++leaked;
            diag("guest exit: window could not be destroyed on its owner thread", core::ErrorCategory::InvalidState,
                 reinterpret_cast<std::uintptr_t>(v.hwnd));
        }
    }
    for (const auto& c : classes) {
        if (UnregisterClassW(reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(c.atom)), c.hinstance) != FALSE) {
            st.classes_unregistered.fetch_add(1u, std::memory_order_relaxed);
        } else {
            ++leaked;
            diag("guest exit: window class could not be unregistered", core::ErrorCategory::InvalidState, c.atom);
        }
    }
    st.leaked_at_exit.fetch_add(leaked, std::memory_order_relaxed);

    {
        std::lock_guard lk(st.mu);
        for (const auto& v : victims) {
            if (st.windows.erase(v.hwnd) != 0u) {
                st.windows_destroyed.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        st.windows.clear();
        st.classes.clear();
        for (auto& t : st.threads) {
            if (t.handle != nullptr) {
                CloseHandle(t.handle);
            }
        }
        st.threads.clear();
        st.reserved_windows = 0;
        st.reserved_classes = 0;
        ++st.generation;  // Reservations of frames still open on other threads are void now.
        st.foreground = st.active = st.focus = nullptr;
        st.attached = false;
        st.exiting = false;
        st.process = nullptr;
        st.ledger = nullptr;
        st.exit_event = nullptr;
    }
    clear_active_state(&st);
}

void WindowProvider::on_guest_thread_exit() noexcept {
    // Called by the guest runtime in the guest thread's host base frame once no guest frame of the
    // thread is left (AbiProvider contract); no provider entry point calls it, so it never runs
    // inside an open provider frame. Every provider frame still recorded on this thread was
    // therefore abandoned and is popped unconditionally - wherever it lay on the stack relative to
    // this function's own frame (a marker comparison would miss abandoned frames that lie above the
    // runtime's notification frame). The thread's State reference is dropped with them.
    ThreadCalls& tc = t_calls;
    tc.pop_to(~static_cast<std::uintptr_t>(0u), 0u);
    release_pin(tc.pin);

    State& st = *state_;
    const DWORD self = GetCurrentThreadId();
    struct Victim {
        HWND hwnd;
        bool top_level;
    };
    std::vector<Victim> victims;
    {
        std::lock_guard lk(st.mu);
        if (State::ThreadRecord* t = st.find_thread_locked(self); t != nullptr) {
            st.reserved_windows = st.reserved_windows >= t->reserved_windows ? st.reserved_windows - t->reserved_windows : 0u;
            t->reserved_windows = 0;
        }
        try {
            for (auto& [h, rec] : st.windows) {
                if (rec.owner_tid == self) {
                    rec.guest_proc = nullptr;  // The thread is ending: no guest code runs (as on Windows).
                    victims.push_back(Victim{h, rec.parent == nullptr});
                }
            }
        } catch (...) {
            // Windows not captured here are destroyed by the OS when the thread ends.
        }
    }
    // On the creating thread, top-level windows first (their children go with them).
    for (int pass = 0; pass < 2; ++pass) {
        for (const auto& v : victims) {
            if (v.top_level == (pass == 0) && IsWindow(v.hwnd) != FALSE &&
                GetWindowThreadProcessId(v.hwnd, nullptr) == self) {
                DestroyWindow(v.hwnd);
            }
        }
    }
    {
        std::lock_guard lk(st.mu);
        for (const auto& v : victims) {
            if (IsWindow(v.hwnd) == FALSE) {
                st.forget_window_locked(v.hwnd);
            }
        }
        st.prune_idle_threads_locked();
    }
    if (!victims.empty()) {
        st.thread_teardowns.fetch_add(1u, std::memory_order_relaxed);
    }
    if (tc.depth == 0u) {
        release_pin(tc.pin);
    }
}

std::uint32_t WindowProvider::live_state_objects() noexcept {
    return State::g_live_states.load(std::memory_order_relaxed);
}

void WindowProvider::set_input_withheld(bool withheld) noexcept {
    state_->input_withheld.store(withheld, std::memory_order_relaxed);
}

bool WindowProvider::input_withheld() const noexcept {
    return state_->input_withheld.load(std::memory_order_relaxed);
}

bool WindowProvider::owns_window(void* hwnd) const noexcept {
    const HWND h = static_cast<HWND>(hwnd);
    {
        std::lock_guard lk(state_->mu);
        if (!state_->attached || state_->find_locked(h) == nullptr) {
            return false;
        }
    }
    return IsWindow(h) != FALSE;
}

WindowProviderStats WindowProvider::stats() const noexcept {
    const State& st = *state_;
    WindowProviderStats s{};
    s.input_messages_withheld = st.input_messages_withheld.load(std::memory_order_relaxed);
    s.classes_registered = st.classes_registered.load(std::memory_order_relaxed);
    s.classes_unregistered = st.classes_unregistered.load(std::memory_order_relaxed);
    s.windows_created = st.windows_created.load(std::memory_order_relaxed);
    s.windows_destroyed = st.windows_destroyed.load(std::memory_order_relaxed);
    s.synthesized_paints = st.synthesized_paints.load(std::memory_order_relaxed);
    s.callback_boundary_faults = st.callback_boundary_faults.load(std::memory_order_relaxed);
    s.quota_rejections = st.quota_rejections.load(std::memory_order_relaxed);
    s.rejected_calls = st.rejected_calls.load(std::memory_order_relaxed);
    s.message_boxes_suppressed = st.message_boxes_suppressed.load(std::memory_order_relaxed);
    s.exit_cancellations = st.exit_cancellations.load(std::memory_order_relaxed);
    s.leaked_at_exit = st.leaked_at_exit.load(std::memory_order_relaxed);
    s.abandoned_frames = st.abandoned_frames.load(std::memory_order_relaxed);
    s.untracked_frames = st.untracked_frames.load(std::memory_order_relaxed);
    s.thread_teardowns = st.thread_teardowns.load(std::memory_order_relaxed);
    s.stale_records_pruned = st.stale_records_pruned.load(std::memory_order_relaxed);
    s.pinned_threads = st.pinned_threads.load(std::memory_order_relaxed);
    std::lock_guard lk(st.mu);
    s.live_windows = static_cast<std::uint32_t>(st.windows.size());
    s.live_classes = static_cast<std::uint32_t>(st.classes.size());
    s.pending_window_reservations = st.reserved_windows;
    s.owner_threads = static_cast<std::uint32_t>(st.threads.size());
    return s;
}

std::vector<void*> WindowProvider::live_windows() const {
    std::vector<void*> out;
    std::lock_guard lk(state_->mu);
    out.reserve(state_->windows.size());
    for (const auto& [h, rec] : state_->windows) {
        out.push_back(h);
    }
    return out;
}

std::vector<std::uint16_t> WindowProvider::live_class_atoms() const {
    std::vector<std::uint16_t> out;
    std::lock_guard lk(state_->mu);
    out.reserve(state_->classes.size());
    for (const auto& c : state_->classes) {
        out.push_back(c.atom);
    }
    return out;
}

}  // namespace pz::abi
