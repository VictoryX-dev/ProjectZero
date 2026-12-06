// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// ADR-064: controller input of the console runtime provider - the host side of gameinput.dll.
//
// A console title asks gameinput.dll (import by ordinal 1, GameInputCreate) for the input interface
// and polls readings from it. The provider answers with objects of its own (the interface, devices,
// readings; src/abi/console/console_input.cpp) and gets the state of the controllers of the Windows
// host from a ConsoleInputSource. The default source reads XInput (user indices 0..3); a test, or a
// later input layer, supplies its own through ConsoleRuntimeConfig::input_source.
//
// Provenance: the console gamepad state, its button bits and the mapping from the host pad follow the
// gameinput module of ReVIctory (https://github.com/ReTerryDavis/ReVIctory, GPL-3.0-or-later, commit
// 22c60db, crates/victory-hle/src/modules/gameinput.rs), adapted to C++ for this runtime. No file of
// that project is copied. The host button values are those of the public XInput header. Reuse policy:
// ADR-064 (docs/architecture/decisions.md).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pz::abi {

// Host controller slots: XInput user indices 0..3.
inline constexpr std::uint32_t kConsoleGamepadSlots = 4u;

// Values of XINPUT_GAMEPAD::wButtons (public, XInput.h).
namespace host_pad_button {
inline constexpr std::uint16_t kDpadUp = 0x0001u;
inline constexpr std::uint16_t kDpadDown = 0x0002u;
inline constexpr std::uint16_t kDpadLeft = 0x0004u;
inline constexpr std::uint16_t kDpadRight = 0x0008u;
inline constexpr std::uint16_t kStart = 0x0010u;
inline constexpr std::uint16_t kBack = 0x0020u;
inline constexpr std::uint16_t kLeftThumb = 0x0040u;
inline constexpr std::uint16_t kRightThumb = 0x0080u;
inline constexpr std::uint16_t kLeftShoulder = 0x0100u;
inline constexpr std::uint16_t kRightShoulder = 0x0200u;
inline constexpr std::uint16_t kA = 0x1000u;
inline constexpr std::uint16_t kB = 0x2000u;
inline constexpr std::uint16_t kX = 0x4000u;
inline constexpr std::uint16_t kY = 0x8000u;
}  // namespace host_pad_button

// One reading of a host controller in the units of XINPUT_GAMEPAD: triggers 0..255, sticks
// -32768..32767 (up and right positive), no dead zone applied.
struct HostGamepadState {
    std::uint16_t buttons{0};
    std::uint8_t left_trigger{0};
    std::uint8_t right_trigger{0};
    std::int16_t left_x{0};
    std::int16_t left_y{0};
    std::int16_t right_x{0};
    std::int16_t right_y{0};
    [[nodiscard]] bool operator==(const HostGamepadState&) const noexcept = default;
};

// Where the provider gets the state of the host's controllers.
class ConsoleInputSource {
public:
    virtual ~ConsoleInputSource() = default;

    // Reads controller `index` (0..kConsoleGamepadSlots-1). True with `out` set when a controller is
    // connected there; false (and `out` untouched) when not. Called from guest threads and from the
    // in-game overlay's presenting thread, so an implementation serialises its own state; may be called
    // often (a title polls once per frame).
    [[nodiscard]] virtual bool poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept = 0;

    // The keys held on the host keyboard, as Windows virtual-key codes (no mouse buttons, no generic
    // Shift / Ctrl / Alt: the left / right ones), ascending, each once. True with `held` set (empty when
    // none is held, or when no window of this process is in front: typing in another program is never
    // read) when the source has a keyboard; false (and `held` untouched) when it has none, which is what
    // the default says: the title then has no keyboard device. Same threading contract as poll_gamepad.
    [[nodiscard]] virtual bool poll_keyboard(std::vector<std::uint8_t>& held) noexcept {
        (void)held;
        return false;
    }

    // Sets the vibration of controller `index`: motor speeds 0..65535 (low = the heavy left motor, high =
    // the light right one), as XINPUT_VIBRATION; 0, 0 stops it. The effect lasts until it is replaced. The
    // default does nothing (a source that cannot vibrate).
    virtual void set_rumble(std::uint32_t index, std::uint16_t low, std::uint16_t high) noexcept {
        (void)index;
        (void)low;
        (void)high;
    }

    // The default source: XInput (xinput.lib, a system library; nothing is bundled). A slot with no
    // controller is asked again at most once a second, because XInput answers for an empty slot slowly.
    [[nodiscard]] static std::unique_ptr<ConsoleInputSource> create_host_default();

