// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-057 / M11-A spec section 2.4: USER32/GDI32 window provider. Guest windows are real host
// top-level windows that, in WindowMode::Headless, are never shown, activated or focused; paint
// semantics are reproduced by synthesizing WM_PAINT for windows the guest has shown and not
// validated. Every window and class is tracked per guest process and released at guest exit.
//
// Lock level: WindowProvider state lock is a leaf (Level 5.6). It is never held while calling
// guest code, host USER32 functions that can dispatch messages (SendMessage, DestroyWindow,
// CreateWindowEx, DefWindowProc, ShowWindow, SetWindowPos, message retrieval) or any wait.
//
// Guest exit from inside a callback (ADR-055) abandons provider frames without unwinding; no
// provider frame owns an object or a pending counter across a guest call (see window_provider.cpp).
// Once the guest process exit is requested, GetMessage/PeekMessage report WM_QUIT before any
// queued message (after delivering pending cross-thread sent messages).

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "pz/abi/abi_provider.hpp"
#include "pz/core/error.hpp"

namespace pz::abi {

// Narrow query interface the DXGI bridge uses to restrict swapchain targets (ADR-058).
class WindowOwnershipQuery {
public:
    virtual ~WindowOwnershipQuery() = default;
    // True if hwnd (an HWND) is a live window created by the guest through this provider.
    [[nodiscard]] virtual bool owns_window(void* hwnd) const noexcept = 0;
};

struct WindowProviderConfig {
    static constexpr std::uint32_t kHardMaxWindows = 1024u;
    static constexpr std::uint32_t kHardMaxClasses = 256u;

    std::uint32_t max_windows{64u};  // 1..kHardMaxWindows; CreateWindowEx beyond fails.
    std::uint32_t max_classes{32u};  // 1..kHardMaxClasses; RegisterClass beyond fails.
    // At guest exit, windows owned by another live thread are destroyed by a message sent to
    // that thread; this bounds the wait for each such window.
    std::uint32_t cross_thread_destroy_timeout_ms{2'000u};
};

struct WindowProviderStats {
    std::uint64_t classes_registered{0};
    std::uint64_t classes_unregistered{0};
    std::uint64_t windows_created{0};
    std::uint64_t windows_destroyed{0};
    std::uint64_t synthesized_paints{0};
    std::uint64_t quota_rejections{0};      // Bounded-count failures (ERROR_NOT_ENOUGH_QUOTA).
    std::uint64_t rejected_calls{0};        // Calls refused (foreign window, unsupported feature).
    std::uint64_t message_boxes_suppressed{0};
    std::uint64_t exit_cancellations{0};    // Message waits ended by the exit-requested event.
    std::uint64_t leaked_at_exit{0};        // Windows/classes that could not be released at exit.
    // ADR-055 exit path: provider call frames found abandoned (the guest thread was ended from
    // inside a guest callback the frame had called); reconciled, never leaked.
    std::uint64_t abandoned_frames{0};
    // Provider calls nested deeper than the per-thread frame record (256 open provider frames on
    // one thread). They work normally; a window reservation such a call holds is tracked on the
    // thread only and, if the thread ends inside the call, released by on_guest_thread_exit /
    // thread-end pruning / on_guest_process_exit rather than by frame.
    std::uint64_t untracked_frames{0};
    // D-5 (W2B-14): guest exceptions found about to leave a window procedure across a user-mode
    // callback boundary (a real one, ntdll!KiUserCallbackDispatcher, or a message the provider
    // delivers where Windows would deliver it from kernel mode), on a guest thread. After the
    // guest's unhandled-exception filter was consulted, each ended the guest thread and process
    // with STATUS_FATAL_USER_CALLBACK_EXCEPTION (not the host process) - unless that filter ended
    // the process itself or continued execution.
    std::uint64_t callback_boundary_faults{0};
    std::uint64_t thread_teardowns{0};     // on_guest_thread_exit calls that destroyed windows.
    std::uint64_t stale_records_pruned{0};  // Records of windows/reservations whose thread ended.
    // Keyboard and mouse messages that were not delivered to a guest window while the input was withheld
    // (set_input_withheld).
    std::uint64_t input_messages_withheld{0};
    std::uint32_t live_windows{0};
    std::uint32_t live_classes{0};
    std::uint32_t pending_window_reservations{0};  // CreateWindowEx calls in flight.
    std::uint32_t owner_threads{0};                // Tracked window-owner threads (bounded).
    std::uint32_t pinned_threads{0};               // Threads holding a reference to the state.
};

class WindowProvider final : public AbiProvider, public WindowOwnershipQuery {
public:
    static constexpr std::string_view kProviderName = "pz.abi.window";

    // Fails with InvalidArgument for out-of-range limits.
    [[nodiscard]] static core::Result<std::unique_ptr<WindowProvider>> create(
        const WindowProviderConfig& config = {}) noexcept;

    ~WindowProvider() override;
    WindowProvider(const WindowProvider&) = delete;
    WindowProvider& operator=(const WindowProvider&) = delete;

    [[nodiscard]] std::string_view name() const noexcept override { return kProviderName; }

    // Registers USER32.dll / GDI32.dll entry points. Only one WindowProvider may be attached in
    // a host process at a time (guest imports are context-free function pointers); a second
    // concurrent attach fails with InvalidState.
    [[nodiscard]] core::Status attach(const AbiProviderContext& ctx) noexcept override;

    // Destroys every tracked window on its creating thread (directly when that is the calling
    // thread, otherwise via a message sent to the live owner thread), then unregisters every
    // tracked class. Guest window procedures are detached first, so no guest code runs during
    // teardown. Idempotent; the provider can be attached again afterwards.
    void on_guest_process_exit() noexcept override;

    // Per-thread exit notification (ADR-055). Call on a guest thread that is ending - including
    // one ended by the non-returning exit path from inside a guest callback - from its host base
    // frame (GuestThreadHooks::on_finish). Destroys the windows that thread created, on that
    // thread, without running guest code (as Windows does when a thread ends), reconciles the
    // provider frames the exit abandoned and releases the thread's state reference. Without this
    // call the OS destroys the windows when the thread ends and the provider reconciles its
    // records lazily. Safe to call on any thread, any number of times.
    void on_guest_thread_exit() noexcept override;

    // Number of provider state objects alive in this host process (leak evidence for tests: a
    // state outlives its provider only while a thread still runs inside a provider call).
    [[nodiscard]] static std::uint32_t live_state_objects() noexcept;

    [[nodiscard]] bool owns_window(void* hwnd) const noexcept override;

    // Input isolation for a desktop guest: while withheld, the key-down, character, mouse-move, mouse-button-
    // down, wheel and raw-input messages to the guest's windows are not delivered (the system's default
    // handling runs instead); releases still are, so nothing stays pressed. Any thread; takes effect for the
    // next message. This is what the window procedure sees - a guest that polls the keyboard or the mouse
    // itself (GetAsyncKeyState, GetCursorPos, DirectInput) is not stopped by it.
    void set_input_withheld(bool withheld) noexcept;
    [[nodiscard]] bool input_withheld() const noexcept;

    [[nodiscard]] WindowProviderStats stats() const noexcept;
    // HWNDs currently tracked (for tests and gate evidence).
    [[nodiscard]] std::vector<void*> live_windows() const;
    // Class atoms currently tracked.
    [[nodiscard]] std::vector<std::uint16_t> live_class_atoms() const;

    struct State;  // Implementation detail (src/abi/window/).

private:
    explicit WindowProvider(std::shared_ptr<State> state) noexcept;
    std::shared_ptr<State> state_;
};

}  // namespace pz::abi
