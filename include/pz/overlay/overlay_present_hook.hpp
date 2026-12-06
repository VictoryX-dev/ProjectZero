// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The in-game overlay as a present hook of the DXGI bridge (pz/abi/present_hook.hpp): draws the
// overlay into the guest's back buffer on the guest's queue just before every host Present.
// Header-only dependency on the abi seam; pz_overlay does not link pz_abi.

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <dxgiformat.h>

#include "pz/abi/console_input.hpp"
#include "pz/abi/game_ui_host.hpp"
#include "pz/abi/present_hook.hpp"
#include "pz/core/error.hpp"
#include "pz/overlay/dialog.hpp"
#include "pz/overlay/overlay.hpp"
#include "pz/overlay/pad_navigation.hpp"
#include "pz/overlay/quick_settings.hpp"

namespace pz::overlay {

// "F1" .. "F12" -> virtual-key code (VK_F1 .. VK_F12). Anything else: nullopt.
[[nodiscard]] std::optional<std::uint32_t> parse_overlay_hotkey(std::string_view name) noexcept;

struct OverlayPresentHookOptions {
    bool enabled_at_start{true};  // The overlay is visible from the first present.
    OverlayMode mode{OverlayMode::Minimal};
    // Toggles visibility on the key-down edge; F1..F12. Shift + the hotkey opens / closes the quick
    // settings menu (opening it makes the overlay visible).
    std::string hotkey{"F10"};
    std::uint32_t refresh_rate_hz{4};  // Statistics / metrics refresh and sampling rate, 1..60.
    // Appearance (see OverlayCreateInfo). Opacity 20..100 and text size 50..250, in percent.
    OverlayPosition position{OverlayPosition::TopLeft};
    std::uint32_t opacity_percent{100};
    std::uint32_t text_size_percent{100};
    // Upper bound of every wait for the hook's own GPU work (before reusing a frame slot, at
    // swap-chain release and at guest exit).
    std::uint32_t gpu_wait_timeout_ms{3000};
    // What the embedder can change on the presenter, for the quick settings menu: the setters and
    // the current values. VSync / FPS limit are changeable in the menu only when both their setter
    // and their current value are supplied; otherwise they are shown as unsupported. The setters
    // run on the presenting thread inside before_present() and must not call back into the hook;
    // they return false when the presenter could not apply the value.
    QuickSettingsPresenterControls quick_settings{};
    // What the embedder can change on the controllers (the vibration row); unsupported when not supplied.
    QuickSettingsInputControls quick_settings_input{};
    // Key source: "is virtual key `vk` down right now". Empty (the default): the real keyboard
    // (GetAsyncKeyState), polled only while the swap chain's window is the foreground window. A
    // supplied function is used as it is, without the foreground rule (for tests).
    std::function<bool(std::uint32_t vk)> key_down{};
    // Controller source: the reading of host pad `slot` (0..3, as ConsoleInputSource::poll_gamepad: false
    // when none is connected there). Empty (the default): no controller navigation. Pads are read only
    // while the swap chain's window is the foreground window, or always when `key_down` is supplied. The
    // functions are called on the presenting thread, once per slot per present, and must not call back
    // into the hook. The chord (kOverlayPadChord, pad_navigation.hpp) opens and closes the quick settings
    // menu; while the menu or a dialog is open the d-pad / left stick move, A changes, B closes.
    std::function<bool(std::uint32_t slot, abi::HostGamepadState& out)> pad_state{};
    // Milliseconds on a monotonic clock (the repeat of a held direction). Empty: steady_clock.
    std::function<std::uint64_t()> now_ms{};
    // Input isolation: called with true when the quick settings menu or a dialog takes the input, with
    // false when the last of them is gone. From the presenting thread, or from the thread that opens a
    // dialog (set_game_ui_host); it must be quick, thread-safe and must not call back into the hook. The
    // embedder withholds the title's input while true (GatedConsoleInputSource, the window provider).
    std::function<void(bool captured)> input_capture{};
    // Test support: after the N-th drawn frame (1-based, 0: never) the hook copies that back buffer
    // back to the CPU (queue idle wait included) so that take_readback() can return it.
    std::uint64_t readback_after_drawn_frame{0};
};

struct OverlayPresentHookCounters {
    std::uint64_t presents_seen{0};
    std::uint64_t frames_drawn{0};
    // Presents on which the overlay was visible but could not be drawn (reason: last_skip_reason).
    std::uint64_t presents_skipped{0};
    std::string last_skip_reason{};
    // Distinct (swap chain, back-buffer format) pairs the overlay refuses to draw to; each is
    // reported once, nothing is drawn with a wrong colour encoding.
    std::uint64_t unsupported_format_refusals{0};
    std::string unsupported_format_reason{};
    // Swap chains whose GPU work did not finish within the bound at release: their objects are
    // deliberately leaked rather than destroyed in use.
    std::uint64_t leaked_swapchains{0};
    bool visible{false};
    // The quick settings menu is open. The title's input is withheld through
    // OverlayPresentHookOptions::input_capture while it is, and while a dialog is shown.
    bool menu_open{false};
    // A game UI dialog is shown or waiting; how many dialogs a person answered; how many dialogs the
    // hook refused to take (queue full, malformed).
    bool dialog_open{false};
    std::uint64_t dialogs_answered{0};
    std::uint64_t dialogs_refused{0};
    // Dialogs the hook took and then withdrew because presents could not draw them (kUndrawableDialogPresents
    // presents in a row with a dialog open and nothing drawn): each one's failure callback ran, none was
    // answered, and the input was given back.
    std::uint64_t dialogs_abandoned{0};
};

// A back buffer copied to the CPU (test support), R8G8B8A8 order.
struct OverlayReadback {
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint64_t drawn_frame{0};
    std::vector<std::uint8_t> rgba8{};
};

// Also the host of the console game UI's dialogs (pz/abi/game_ui_host.hpp): a dialog is drawn by the overlay
// on every present, modal, and operated by the keyboard (arrows, Enter, Escape) and a controller (d-pad /
// left stick, A, B). It is answered by a person only; the hook never chooses a button.
class OverlayPresentHook final : public abi::PresentHook, public abi::GameUiHost {
public:
    // How many presents in a row, with a dialog open, may fail to draw before the dialogs are abandoned.
    static constexpr std::uint32_t kUndrawableDialogPresents = 3;