    // The SDL3 source: SDL's gamepad API (DualSense, DualShock 4, Switch and Xbox pads, through SDL's own HID
    // drivers). Gamepads are assigned to slots 0..3 in the order they appear. Null when SDL3 is not part of
    // this build or SDL cannot start (a reason is then stored in `*why` when `why` is given); the caller keeps
    // the XInput source in that case. Values are those of XInput, raw, no dead zone (see
    // sdl_axis_to_host_stick / sdl_trigger_to_host).
    [[nodiscard]] static std::unique_ptr<ConsoleInputSource> create_sdl(std::string* why = nullptr);
    // Whether this build has SDL3 at all (create_sdl may still fail to start it).
    [[nodiscard]] static bool sdl_available() noexcept;
};

// The held keys of a keyboard whose state `down` reports per virtual-key code: every code of 0x08..0xFE except
// the generic Shift / Ctrl / Alt (0x10..0x12), ascending. The host sources use it with the host probe.
[[nodiscard]] std::vector<std::uint8_t> collect_held_keys(const std::function<bool(std::uint8_t)>& down);

// The keys held on the host keyboard right now (collect_held_keys over the host probe, see
// KeyboardMouseInputSource::host_keyboard_probe: only while a window of this process is in front). What the
// XInput and SDL3 sources answer poll_keyboard with. False only on an allocation failure.
[[nodiscard]] bool poll_host_keyboard(std::vector<std::uint8_t>& held) noexcept;

// SDL3 gamepad axis units -> the XInput units of HostGamepadState. SDL reports a stick as -32768..32767 with
// up and down opposite to XInput (up is negative), a trigger as 0..32767. The stick is negated (-32768 clamps
// to 32767 and 32767 becomes -32767, so a full deflection stays full) and the trigger is scaled to 0..255 with
// rounding; neither gets a dead zone.
[[nodiscard]] std::int16_t sdl_axis_to_host_stick(std::int16_t sdl_value, bool invert) noexcept;
[[nodiscard]] std::uint8_t sdl_trigger_to_host(std::int16_t sdl_value) noexcept;

// Input isolation: the source a console title reads while the in-game overlay (quick settings menu, a
// dialog) takes the controller. It wraps the real source (not owned; must outlive this object) and, while
// title input is blocked, answers every connected controller with a neutral state - connected, nothing
// pressed, sticks and triggers at rest - so the title neither sees the overlay's presses nor believes the
// pad was unplugged. When it is released again the title keeps seeing a neutral pad until what was held
// at that moment is let go: every button held, and every stick or trigger deflected past
// kLatchThreshold, stays neutral until it returns to rest; nothing else is withheld. A controller that
// disconnects is simply not connected, as in the wrapped source.
class GatedConsoleInputSource final : public ConsoleInputSource {
public:
    // A stick deflected beyond a quarter of its range, or a trigger pressed beyond an eighth, counts
    // as held for the release rule above.
    static constexpr std::int16_t kStickLatchThreshold = 8192;
    static constexpr std::uint8_t kTriggerLatchThreshold = 32;

    explicit GatedConsoleInputSource(ConsoleInputSource* inner);
    ~GatedConsoleInputSource() override;
    GatedConsoleInputSource(const GatedConsoleInputSource&) = delete;
    GatedConsoleInputSource& operator=(const GatedConsoleInputSource&) = delete;

    // Any thread. Blocking and releasing are idempotent.
    void set_title_input_blocked(bool blocked) noexcept;
    [[nodiscard]] bool title_input_blocked() const noexcept;

