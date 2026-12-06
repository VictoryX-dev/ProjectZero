// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/overlay/quick_settings.hpp"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace pz::overlay {

namespace {

constexpr std::string_view kNoPresenterControl = "no control is available here";
constexpr std::string_view kRejectedNote = "the change was not applied";

std::string number_label(std::uint32_t v, const char* fmt) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), fmt, v);
    return buf;
}

// The steps of a range, always containing the current value (an embedder may start at a value that
// is not on the step grid; it is shown as it is).
std::vector<std::uint32_t> steps_with(std::vector<std::uint32_t> steps, std::uint32_t current) {
    if (std::find(steps.begin(), steps.end(), current) == steps.end()) {
        steps.push_back(current);
        std::sort(steps.begin(), steps.end());
    }
    return steps;
}

}  // namespace

QuickSettingsMenu::QuickSettingsMenu(QuickSettingsPresenterControls presenter, QuickSettingsOverlayControls overlay,
                                     QuickSettingsInputControls input)
    : presenter_(std::move(presenter)), overlay_(std::move(overlay)), input_(std::move(input)) {
    using K = QuickSettingKind;
    using Id = QuickSettingId;

    const auto toggle_options = [] { return std::vector<Option>{{0, "off"}, {1, "on"}}; };
    const auto range_options = [](std::vector<std::uint32_t> steps, std::uint32_t current, const char* fmt,
                                  std::size_t& index) {
        steps = steps_with(std::move(steps), current);
        std::vector<Option> out;
        out.reserve(steps.size());
        for (std::size_t i = 0; i < steps.size(); ++i) {
            out.push_back({steps[i], number_label(steps[i], fmt)});
            if (steps[i] == current) index = i;
        }
        return out;
    };

    // graphics.fpsLimit
    if (presenter_.set_fps_limit && presenter_.fps_limit.has_value()) {
        std::size_t index = 0;
        auto options = range_options({0, 30, 60, 90, 120, 144, 165, 240}, *presenter_.fps_limit, "%u FPS", index);
        for (Option& o : options) {
            if (o.value == 0) o.label = "unlimited";
        }
        add(Id::FpsLimit, "graphics.fpsLimit", "FPS limit", K::Range, std::move(options), index);
    } else {
        add_unsupported(Id::FpsLimit, "graphics.fpsLimit", "FPS limit", K::Range, kNoPresenterControl);
    }
    // graphics.vsync
    if (presenter_.set_vsync && presenter_.vsync.has_value()) {
        add(Id::Vsync, "graphics.vsync", "VSync", K::Toggle, toggle_options(), *presenter_.vsync ? 1 : 0);
    } else {
        add_unsupported(Id::Vsync, "graphics.vsync", "VSync", K::Toggle, kNoPresenterControl);
    }

    // The settings this runtime has no control for. They carry no value: nothing is shown that was
    // not applied.
    add_unsupported(Id::FrameGeneration, "graphics.frameGeneration", "Frame generation", K::Toggle,
                    kQuickSettingsUnsupportedReason);
    add_unsupported(Id::UpscalingQuality, "graphics.upscalingQuality", "FSR quality", K::Choice,
                    kQuickSettingsUnsupportedReason);
    add_unsupported(Id::RenderScale, "graphics.renderScale", "Render scale", K::Range,
                    kQuickSettingsUnsupportedReason);
    add_unsupported(Id::Sharpness, "graphics.sharpness", "Sharpening", K::Range, kQuickSettingsUnsupportedReason);
    add_unsupported(Id::AudioVolume, "audio.masterVolume", "Audio volume", K::Range,
                    kQuickSettingsUnsupportedReason);
    add_unsupported(Id::InputSensitivity, "input.mouseSensitivity", "Input sensitivity", K::Range,
                    kQuickSettingsUnsupportedReason);

    // input.vibrationStrength: only with a control and the current value.
    if (input_.set_vibration_percent && input_.vibration_percent.has_value()) {
        std::vector<std::uint32_t> steps;
        for (std::uint32_t v = 0; v <= 100; v += 10) steps.push_back(v);
        std::size_t index = 0;
        auto options = range_options(std::move(steps), *input_.vibration_percent, "%u%%", index);
        for (Option& o : options) {
            if (o.value == 0) o.label = "off";
        }
        add(Id::Vibration, "input.vibrationStrength", "Vibration", K::Range, std::move(options), index);
    } else {
        add_unsupported(Id::Vibration, "input.vibrationStrength", "Vibration", K::Range, kNoPresenterControl);
    }

    // The overlay's own settings.
    if (overlay_.set_enabled) {
        add(Id::OverlayEnabled, "overlay.enabled", "Overlay visibility", K::Toggle, toggle_options(),
            overlay_.enabled ? 1 : 0);
    } else {
        add_unsupported(Id::OverlayEnabled, "overlay.enabled", "Overlay visibility", K::Toggle, kNoPresenterControl);
    }
    if (overlay_.set_mode) {
        add(Id::OverlayMode, "overlay.mode", "Overlay mode", K::Choice,
            {{0, "minimal"}, {1, "detailed"}, {2, "developer"}}, static_cast<std::size_t>(overlay_.mode));
    } else {
        add_unsupported(Id::OverlayMode, "overlay.mode", "Overlay mode", K::Choice, kNoPresenterControl);
    }
    if (overlay_.set_position) {
        add(Id::OverlayPosition, "overlay.position", "Overlay position", K::Choice,
            {{0, "top-left"}, {1, "top-right"}, {2, "bottom-left"}, {3, "bottom-right"}},
            static_cast<std::size_t>(overlay_.position));
    } else {
        add_unsupported(Id::OverlayPosition, "overlay.position", "Overlay position", K::Choice, kNoPresenterControl);
    }
    if (overlay_.set_opacity_percent) {
        std::vector<std::uint32_t> steps;
        for (std::uint32_t v = kOverlayMinOpacityPercent; v <= kOverlayMaxOpacityPercent; v += 5) steps.push_back(v);
        std::size_t index = 0;
        auto options = range_options(std::move(steps), overlay_.opacity_percent, "%u%%", index);
        add(Id::OverlayOpacity, "overlay.opacity", "Overlay opacity", K::Range, std::move(options), index);
    } else {
        add_unsupported(Id::OverlayOpacity, "overlay.opacity", "Overlay opacity", K::Range, kNoPresenterControl);
    }
    if (overlay_.set_text_size_percent) {
        std::vector<std::uint32_t> steps;
        for (std::uint32_t v = kOverlayMinTextSizePercent; v <= kOverlayMaxTextSizePercent; v += 10) {
            steps.push_back(v);
        }
        std::size_t index = 0;
        auto options = range_options(std::move(steps), overlay_.text_size_percent, "%u%%", index);
        add(Id::OverlayTextSize, "overlay.textSize", "Overlay text size", K::Range, std::move(options), index);
    } else {
        add_unsupported(Id::OverlayTextSize, "overlay.textSize", "Overlay text size", K::Range, kNoPresenterControl);
    }
}

