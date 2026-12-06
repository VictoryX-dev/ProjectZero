// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/overlay/pad_navigation.hpp"

#include <cstdlib>

namespace pz::overlay {

namespace {

constexpr QuickSettingsKey key_of(int dir) noexcept {
    switch (dir) {
        case 1: return QuickSettingsKey::Up;
        case 2: return QuickSettingsKey::Down;
        case 3: return QuickSettingsKey::Left;
        default: return QuickSettingsKey::Right;
    }
}

}  // namespace

PadNavigator::Dir PadNavigator::direction_of(const abi::HostGamepadState& pad) noexcept {
    namespace b = abi::host_pad_button;
    if ((pad.buttons & b::kDpadUp) != 0u) return Dir::Up;
    if ((pad.buttons & b::kDpadDown) != 0u) return Dir::Down;
    if ((pad.buttons & b::kDpadLeft) != 0u) return Dir::Left;
    if ((pad.buttons & b::kDpadRight) != 0u) return Dir::Right;
    const int x = pad.left_x;
    const int y = pad.left_y;
    if (std::abs(x) <= kStickThreshold && std::abs(y) <= kStickThreshold) return Dir::None;
    if (std::abs(x) > std::abs(y)) return x < 0 ? Dir::Left : Dir::Right;
    return y > 0 ? Dir::Up : Dir::Down;  // the stick's Y is positive up
}

void PadNavigator::reset(const abi::HostGamepadState* pad) noexcept {
    prev_buttons_ = pad != nullptr ? pad->buttons : 0u;
    prev_chord_ = (prev_buttons_ & kOverlayPadChord) == kOverlayPadChord;
    dir_ = pad != nullptr ? direction_of(*pad) : Dir::None;
    direction_latched_ = dir_ != Dir::None;
    next_repeat_ms_ = 0;
}

PadNavigator::Output PadNavigator::update(const abi::HostGamepadState* pad, std::uint64_t now_ms, bool navigate) {
    namespace b = abi::host_pad_button;
    Output out;
    if (pad == nullptr) {
        prev_buttons_ = 0;
        prev_chord_ = false;
        dir_ = Dir::None;
        return out;
    }
    const bool chord = (pad->buttons & kOverlayPadChord) == kOverlayPadChord;
    out.chord = chord && !prev_chord_;
    prev_chord_ = chord;
    const std::uint16_t pressed = static_cast<std::uint16_t>(pad->buttons & ~prev_buttons_);
    prev_buttons_ = pad->buttons;
    if (!navigate || chord) {
        // Closed menu, or the chord is held: the chord's buttons are never menu keys, and a direction
        // held through it is not carried over.
        dir_ = navigate ? direction_of(*pad) : Dir::None;
        direction_latched_ = dir_ != Dir::None;
        return out;
    }
    if ((pressed & b::kA) != 0u) out.keys.push_back(QuickSettingsKey::Enter);
    if ((pressed & b::kB) != 0u) out.keys.push_back(QuickSettingsKey::Escape);
    const Dir now_dir = direction_of(*pad);
    if (now_dir != dir_) {
        dir_ = now_dir;
        direction_latched_ = false;
        if (now_dir != Dir::None) {
            out.keys.push_back(key_of(static_cast<int>(now_dir)));
            next_repeat_ms_ = now_ms + kRepeatDelayMs;
        }
    } else if (now_dir != Dir::None && !direction_latched_ && now_ms >= next_repeat_ms_) {
        out.keys.push_back(key_of(static_cast<int>(now_dir)));
        // One repeat per reading at most: a late reading does not burst.
        next_repeat_ms_ = now_ms + kRepeatIntervalMs;
    }
    return out;
}

}  // namespace pz::overlay