    [[nodiscard]] bool poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept override;
    // Keys: while blocked the keyboard is connected and nothing is held; after the release the keys held at
    // that moment stay unheld until let go (as buttons do).
    [[nodiscard]] bool poll_keyboard(std::vector<std::uint8_t>& held) noexcept override;
    // Rumble: while blocked the title's requests are not passed on and what was running stops; when the
    // input is given back the latest request of the title that is not "stop" is applied again.
    void set_rumble(std::uint32_t index, std::uint16_t low, std::uint16_t high) noexcept override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- user settings of the host-to-console mapping ----------------------------------------------------------

// Stick dead zone (input.leftStickDeadzone / input.rightStickDeadzone, percent of the stick's range) as a
// radial rescale: a deflection of at most `percent` reads as rest; beyond it the magnitude runs from 0 at the
// edge of the zone to full at full deflection, direction unchanged. 0 leaves the values raw (the default: a
// title applies its own dead zone). `percent` above 95 is taken as 95.
//
// Both are defined here, in the header, so that the overlay (and its tests), which does not link the console
// runtime, can use the same functions.
inline void apply_stick_deadzone(std::int16_t& x, std::int16_t& y, std::uint32_t percent) noexcept {
    if (percent == 0u) {
        return;  // raw
    }
    const double dz = static_cast<double>((std::min)(percent, 95u)) / 100.0;
    const double fx = (std::max)(-1.0, static_cast<double>(x) / 32767.0);
    const double fy = (std::max)(-1.0, static_cast<double>(y) / 32767.0);
    const double mag = std::sqrt(fx * fx + fy * fy);
    if (mag <= dz) {
        x = 0;
        y = 0;
        return;
    }
    const double clamped = (std::min)(mag, 1.0);
    const double scale = ((clamped - dz) / (1.0 - dz)) / mag;  // new magnitude / old magnitude
    const auto out = [&](double f) {
        const double v = std::round(f * scale * 32767.0);
        return static_cast<std::int16_t>((std::max)(-32767.0, (std::min)(32767.0, v)));
    };
    x = out(fx);
    y = out(fy);
}

// Trigger dead zone (input.leftTriggerDeadzone / input.rightTriggerDeadzone, percent of the trigger's travel):
// a pull of at most `percent` reads as released; beyond it the value runs from 0 at the edge of the zone to
// 255 at a full pull (so a full pull still reaches full value). 0 leaves the value raw (the default). `percent`
// above 95 is taken as 95.
inline void apply_trigger_deadzone(std::uint8_t& value, std::uint32_t percent) noexcept {
    if (percent == 0u) {
        return;  // raw
    }
    const double dz = static_cast<double>((std::min)(percent, 95u)) / 100.0;
    const double f = static_cast<double>(value) / 255.0;
    if (f <= dz) {
        value = 0;
        return;
    }
    const double v = std::round(((f - dz) / (1.0 - dz)) * 255.0);
    value = static_cast<std::uint8_t>((std::max)(0.0, (std::min)(255.0, v)));
}

// What the user chose for the controllers of a console title. The defaults change nothing.
struct ConsoleInputTuning {
    std::uint32_t vibration_percent{100};  // input.vibrationStrength; 0 = vibration off
    std::uint32_t left_stick_deadzone_percent{0};
    std::uint32_t right_stick_deadzone_percent{0};
    std::uint32_t left_trigger_deadzone_percent{0};  // input.leftTriggerDeadzone / input.rightTriggerDeadzone
    std::uint32_t right_trigger_deadzone_percent{0};
};

// Wraps a source and applies ConsoleInputTuning: the dead zones to the sticks and triggers of every reading, and the
// vibration strength to the title's rumble requests (levels scaled by percent / 100; at 0 the request is
// accepted - the title sees no failure - but nothing is sent to the controller, and what was running
// stops). The strength can change while the title runs: the latest request is then applied again.
// `inner` is not owned and must outlive this object.
class TunedConsoleInputSource final : public ConsoleInputSource {
public:
    TunedConsoleInputSource(ConsoleInputSource* inner, ConsoleInputTuning tuning);
    ~TunedConsoleInputSource() override;
    TunedConsoleInputSource(const TunedConsoleInputSource&) = delete;
    TunedConsoleInputSource& operator=(const TunedConsoleInputSource&) = delete;

    // Any thread. Values above 100 are taken as 100.
    void set_vibration_percent(std::uint32_t percent) noexcept;
    [[nodiscard]] std::uint32_t vibration_percent() const noexcept;
    // Rumble requests that reached the controller / were withheld because vibration is off (counters).
    [[nodiscard]] std::uint64_t rumble_sent() const noexcept;
    [[nodiscard]] std::uint64_t rumble_withheld() const noexcept;

