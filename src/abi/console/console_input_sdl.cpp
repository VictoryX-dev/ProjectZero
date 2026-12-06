// SPDX-License-Identifier: GPL-3.0-or-later
// The SDL3 controller source of the console input area (include/pz/abi/console_input.hpp). SDL3
// (https://github.com/libsdl-org/SDL, zlib license) is the public gamepad API; its HID drivers make a DualSense
// or DualShock 4 look like any other pad. Nothing of it is copied; see cmake/sdl3.cmake for how it is built.
//
// Same contract as the XInput source: the units of XINPUT_GAMEPAD, raw values, no dead zone, slots 0..3. SDL
// names buttons by position (SOUTH is A on an Xbox pad and Cross on a PlayStation pad), which is the layout a
// console title expects, so the face buttons map by position. Rumble is
// forwarded (set_rumble: SDL_RumbleGamepad, the two motors; trigger motors are not driven).

#include "pz/abi/console_input.hpp"

#ifdef PZ_HAS_SDL3

#include <SDL3/SDL.h>

#include <array>
#include <chrono>
#include <mutex>
#include <vector>

namespace pz::abi {
namespace {

class SdlSource final : public ConsoleInputSource {
public:
    // Events are drained at most this often; a title polls once per frame, the overlay once per present.
    static constexpr std::chrono::milliseconds kRefresh{1};

    ~SdlSource() override {
        for (Slot& s : slots_) {
            close(s);
        }
        SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    }

    bool start(std::string* why) {
        // A process with no SDL window must still see its pads, and SDL's own HID drivers (PlayStation pads) are
        // wanted; both are the library's documented hints and must be set before SDL_Init.
        SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "1");
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
            if (why != nullptr) {
                *why = std::string{"SDL could not start the gamepad subsystem: "} + SDL_GetError();
            }
            return false;
        }
        std::lock_guard lk{mu_};
        int count = 0;
        SDL_JoystickID* ids = SDL_GetGamepads(&count);
        if (ids != nullptr) {
            for (int i = 0; i < count; ++i) {
                add(ids[i]);
            }
            SDL_free(ids);
        }
        return true;
    }