void QuickSettingsMenu::add_unsupported(QuickSettingId id, std::string_view key, std::string_view label,
                                        QuickSettingKind kind, std::string_view reason) {
    QuickSettingEntry e;
    e.id = id;
    e.key = key;
    e.label = label;
    e.kind = kind;
    e.supported = false;
    e.note = reason;
    entries_.push_back(std::move(e));
    slots_.emplace_back();
}

void QuickSettingsMenu::add(QuickSettingId id, std::string_view key, std::string_view label, QuickSettingKind kind,
                            std::vector<Option> options, std::size_t index) {
    QuickSettingEntry e;
    e.id = id;
    e.key = key;
    e.label = label;
    e.kind = kind;
    e.supported = true;
    index = std::min(index, options.size() - 1);
    e.value = options[index].label;
    entries_.push_back(std::move(e));
    Slot s;
    s.options = std::move(options);
    s.index = index;
    slots_.push_back(std::move(s));
}

const QuickSettingEntry* QuickSettingsMenu::find(std::string_view key) const noexcept {
    for (const QuickSettingEntry& e : entries_) {
        if (e.key == key) return &e;
    }
    return nullptr;
}

bool QuickSettingsMenu::apply(QuickSettingId id, std::uint32_t value) {
    switch (id) {
        case QuickSettingId::FpsLimit:
            return presenter_.set_fps_limit && presenter_.set_fps_limit(value);
        case QuickSettingId::Vsync:
            return presenter_.set_vsync && presenter_.set_vsync(value != 0);
        case QuickSettingId::Vibration:
            return input_.set_vibration_percent && input_.set_vibration_percent(value);
        case QuickSettingId::OverlayEnabled:
            return overlay_.set_enabled && overlay_.set_enabled(value != 0);
        case QuickSettingId::OverlayMode:
            return overlay_.set_mode && overlay_.set_mode(static_cast<OverlayMode>(value));
        case QuickSettingId::OverlayPosition:
            return overlay_.set_position && overlay_.set_position(static_cast<OverlayPosition>(value));
        case QuickSettingId::OverlayOpacity:
            return overlay_.set_opacity_percent && overlay_.set_opacity_percent(value);
        case QuickSettingId::OverlayTextSize:
            return overlay_.set_text_size_percent && overlay_.set_text_size_percent(value);
        default:
            return false;  // frame generation, FSR quality, render scale, sharpening, audio, input
    }
}