    // Fails with InvalidArgument for a hotkey that is not F1..F12, a refresh rate outside 1..60, an
    // opacity outside 20..100 or a text size outside 50..250.
    [[nodiscard]] static core::Result<std::unique_ptr<OverlayPresentHook>> create(
        const OverlayPresentHookOptions& options) noexcept;

    ~OverlayPresentHook() override;
    OverlayPresentHook(const OverlayPresentHook&) = delete;
    OverlayPresentHook& operator=(const OverlayPresentHook&) = delete;

    void before_present(const abi::PresentHookFrame& frame) noexcept override;
    void on_swapchain_released(std::uint32_t swapchain_id) noexcept override;
    void on_guest_exit() noexcept override;

    // abi::GameUiHost. The dialog is queued and drawn from the next present on; `chosen` runs on the
    // presenting thread after the hook released its locks. A hook that saw the guest exit takes no dialog.
    [[nodiscard]] bool show_message_dialog(std::uint64_t id, abi::GameUiMessageDialog dialog, Chosen chosen,
                                           Failed failed) noexcept override;
    // Without a failure callback: a dialog the hook cannot draw is dropped silently.
    [[nodiscard]] bool show_message_dialog(std::uint64_t id, abi::GameUiMessageDialog dialog, Chosen chosen) noexcept {
        return show_message_dialog(id, std::move(dialog), std::move(chosen), nullptr);
    }
    void withdraw_dialog(std::uint64_t id) noexcept override;

    [[nodiscard]] OverlayPresentHookCounters counters() const;
    // Number of swap chains the hook currently holds GPU objects for.
    [[nodiscard]] std::size_t live_swapchains() const;
    // The quick settings menu as the user currently sees it (a copy), and the selected row.
    [[nodiscard]] std::vector<QuickSettingEntry> quick_settings_entries() const;
    [[nodiscard]] std::size_t quick_settings_selected() const;
    // The back buffer requested by readback_after_drawn_frame, once (empty before / after).
    [[nodiscard]] std::optional<OverlayReadback> take_readback();

private:
    struct SwapState;
    explicit OverlayPresentHook(const OverlayPresentHookOptions& options, std::uint32_t hotkey_vk);

    void present_locked(const abi::PresentHookFrame& frame);
    void poll_input(const abi::PresentHookFrame& frame) noexcept;
    void handle_input(const std::function<bool(std::uint32_t)>& down, bool allow_pad) noexcept;
    // Tells options_.input_capture when "the menu is open or a dialog is shown" changed.
    void refresh_capture() noexcept;
    [[nodiscard]] bool wants_draw() const noexcept {
        return visible_ || (menu_ != nullptr && menu_->open()) || dialog_count_.load() != 0u;
    }
    void skip_locked(const char* reason) noexcept;
    // Withdraws every dialog, shown or waiting, and queues their failure callbacks (deferred_). Caller holds mu_.
    void abandon_dialogs_locked() noexcept;
    void destroy_state_locked(SwapState& st) noexcept;

    OverlayPresentHookOptions options_;
    std::uint32_t hotkey_vk_{0};

    mutable std::mutex mu_;
    bool closed_{false};
    bool visible_{false};
    bool key_was_down_{false};
    // Current appearance (the options' values until the menu changes them); applied to every
    // overlay at each present.
    OverlayMode mode_{OverlayMode::Minimal};
    OverlayPosition position_{OverlayPosition::TopLeft};
    std::uint32_t opacity_percent_{100};
    std::uint32_t text_size_percent_{100};
    std::unique_ptr<QuickSettingsMenu> menu_{};
    std::array<bool, 6> nav_was_down_{};
    std::array<PadNavigator, abi::kConsoleGamepadSlots> pad_nav_{};
    bool was_navigating_{false};
    std::atomic<bool> menu_open_mirror_{false};
    // Dialogs: guest threads push, the presenting thread reads and answers. Leaf lock: nothing else is
    // taken or called while it is held.
    mutable std::mutex dialog_mu_;
    DialogQueue dialogs_{};
    std::unordered_map<std::uint64_t, Chosen> dialog_callbacks_{};
    std::atomic<std::uint32_t> dialog_count_{0};
    std::atomic<bool> closed_flag_{false};  // closed_, readable without mu_
    std::atomic<std::uint64_t> dialogs_answered_{0};
    std::atomic<std::uint64_t> dialogs_refused_{0};
    std::atomic<std::uint64_t> dialogs_abandoned_{0};
    std::unordered_map<std::uint64_t, Failed> dialog_failed_{};
    // Presents in a row (with a dialog open) that could not draw; at kUndrawableDialogPresents the dialogs go.
    std::uint32_t undrawable_presents_{0};
    std::vector<std::function<void()>> deferred_{};  // answers to deliver once mu_ is released
    std::mutex capture_mu_;
    bool captured_{false};
    OverlayPresentHookCounters counters_{};
    std::unordered_map<std::uint32_t, std::unique_ptr<SwapState>> states_{};
    std::optional<OverlayReadback> readback_{};
};

}  // namespace pz::overlay