    bool poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept override {
        if (index >= kConsoleGamepadSlots) {
            return false;
        }
        std::lock_guard lk{mu_};
        refresh();
        const Slot& s = slots_[index];
        if (s.pad == nullptr) {
            return false;
        }
        const auto button = [&](SDL_GamepadButton b) { return SDL_GetGamepadButton(s.pad, b); };
        const auto axis = [&](SDL_GamepadAxis a) { return SDL_GetGamepadAxis(s.pad, a); };
        struct Pair {
            SDL_GamepadButton sdl;
            std::uint16_t host;
        };
        static constexpr Pair kButtons[] = {
            {SDL_GAMEPAD_BUTTON_SOUTH, host_pad_button::kA},
            {SDL_GAMEPAD_BUTTON_EAST, host_pad_button::kB},
            {SDL_GAMEPAD_BUTTON_WEST, host_pad_button::kX},
            {SDL_GAMEPAD_BUTTON_NORTH, host_pad_button::kY},
            {SDL_GAMEPAD_BUTTON_BACK, host_pad_button::kBack},
            {SDL_GAMEPAD_BUTTON_START, host_pad_button::kStart},
            {SDL_GAMEPAD_BUTTON_LEFT_STICK, host_pad_button::kLeftThumb},
            {SDL_GAMEPAD_BUTTON_RIGHT_STICK, host_pad_button::kRightThumb},
            {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, host_pad_button::kLeftShoulder},
            {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, host_pad_button::kRightShoulder},
            {SDL_GAMEPAD_BUTTON_DPAD_UP, host_pad_button::kDpadUp},
            {SDL_GAMEPAD_BUTTON_DPAD_DOWN, host_pad_button::kDpadDown},
            {SDL_GAMEPAD_BUTTON_DPAD_LEFT, host_pad_button::kDpadLeft},
            {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, host_pad_button::kDpadRight},
        };
        HostGamepadState st{};
        for (const Pair& p : kButtons) {
            if (button(p.sdl)) {
                st.buttons = static_cast<std::uint16_t>(st.buttons | p.host);
            }
        }
        st.left_trigger = sdl_trigger_to_host(axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
        st.right_trigger = sdl_trigger_to_host(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
        st.left_x = sdl_axis_to_host_stick(axis(SDL_GAMEPAD_AXIS_LEFTX), false);
        st.left_y = sdl_axis_to_host_stick(axis(SDL_GAMEPAD_AXIS_LEFTY), true);
        st.right_x = sdl_axis_to_host_stick(axis(SDL_GAMEPAD_AXIS_RIGHTX), false);
        st.right_y = sdl_axis_to_host_stick(axis(SDL_GAMEPAD_AXIS_RIGHTY), true);
        out = st;
        return true;
    }

    // The keyboard is the host's, as for the XInput source (SDL has no window here to take keys from).
    bool poll_keyboard(std::vector<std::uint8_t>& held) noexcept override {
        return poll_host_keyboard(held);
    }

    // SDL_RumbleGamepad (SDL 3.2.0): low and high frequency motor, 0..0xFFFF, for a duration in milliseconds;
    // each call replaces the previous effect and 0, 0 stops it. SDL has no "until replaced", so the effect is
    // issued for kRumbleMs and issued again (refresh) while it is still wanted.
    void set_rumble(std::uint32_t index, std::uint16_t low, std::uint16_t high) noexcept override {
        if (index >= kConsoleGamepadSlots) {
            return;
        }
        std::lock_guard lk{mu_};
        Slot& s = slots_[index];
        s.rumble_low = low;
        s.rumble_high = high;
        issue_rumble(s);
    }

private:
    // One effect is issued for this long; while the title still wants it, refresh() issues it again.
    static constexpr std::chrono::milliseconds kRumbleMs{30000};

    struct Slot {
        SDL_JoystickID id{0};
        SDL_Gamepad* pad{nullptr};
        std::uint16_t rumble_low{0};
        std::uint16_t rumble_high{0};
        std::chrono::steady_clock::time_point rumble_issued{};
    };

    static void issue_rumble(Slot& s) noexcept {
        if (s.pad == nullptr) {
            return;
        }
        (void)SDL_RumbleGamepad(s.pad, s.rumble_low, s.rumble_high,
                                static_cast<Uint32>(kRumbleMs.count()));  // false: this pad cannot vibrate
        s.rumble_issued = std::chrono::steady_clock::now();
    }

    static void close(Slot& s) noexcept {
        if (s.pad != nullptr) {
            SDL_CloseGamepad(s.pad);
        }
        s = Slot{};
    }

    // First free slot; a pad that is already open keeps its slot, one beyond the fourth is left alone.
    void add(SDL_JoystickID id) {
        for (const Slot& s : slots_) {
            if (s.pad != nullptr && s.id == id) {
                return;
            }
        }
        for (Slot& s : slots_) {
            if (s.pad == nullptr) {
                SDL_Gamepad* pad = SDL_OpenGamepad(id);
                if (pad != nullptr) {
                    s.id = id;
                    s.pad = pad;
                }
                return;
            }
        }
    }

    void remove(SDL_JoystickID id) {
        for (Slot& s : slots_) {
            if (s.pad != nullptr && s.id == id) {
                close(s);
            }
        }
    }

    void refresh() {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_refresh_ < kRefresh) {
            return;
        }
        last_refresh_ = now;
        for (Slot& s : slots_) {
            if (s.pad != nullptr && (s.rumble_low != 0u || s.rumble_high != 0u) && now - s.rumble_issued > kRumbleMs / 2) {
                issue_rumble(s);
            }
        }
        SDL_PumpEvents();
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_EVENT_GAMEPAD_ADDED) {
                add(ev.gdevice.which);
            } else if (ev.type == SDL_EVENT_GAMEPAD_REMOVED) {
                remove(ev.gdevice.which);
            }
        }
    }

    std::mutex mu_;
    std::array<Slot, kConsoleGamepadSlots> slots_{};
    std::chrono::steady_clock::time_point last_refresh_{};
};

}  // namespace

std::unique_ptr<ConsoleInputSource> ConsoleInputSource::create_sdl(std::string* why) {
    auto source = std::make_unique<SdlSource>();
    if (!source->start(why)) {
        return nullptr;
    }
    return source;
}

}  // namespace pz::abi

#endif  // PZ_HAS_SDL3