    [[nodiscard]] bool poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept override;
    [[nodiscard]] bool poll_keyboard(std::vector<std::uint8_t>& held) noexcept override;
    void set_rumble(std::uint32_t index, std::uint16_t low, std::uint16_t high) noexcept override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---- keyboard and mouse as a controller ---------------------------------------------------------------

// The controls of a console gamepad a key or a mouse button can stand for. Names (pad_control_name) are the
// "actions" of the shared configuration's input.keyboardBindings.
enum class PadControl : std::uint8_t {
    Menu, View, A, B, X, Y, Up, Down, Left, Right, LeftShoulder, RightShoulder, LeftStick, RightStick,
    LeftTrigger, RightTrigger,
    LeftStickUp, LeftStickDown, LeftStickLeft, LeftStickRight,
    RightStickUp, RightStickDown, RightStickLeft, RightStickRight,
    kCount
};
// "menu", "view", "a", ... "leftStickUp", ... "rightStickRight".
[[nodiscard]] std::string_view pad_control_name(PadControl control) noexcept;
[[nodiscard]] std::optional<PadControl> pad_control_from_name(std::string_view name) noexcept;  // ignores case

// Windows virtual-key code of a key name: "A".."Z", "0".."9", "F1".."F24", "Numpad0".."Numpad9", "Enter",
// "Escape", "Tab", "Backspace", "Space", "Up", "Down", "Left", "Right", "Insert", "Delete", "Home", "End",
// "PageUp", "PageDown", "CapsLock", "Shift", "LeftShift", "RightShift", "Ctrl", "LeftCtrl", "RightCtrl", "Alt",
// "LeftAlt", "RightAlt", and the mouse buttons "Mouse1" (left), "Mouse2" (right), "Mouse3" (middle), "Mouse4",
// "Mouse5". Ignores case.
[[nodiscard]] std::optional<std::uint8_t> virtual_key_from_name(std::string_view name) noexcept;

// Which keys drive which controls. The default layout is a keyboard stand-in pad: Esc Menu, Tab View, Enter A,
// Backspace B, X, Y, the arrows the d-pad, Q / E the shoulders, F / H the stick clicks, Z / C the triggers,
// W A S D the left stick, I J K L the right stick.
class KeyboardMouseMapping {
public:
    [[nodiscard]] static KeyboardMouseMapping defaults();

    // Replaces every key bound to `control` by `key`; no key leaves the control unbound. A key that drives
    // another control is taken from it (a key stands for one control).
    void rebind(PadControl control, std::optional<std::uint8_t> key);

    // Applies {action, key} pairs of the configuration ("a": "Space"; an empty key unbinds the action). An
    // unknown action or key name is reported in `*problems` (when given) and skipped.
    static KeyboardMouseMapping from_bindings(const std::vector<std::pair<std::string, std::string>>& bindings,
                                              std::vector<std::string>* problems);

    [[nodiscard]] const std::vector<std::pair<std::uint8_t, PadControl>>& bindings() const noexcept {
        return bindings_;
    }
    // The first key bound to `control`.
    [[nodiscard]] std::optional<std::uint8_t> key_for(PadControl control) const noexcept;

    // The pad state of the keys `down` reports held. Opposite stick keys cancel; two stick axes at once are
    // scaled to the unit circle, as a real stick's travel is. Triggers are 0 or 255.
    [[nodiscard]] HostGamepadState evaluate(const std::function<bool(std::uint8_t)>& down) const;

private:
    std::vector<std::pair<std::uint8_t, PadControl>> bindings_;
};

// Two controllers as one: the buttons of both; of each axis the one deflected further; of each trigger the
// one pulled further.
[[nodiscard]] HostGamepadState merge_host_gamepads(const HostGamepadState& a, const HostGamepadState& b) noexcept;

// Controller slot 0 driven by the host's keyboard and mouse buttons, merged with the physical controller in
// slot 0 when there is one. While enabled slot 0 is always connected (a title that polls one pad keeps one
// pad whether or not a physical one is plugged in); other slots pass through. `physical` is not owned and may
// be null.
class KeyboardMouseInputSource final : public ConsoleInputSource {
public:
    // True while the key (a virtual-key code) is held.
    using KeyProbe = std::function<bool(std::uint8_t)>;

    KeyboardMouseInputSource(ConsoleInputSource* physical, KeyboardMouseMapping mapping, KeyProbe probe);

    // The keys of the host keyboard, only while a window of this process is the foreground window: typing in
    // another program is never read. Mouse movement is not used; the buttons are keys ("Mouse1" ...).
    [[nodiscard]] static KeyProbe host_keyboard_probe();

