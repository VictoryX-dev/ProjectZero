// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Controller navigation of the in-game overlay's menus (plain C++, no Dear ImGui, no D3D12): turns the
// readings of one host controller into menu key presses, and recognises the chord that opens and closes
// the quick settings menu.
//
//   chord     Left shoulder + Right shoulder + View + Menu, all four held (both thumbs on the centre
//             buttons, both index fingers on the bumpers). Titles do not ask for all four at once; the
//             menu opens on the moment the fourth button goes down.
//   move      the d-pad or the left stick (past half of its range): Up / Down / Left / Right, once when
//             the direction is taken, then repeating while it is held (after kRepeatDelayMs, every
//             kRepeatIntervalMs). The dominant axis of the stick wins; the d-pad wins over the stick.
//   change    A: Enter (change the value / choose the button)
//   close     B: Escape (close the menu / the dialog's cancel button)
//
// A press is the edge from up to down: what is already held when navigation starts (reset()) is not a
// press. Time is given by the caller (milliseconds, any monotonic origin), so a test scripts it.

#include <cstdint>
#include <vector>

#include "pz/abi/console_input.hpp"
#include "pz/overlay/quick_settings.hpp"

namespace pz::overlay {

inline constexpr std::uint16_t kOverlayPadChord =
    abi::host_pad_button::kLeftShoulder | abi::host_pad_button::kRightShoulder | abi::host_pad_button::kBack |
    abi::host_pad_button::kStart;

class PadNavigator {
public:
    static constexpr std::uint64_t kRepeatDelayMs = 400;
    static constexpr std::uint64_t kRepeatIntervalMs = 100;
    static constexpr std::int16_t kStickThreshold = 16384;

    struct Output {
        bool chord{false};                 // the chord was completed by this reading
        std::vector<QuickSettingsKey> keys;  // presses, in order
    };

    // Takes one reading of the pad (`pad` null: it is not connected) at `now_ms`. With `navigate` false
    // only the chord is looked for (the menu is closed); a held direction is not carried over.
    [[nodiscard]] Output update(const abi::HostGamepadState* pad, std::uint64_t now_ms, bool navigate);

    // What is held right now is not a press: call when navigation starts, with the current reading.
    void reset(const abi::HostGamepadState* pad) noexcept;

private:
    enum class Dir : std::uint8_t { None, Up, Down, Left, Right };
    [[nodiscard]] static Dir direction_of(const abi::HostGamepadState& pad) noexcept;

    std::uint16_t prev_buttons_{0};
    bool prev_chord_{false};
    Dir dir_{Dir::None};
    std::uint64_t next_repeat_ms_{0};
    bool direction_latched_{false};  // held when navigation started: no move until it changes
};

}  // namespace pz::overlay