QuickSettingsAction QuickSettingsMenu::step(int direction, bool enter) {
    QuickSettingEntry& e = entries_[selected_];
    Slot& s = slots_[selected_];
    if (!e.supported || s.options.empty()) {
        return QuickSettingsAction::Unsupported;
    }
    const std::size_t n = s.options.size();
    std::size_t target = s.index;
    if (e.kind == QuickSettingKind::Toggle) {
        target = (s.index + 1) % n;
    } else if (enter && e.kind == QuickSettingKind::Choice) {
        target = (s.index + 1) % n;
    } else if (direction > 0) {
        target = std::min(s.index + 1, n - 1);
    } else if (s.index > 0) {
        target = s.index - 1;
    }
    if (target == s.index) {
        return QuickSettingsAction::None;
    }
    if (!apply(e.id, s.options[target].value)) {
        e.failed = true;
        e.note = kRejectedNote;
        return QuickSettingsAction::Rejected;  // the old value stays
    }
    s.index = target;
    e.value = s.options[target].label;
    e.failed = false;
    e.note = {};
    return QuickSettingsAction::Changed;
}

QuickSettingsAction QuickSettingsMenu::handle_key(QuickSettingsKey key) {
    if (!open_) {
        return QuickSettingsAction::None;
    }
    switch (key) {
        case QuickSettingsKey::Escape:
            open_ = false;
            return QuickSettingsAction::Closed;
        case QuickSettingsKey::Up:
            if (selected_ == 0) return QuickSettingsAction::None;
            --selected_;
            return QuickSettingsAction::Moved;
        case QuickSettingsKey::Down:
            if (selected_ + 1 >= entries_.size()) return QuickSettingsAction::None;
            ++selected_;
            return QuickSettingsAction::Moved;
        case QuickSettingsKey::Left:
            return step(-1, false);
        case QuickSettingsKey::Right:
            return step(+1, false);
        case QuickSettingsKey::Enter:
            return step(+1, true);
    }
    return QuickSettingsAction::None;
}

void QuickSettingsMenu::sync_overlay_enabled(bool enabled) {
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].id == QuickSettingId::OverlayEnabled && entries_[i].supported) {
            slots_[i].index = enabled ? 1 : 0;
            entries_[i].value = slots_[i].options[slots_[i].index].label;
            entries_[i].failed = false;
            entries_[i].note = {};
        }
    }
}

}  // namespace pz::overlay