    [[nodiscard]] bool poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept override;
    // The keyboard is the probe's: every key it reports held (the host probe: only while a window of this
    // process is in front). Rumble goes to the physical controllers.
    [[nodiscard]] bool poll_keyboard(std::vector<std::uint8_t>& held) noexcept override;
    void set_rumble(std::uint32_t index, std::uint16_t low, std::uint16_t high) noexcept override;

private:
    ConsoleInputSource* physical_;
    KeyboardMouseMapping mapping_;
    KeyProbe probe_;
};

// ---- remapping of the physical controller's buttons ---------------------------------------------------------

// input.controllerBindings: which physical button of the host controller drives each button the title sees.
// Entries are {title button, physical button}, both named as PadControl names but only the 14 buttons (menu,
// view, a, b, x, y, up, down, left, right, leftShoulder, rightShoulder, leftStick, rightStick; sticks and
// triggers are axes and cannot be named): "a": "b" makes the title's A button read the controller's B button.
//  - A button not listed reads its own physical button, unless that physical button was named by an entry: a
//    button stands for the controls it was bound to, so {"a": "b"} alone leaves the title's B unpressed (list
//    "b": "a" as well to swap). An empty value unbinds the title's button (it never reads pressed).
//  - One physical button may be named by several entries: it then presses each of those title buttons.
//  - The same title button named twice (also with different capitalisation) is an error.
class ControllerButtonMapping {
public:
    // The identity: every button reads itself.
    [[nodiscard]] static ControllerButtonMapping identity() noexcept;

    // Unknown names, trigger / stick names and a title button given twice are reported in `*problems` (when
    // given) and skipped; the entries that are fine apply.
    [[nodiscard]] static ControllerButtonMapping from_bindings(
        const std::vector<std::pair<std::string, std::string>>& bindings, std::vector<std::string>* problems);

    // The host button bits (host_pad_button) as the title's buttons see them.
    [[nodiscard]] std::uint16_t apply(std::uint16_t host_buttons) const noexcept;
    [[nodiscard]] bool is_identity() const noexcept;
    // The physical host button bit that drives the title's button `control` (0 = unbound; control must be one
    // of the 14 buttons).
    [[nodiscard]] std::uint16_t source_of(PadControl control) const noexcept;

private:
    std::array<std::uint16_t, 14> source_{};  // per title button (PadControl 0..13): the host bit that drives it
};

// Wraps the physical controllers' source and remaps their buttons (ControllerButtonMapping); everything else
// passes through. It sits below the keyboard stand-in pad, so the keyboard layout (its own bindings) is not
// remapped, and above nothing the overlay reads (the overlay keeps the physical buttons). `inner` is not owned.
class RemappedConsoleInputSource final : public ConsoleInputSource {
public:
    RemappedConsoleInputSource(ConsoleInputSource* inner, ControllerButtonMapping mapping);

    [[nodiscard]] bool poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept override;
    [[nodiscard]] bool poll_keyboard(std::vector<std::uint8_t>& held) noexcept override;
    void set_rumble(std::uint32_t index, std::uint16_t low, std::uint16_t high) noexcept override;
    [[nodiscard]] const ControllerButtonMapping& mapping() const noexcept { return mapping_; }

private:
    ConsoleInputSource* inner_;
    ControllerButtonMapping mapping_;
};

// Bits of the console gamepad state's `buttons` (the title maps each bit to one of its buttons).
namespace console_pad_button {
inline constexpr std::uint32_t kMenu = 0x1u;
inline constexpr std::uint32_t kView = 0x2u;
inline constexpr std::uint32_t kA = 0x4u;
inline constexpr std::uint32_t kB = 0x8u;
inline constexpr std::uint32_t kX = 0x10u;
inline constexpr std::uint32_t kY = 0x20u;
inline constexpr std::uint32_t kUp = 0x40u;
inline constexpr std::uint32_t kDown = 0x80u;
inline constexpr std::uint32_t kLeft = 0x100u;
inline constexpr std::uint32_t kRight = 0x200u;
inline constexpr std::uint32_t kLeftShoulder = 0x400u;
inline constexpr std::uint32_t kRightShoulder = 0x800u;
inline constexpr std::uint32_t kLeftStick = 0x1000u;
inline constexpr std::uint32_t kRightStick = 0x2000u;
}  // namespace console_pad_button

// The gamepad state a title reads from a reading: triggers 0..1, sticks -1..1 (up and right
// positive). Layout is the title's (28 bytes, in this order).
struct ConsoleGamepadState {
    std::uint32_t buttons{0};
    float left_trigger{0.0f};
    float right_trigger{0.0f};
    float left_x{0.0f};
    float left_y{0.0f};
    float right_x{0.0f};
    float right_y{0.0f};
};
static_assert(sizeof(ConsoleGamepadState) == 28u);

// Host state -> console state. Raw values, no dead zone (a title applies its own): trigger / 255,
// stick / 32767 floored at -1 (so -32768 reads -1), no change of the Y sign, Start -> Menu, Back ->
// View, the face, direction, shoulder and stick-click buttons to their console bits.
[[nodiscard]] ConsoleGamepadState map_host_gamepad(const HostGamepadState& host) noexcept;

}  // namespace pz::abi
