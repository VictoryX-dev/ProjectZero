// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// In-game quick settings menu: the model (plain C++, no Dear ImGui, no D3D12). An ordered list of
// settings, a selection, and the rule that a value is only ever shown after it was applied.
//
// Only settings with a genuine runtime control are changeable. The settings the owner asked for
// that this runtime cannot apply (frame generation, FSR quality, render scale, sharpening, audio
// volume, input sensitivity) are present, carry no value and can never change. VSync and FPS limit
// are supported only when the embedder supplies a control and the current value; the overlay's own
// settings are supported when the overlay supplies its setters (Overlay::overlay_controls()).

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "pz/overlay/overlay_types.hpp"

namespace pz::overlay {

inline constexpr std::string_view kQuickSettingsUnsupportedReason = "not supported by this runtime";

enum class QuickSettingKind : std::uint8_t { Toggle, Choice, Range };

enum class QuickSettingId : std::uint8_t {
    FpsLimit,
    Vsync,
    FrameGeneration,
    UpscalingQuality,
    RenderScale,
    Sharpness,
    AudioVolume,
    InputSensitivity,
    Vibration,
    OverlayEnabled,
    OverlayMode,
    OverlayPosition,
    OverlayOpacity,
    OverlayTextSize,
};

enum class QuickSettingsKey : std::uint8_t { Up, Down, Left, Right, Enter, Escape };

enum class QuickSettingsAction : std::uint8_t {
    None,         // nothing happened (menu closed, selection or value at its limit)
    Moved,        // the selection moved
    Changed,      // the value changed and was applied
    Rejected,     // the control refused the change: the old value stays, the entry is marked failed
    Unsupported,  // the entry cannot change; nothing was applied
    Closed,       // the menu was closed
};

// What the embedder controls on the presenter. A setting is supported only when both its setter and
// its current value are supplied. A setter returns false when the presenter could not apply the
// value. Setters run on the presenting thread, inside the hook; they must not call back into it.
struct QuickSettingsPresenterControls {
    std::function<bool(bool)> set_vsync{};
    std::function<bool(std::uint32_t)> set_fps_limit{};  // 0: no limit
    std::optional<bool> vsync{};
    std::optional<std::uint32_t> fps_limit{};
};

// What the embedder controls on the controllers: the vibration strength (input.vibrationStrength, percent of
// the title's rumble levels, 0 = off). Supported only when both the setter and the current value are supplied.
struct QuickSettingsInputControls {
    std::function<bool(std::uint32_t)> set_vibration_percent{};
    std::optional<std::uint32_t> vibration_percent{};
};

// The overlay's own settings. A setting is supported when its setter is supplied.
struct QuickSettingsOverlayControls {
    std::function<bool(bool)> set_enabled{};
    std::function<bool(OverlayMode)> set_mode{};
    std::function<bool(OverlayPosition)> set_position{};
    std::function<bool(std::uint32_t)> set_opacity_percent{};
    std::function<bool(std::uint32_t)> set_text_size_percent{};
    bool enabled{true};
    OverlayMode mode{OverlayMode::Minimal};
    OverlayPosition position{OverlayPosition::TopLeft};
    std::uint32_t opacity_percent{100};
    std::uint32_t text_size_percent{100};
};

struct QuickSettingEntry {
    QuickSettingId id{QuickSettingId::FpsLimit};
    std::string_view key{};    // the shared schema's key, e.g. "graphics.vsync"
    std::string_view label{};
    QuickSettingKind kind{QuickSettingKind::Toggle};
    bool supported{false};
    bool failed{false};        // the last attempt to change it was refused; value is the old one
    std::string_view note{};   // why it is unsupported, or what failed; empty otherwise
    std::string value{};       // the applied value; empty when unsupported
};

class QuickSettingsMenu {
public:
    QuickSettingsMenu(QuickSettingsPresenterControls presenter, QuickSettingsOverlayControls overlay,
                      QuickSettingsInputControls input = {});

    [[nodiscard]] bool open() const noexcept { return open_; }
    void set_open(bool open) noexcept { open_ = open; }

    [[nodiscard]] std::span<const QuickSettingEntry> entries() const noexcept { return entries_; }
    [[nodiscard]] std::size_t selected() const noexcept { return selected_; }
    [[nodiscard]] const QuickSettingEntry* find(std::string_view key) const noexcept;

    // Handles one key press. Ignored (None) while the menu is closed. Up / Down move the selection
    // and stop at the first / last entry. Left / Right step the value (clamped at the ends of a
    // choice or range; a toggle flips). Enter flips a toggle, advances a choice (wrapping) and
    // steps a range up. Escape closes the menu.
    QuickSettingsAction handle_key(QuickSettingsKey key);

    // The overlay's visibility changed outside the menu (the hotkey): show the real state.
    void sync_overlay_enabled(bool enabled);

private:
    struct Option {
        std::uint32_t value{0};
        std::string label{};
    };
    struct Slot {
        std::vector<Option> options{};
        std::size_t index{0};
    };

    void add_unsupported(QuickSettingId id, std::string_view key, std::string_view label, QuickSettingKind kind,
                         std::string_view reason);
    void add(QuickSettingId id, std::string_view key, std::string_view label, QuickSettingKind kind,
             std::vector<Option> options, std::size_t index);
    QuickSettingsAction step(int direction, bool enter);
    [[nodiscard]] bool apply(QuickSettingId id, std::uint32_t value);

    QuickSettingsPresenterControls presenter_;
    QuickSettingsOverlayControls overlay_;
    QuickSettingsInputControls input_;
    std::vector<QuickSettingEntry> entries_{};
    std::vector<Slot> slots_{};
    std::size_t selected_{0};
    bool open_{false};
};

}  // namespace pz::overlay
