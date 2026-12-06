// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-064: the host side of the console input interface - the XInput source and the mapping of a host
// gamepad state to the console gamepad state. The mapping follows ReVIctory (GPL-3.0-or-later, commit
// 22c60db, crates/victory-hle/src/modules/gameinput.rs, `mod host`: `BUTTONS` and `convert`; raw values,
// no dead zone: titles apply their own). XInput itself is the public Windows API (XInput.h,
// xinput.lib); nothing of it is bundled.

#include "pz/abi/console_input.hpp"

#include <windows.h>

#include <xinput.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <string>
#include <mutex>
#include <optional>
#include <vector>

namespace pz::abi {

ConsoleGamepadState map_host_gamepad(const HostGamepadState& host) noexcept {
    struct Pair {
        std::uint16_t host;
        std::uint32_t console;
    };
    static constexpr Pair kButtons[] = {
        {host_pad_button::kStart, console_pad_button::kMenu},
        {host_pad_button::kBack, console_pad_button::kView},
        {host_pad_button::kA, console_pad_button::kA},
        {host_pad_button::kB, console_pad_button::kB},
        {host_pad_button::kX, console_pad_button::kX},
        {host_pad_button::kY, console_pad_button::kY},
        {host_pad_button::kDpadUp, console_pad_button::kUp},
        {host_pad_button::kDpadDown, console_pad_button::kDown},
        {host_pad_button::kDpadLeft, console_pad_button::kLeft},
        {host_pad_button::kDpadRight, console_pad_button::kRight},
        {host_pad_button::kLeftShoulder, console_pad_button::kLeftShoulder},
        {host_pad_button::kRightShoulder, console_pad_button::kRightShoulder},
        {host_pad_button::kLeftThumb, console_pad_button::kLeftStick},
        {host_pad_button::kRightThumb, console_pad_button::kRightStick},
    };
    const auto stick = [](std::int16_t v) noexcept {
        const float f = static_cast<float>(v) / 32767.0f;
        return f < -1.0f ? -1.0f : f;
    };
    ConsoleGamepadState out{};
    for (const Pair& p : kButtons) {
        if ((host.buttons & p.host) != 0u) {
            out.buttons |= p.console;
        }
    }
    out.left_trigger = static_cast<float>(host.left_trigger) / 255.0f;
    out.right_trigger = static_cast<float>(host.right_trigger) / 255.0f;
    out.left_x = stick(host.left_x);
    out.left_y = stick(host.left_y);
    out.right_x = stick(host.right_x);
    out.right_y = stick(host.right_y);
    return out;
}

std::vector<std::uint8_t> collect_held_keys(const std::function<bool(std::uint8_t)>& down) {
    std::vector<std::uint8_t> held;
    for (unsigned vk = 0x08u; vk <= 0xFEu; ++vk) {
        if (vk >= 0x10u && vk <= 0x12u) {
            continue;  // the generic modifiers: the left / right ones are reported instead
        }
        if (down(static_cast<std::uint8_t>(vk))) {
            held.push_back(static_cast<std::uint8_t>(vk));
        }
    }
    return held;
}

bool poll_host_keyboard(std::vector<std::uint8_t>& held) noexcept {
    try {
        held = collect_held_keys(KeyboardMouseInputSource::host_keyboard_probe());
        return true;
    } catch (...) {
        return false;
    }
}

namespace {

static_assert(host_pad_button::kDpadUp == XINPUT_GAMEPAD_DPAD_UP);
static_assert(host_pad_button::kDpadDown == XINPUT_GAMEPAD_DPAD_DOWN);
static_assert(host_pad_button::kDpadLeft == XINPUT_GAMEPAD_DPAD_LEFT);
static_assert(host_pad_button::kDpadRight == XINPUT_GAMEPAD_DPAD_RIGHT);
static_assert(host_pad_button::kStart == XINPUT_GAMEPAD_START);
static_assert(host_pad_button::kBack == XINPUT_GAMEPAD_BACK);
static_assert(host_pad_button::kLeftThumb == XINPUT_GAMEPAD_LEFT_THUMB);
static_assert(host_pad_button::kRightThumb == XINPUT_GAMEPAD_RIGHT_THUMB);
static_assert(host_pad_button::kLeftShoulder == XINPUT_GAMEPAD_LEFT_SHOULDER);
static_assert(host_pad_button::kRightShoulder == XINPUT_GAMEPAD_RIGHT_SHOULDER);
static_assert(host_pad_button::kA == XINPUT_GAMEPAD_A);
static_assert(host_pad_button::kB == XINPUT_GAMEPAD_B);
static_assert(host_pad_button::kX == XINPUT_GAMEPAD_X);
static_assert(host_pad_button::kY == XINPUT_GAMEPAD_Y);

class XInputSource final : public ConsoleInputSource {
public:
    // XInput answers for an empty slot slowly: ask again this often only.
    static constexpr std::chrono::seconds kEmptySlotRecheck{1};

    bool poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept override {
        if (index >= kConsoleGamepadSlots) {
            return false;
        }
        std::lock_guard lk{mu_};  // a title's threads and the overlay's presenting thread both poll
        const auto now = std::chrono::steady_clock::now();
        if (empty_until_[index].has_value() && now < *empty_until_[index]) {
            return false;
        }
        XINPUT_STATE state{};
        if (XInputGetState(index, &state) != ERROR_SUCCESS) {
            empty_until_[index] = now + kEmptySlotRecheck;
            return false;
        }
        empty_until_[index].reset();
        const XINPUT_GAMEPAD& g = state.Gamepad;
        out.buttons = g.wButtons;
        out.left_trigger = g.bLeftTrigger;
        out.right_trigger = g.bRightTrigger;
        out.left_x = g.sThumbLX;
        out.left_y = g.sThumbLY;
        out.right_x = g.sThumbRX;
        out.right_y = g.sThumbRY;
        return true;
    }

    bool poll_keyboard(std::vector<std::uint8_t>& held) noexcept override {
        return poll_host_keyboard(held);
    }

    void set_rumble(std::uint32_t index, std::uint16_t low, std::uint16_t high) noexcept override {
        if (index >= kConsoleGamepadSlots) {
            return;
        }
        std::lock_guard lk{mu_};
        if (empty_until_[index].has_value() && std::chrono::steady_clock::now() < *empty_until_[index]) {
            return;  // known to be empty: nothing to vibrate (or to stop)
        }
        XINPUT_VIBRATION v{};
        v.wLeftMotorSpeed = low;
        v.wRightMotorSpeed = high;
        (void)XInputSetState(index, &v);  // an empty slot just fails
    }

private:
    std::mutex mu_;
    std::array<std::optional<std::chrono::steady_clock::time_point>, kConsoleGamepadSlots> empty_until_{};
};

}  // namespace

std::unique_ptr<ConsoleInputSource> ConsoleInputSource::create_host_default() {
    return std::make_unique<XInputSource>();
}

std::int16_t sdl_axis_to_host_stick(std::int16_t sdl_value, bool invert) noexcept {
    if (!invert) {
        return sdl_value;
    }
    return sdl_value == -32768 ? static_cast<std::int16_t>(32767) : static_cast<std::int16_t>(-sdl_value);
}

std::uint8_t sdl_trigger_to_host(std::int16_t sdl_value) noexcept {
    if (sdl_value <= 0) {
        return 0u;
    }
    return static_cast<std::uint8_t>((static_cast<int>(sdl_value) * 255 + 16383) / 32767);
}

bool ConsoleInputSource::sdl_available() noexcept {
#ifdef PZ_HAS_SDL3
    return true;
#else
    return false;
#endif
}

#ifndef PZ_HAS_SDL3
std::unique_ptr<ConsoleInputSource> ConsoleInputSource::create_sdl(std::string* why) {
    if (why != nullptr) {
        *why = "this build has no SDL3 (configured with PZ_ENABLE_SDL3_INPUT=OFF)";
    }
    return nullptr;
}
#endif

// ---- input isolation -------------------------------------------------------------------------------------

namespace {

// What is held in a reading: buttons, and the axes and triggers past the latch thresholds.
struct Latch {
    std::uint16_t buttons{0};
    bool left_trigger{false};
    bool right_trigger{false};
    bool left_x{false};
    bool left_y{false};
    bool right_x{false};
    bool right_y{false};
};

bool deflected(std::int16_t v) noexcept {
    return std::abs(static_cast<int>(v)) > GatedConsoleInputSource::kStickLatchThreshold;
}
bool pulled(std::uint8_t v) noexcept {
    return v > GatedConsoleInputSource::kTriggerLatchThreshold;
}

}  // namespace

struct GatedConsoleInputSource::Impl {
    ConsoleInputSource* inner{nullptr};
    std::atomic<bool> blocked{false};
    std::mutex mu;
    // Counts releases. A slot that has not seen the latest one takes what is held right now as its latch.
    std::uint64_t release_epoch{0};
    std::array<std::uint64_t, kConsoleGamepadSlots> seen_epoch{};
    std::array<Latch, kConsoleGamepadSlots> latch{};
    // Keys: the same rule. `key_latch` is what was held at the last release and still is.
    std::uint64_t key_seen_epoch{0};
    std::vector<std::uint8_t> key_latch;
    // The title's latest rumble request per controller (what runs, or would run when the input is given back).
    struct Rumble {
        std::uint16_t low{0};
        std::uint16_t high{0};
    };
    std::array<Rumble, kConsoleGamepadSlots> rumble{};
};

GatedConsoleInputSource::GatedConsoleInputSource(ConsoleInputSource* inner) : impl_{std::make_unique<Impl>()} {
    impl_->inner = inner;
}

GatedConsoleInputSource::~GatedConsoleInputSource() = default;

void GatedConsoleInputSource::set_title_input_blocked(bool blocked) noexcept {
    std::lock_guard lk{impl_->mu};
    const bool was = impl_->blocked.exchange(blocked);
    if (was == blocked) {
        return;
    }
    if (!blocked) {
        ++impl_->release_epoch;
    }
    if (impl_->inner == nullptr) {
        return;
    }
    for (std::uint32_t i = 0; i < kConsoleGamepadSlots; ++i) {
        const Impl::Rumble& r = impl_->rumble[i];
        if (r.low != 0u || r.high != 0u) {
            // Blocked: what runs stops. Released: the title's latest request runs again.
            impl_->inner->set_rumble(i, blocked ? std::uint16_t{0} : r.low, blocked ? std::uint16_t{0} : r.high);
        }
    }
}

bool GatedConsoleInputSource::poll_keyboard(std::vector<std::uint8_t>& held) noexcept {
    if (impl_->inner == nullptr) {
        return false;
    }
    std::vector<std::uint8_t> raw;
    try {
        if (!impl_->inner->poll_keyboard(raw)) {
            std::lock_guard lk{impl_->mu};
            impl_->key_latch.clear();
            impl_->key_seen_epoch = impl_->release_epoch;
            return false;
        }
        std::lock_guard lk{impl_->mu};
        if (impl_->blocked.load()) {
            held.clear();
            return true;
        }
        if (impl_->key_seen_epoch != impl_->release_epoch) {
            impl_->key_seen_epoch = impl_->release_epoch;
            impl_->key_latch = raw;
        }
        std::erase_if(impl_->key_latch, [&](std::uint8_t k) { return std::find(raw.begin(), raw.end(), k) == raw.end(); });
        std::erase_if(raw, [&](std::uint8_t k) {
            return std::find(impl_->key_latch.begin(), impl_->key_latch.end(), k) != impl_->key_latch.end();
        });
        held = std::move(raw);
        return true;
    } catch (...) {
        return false;
    }
}

void GatedConsoleInputSource::set_rumble(std::uint32_t index, std::uint16_t low, std::uint16_t high) noexcept {
    if (impl_->inner == nullptr || index >= kConsoleGamepadSlots) {
        return;
    }
    std::lock_guard lk{impl_->mu};
    impl_->rumble[index] = Impl::Rumble{low, high};
    if (impl_->blocked.load()) {
        return;  // kept, not passed on: the overlay holds the controller
    }
    impl_->inner->set_rumble(index, low, high);
}

bool GatedConsoleInputSource::title_input_blocked() const noexcept {
    return impl_->blocked.load();
}

bool GatedConsoleInputSource::poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept {
    if (impl_->inner == nullptr || index >= kConsoleGamepadSlots) {
        return false;
    }
    HostGamepadState raw{};
    if (!impl_->inner->poll_gamepad(index, raw)) {
        std::lock_guard lk{impl_->mu};
        impl_->latch[index] = Latch{};  // nothing is held on a pad that is gone
        impl_->seen_epoch[index] = impl_->release_epoch;
        return false;
    }
    std::lock_guard lk{impl_->mu};
    if (impl_->blocked.load()) {
        out = HostGamepadState{};
        return true;
    }
    Latch& l = impl_->latch[index];
    if (impl_->seen_epoch[index] != impl_->release_epoch) {
        impl_->seen_epoch[index] = impl_->release_epoch;
        l.buttons = raw.buttons;
        l.left_trigger = pulled(raw.left_trigger);
        l.right_trigger = pulled(raw.right_trigger);
        l.left_x = deflected(raw.left_x);
        l.left_y = deflected(raw.left_y);
        l.right_x = deflected(raw.right_x);
        l.right_y = deflected(raw.right_y);
    }
    // Whatever was let go leaves the latch; whatever is still held stays neutral.
    l.buttons = static_cast<std::uint16_t>(l.buttons & raw.buttons);
    l.left_trigger = l.left_trigger && pulled(raw.left_trigger);
    l.right_trigger = l.right_trigger && pulled(raw.right_trigger);
    l.left_x = l.left_x && deflected(raw.left_x);
    l.left_y = l.left_y && deflected(raw.left_y);
    l.right_x = l.right_x && deflected(raw.right_x);
    l.right_y = l.right_y && deflected(raw.right_y);
    out = raw;
    out.buttons = static_cast<std::uint16_t>(raw.buttons & ~l.buttons);
    if (l.left_trigger) out.left_trigger = 0;
    if (l.right_trigger) out.right_trigger = 0;
    if (l.left_x) out.left_x = 0;
    if (l.left_y) out.left_y = 0;
    if (l.right_x) out.right_x = 0;
    if (l.right_y) out.right_y = 0;
    return true;
}

// ---- keyboard and mouse as a controller -----------------------------------------------------------------

namespace {

constexpr std::int16_t kFull = 32767;
constexpr std::int16_t kDiagonal = 23170;  // 32767 / sqrt(2)

}  // namespace

KeyboardMouseMapping KeyboardMouseMapping::defaults() {
    KeyboardMouseMapping m;
    const auto k = [](int v) { return static_cast<std::uint8_t>(v); };
    m.bindings_ = {
        {k(VK_ESCAPE), PadControl::Menu},   {k(VK_TAB), PadControl::View},
        {k(VK_RETURN), PadControl::A},      {k(VK_BACK), PadControl::B},
        {k('X'), PadControl::X},            {k('Y'), PadControl::Y},
        {k(VK_UP), PadControl::Up},         {k(VK_DOWN), PadControl::Down},
        {k(VK_LEFT), PadControl::Left},     {k(VK_RIGHT), PadControl::Right},
        {k('Q'), PadControl::LeftShoulder}, {k('E'), PadControl::RightShoulder},
        {k('F'), PadControl::LeftStick},    {k('H'), PadControl::RightStick},
        {k('Z'), PadControl::LeftTrigger},  {k('C'), PadControl::RightTrigger},
        {k('W'), PadControl::LeftStickUp},  {k('S'), PadControl::LeftStickDown},
        {k('A'), PadControl::LeftStickLeft}, {k('D'), PadControl::LeftStickRight},
        {k('I'), PadControl::RightStickUp}, {k('K'), PadControl::RightStickDown},
        {k('J'), PadControl::RightStickLeft}, {k('L'), PadControl::RightStickRight},
    };
    return m;
}

void KeyboardMouseMapping::rebind(PadControl control, std::optional<std::uint8_t> key) {
    std::erase_if(bindings_, [&](const auto& b) { return b.second == control || (key && b.first == *key); });
    if (key) {
        bindings_.emplace_back(*key, control);
    }
}

KeyboardMouseMapping KeyboardMouseMapping::from_bindings(
    const std::vector<std::pair<std::string, std::string>>& bindings, std::vector<std::string>* problems) {
    KeyboardMouseMapping m = defaults();
    const auto note = [&](std::string text) {
        if (problems != nullptr) {
            problems->push_back(std::move(text));
        }
    };
    for (const auto& [action, key_name] : bindings) {
        const std::optional<PadControl> control = pad_control_from_name(action);
        if (!control) {
            note("unknown input action \"" + action + "\"");
            continue;
        }
        if (key_name.empty()) {
            m.rebind(*control, std::nullopt);
            continue;
        }
        const std::optional<std::uint8_t> key = virtual_key_from_name(key_name);
        if (!key) {
            note("unknown key \"" + key_name + "\" for the action \"" + action + "\"");
            continue;
        }
        m.rebind(*control, key);
    }
    return m;
}

std::optional<std::uint8_t> KeyboardMouseMapping::key_for(PadControl control) const noexcept {
    for (const auto& b : bindings_) {
        if (b.second == control) {
            return b.first;
        }
    }
    return std::nullopt;
}

HostGamepadState KeyboardMouseMapping::evaluate(const std::function<bool(std::uint8_t)>& down) const {
    struct ButtonBit {
        PadControl control;
        std::uint16_t bit;
    };
    static constexpr ButtonBit kButtons[] = {
        {PadControl::Menu, host_pad_button::kStart},
        {PadControl::View, host_pad_button::kBack},
        {PadControl::A, host_pad_button::kA},
        {PadControl::B, host_pad_button::kB},
        {PadControl::X, host_pad_button::kX},
        {PadControl::Y, host_pad_button::kY},
        {PadControl::Up, host_pad_button::kDpadUp},
        {PadControl::Down, host_pad_button::kDpadDown},
        {PadControl::Left, host_pad_button::kDpadLeft},
        {PadControl::Right, host_pad_button::kDpadRight},
        {PadControl::LeftShoulder, host_pad_button::kLeftShoulder},
        {PadControl::RightShoulder, host_pad_button::kRightShoulder},
        {PadControl::LeftStick, host_pad_button::kLeftThumb},
        {PadControl::RightStick, host_pad_button::kRightThumb},
    };
    std::array<bool, static_cast<std::size_t>(PadControl::kCount)> held{};
    for (const auto& [key, control] : bindings_) {
        if (down(key)) {
            held[static_cast<std::size_t>(control)] = true;
        }
    }
    const auto on = [&](PadControl c) { return held[static_cast<std::size_t>(c)]; };
    HostGamepadState st{};
    for (const ButtonBit& b : kButtons) {
        if (on(b.control)) {
            st.buttons = static_cast<std::uint16_t>(st.buttons | b.bit);
        }
    }
    st.left_trigger = on(PadControl::LeftTrigger) ? 255u : 0u;
    st.right_trigger = on(PadControl::RightTrigger) ? 255u : 0u;
    const auto axis = [](bool positive, bool negative) { return static_cast<int>(positive) - static_cast<int>(negative); };
    const auto stick = [](int x, int y, std::int16_t& out_x, std::int16_t& out_y) {
        const std::int16_t m = (x != 0 && y != 0) ? kDiagonal : kFull;
        out_x = static_cast<std::int16_t>(x * m);
        out_y = static_cast<std::int16_t>(y * m);
    };
    stick(axis(on(PadControl::LeftStickRight), on(PadControl::LeftStickLeft)),
          axis(on(PadControl::LeftStickUp), on(PadControl::LeftStickDown)), st.left_x, st.left_y);
    stick(axis(on(PadControl::RightStickRight), on(PadControl::RightStickLeft)),
          axis(on(PadControl::RightStickUp), on(PadControl::RightStickDown)), st.right_x, st.right_y);
    return st;
}

HostGamepadState merge_host_gamepads(const HostGamepadState& a, const HostGamepadState& b) noexcept {
    const auto further = [](std::int16_t x, std::int16_t y) {
        return std::abs(static_cast<int>(y)) > std::abs(static_cast<int>(x)) ? y : x;
    };
    HostGamepadState out{};
    out.buttons = static_cast<std::uint16_t>(a.buttons | b.buttons);
    out.left_trigger = std::max(a.left_trigger, b.left_trigger);
    out.right_trigger = std::max(a.right_trigger, b.right_trigger);
    out.left_x = further(a.left_x, b.left_x);
    out.left_y = further(a.left_y, b.left_y);
    out.right_x = further(a.right_x, b.right_x);
    out.right_y = further(a.right_y, b.right_y);
    return out;
}

KeyboardMouseInputSource::KeyboardMouseInputSource(ConsoleInputSource* physical, KeyboardMouseMapping mapping,
                                                   KeyProbe probe)
    : physical_{physical}, mapping_{std::move(mapping)}, probe_{std::move(probe)} {}

KeyboardMouseInputSource::KeyProbe KeyboardMouseInputSource::host_keyboard_probe() {
    return [](std::uint8_t vk) noexcept {
        const HWND fg = GetForegroundWindow();
        if (fg == nullptr) {
            return false;
        }
        DWORD pid = 0;
        (void)GetWindowThreadProcessId(fg, &pid);
        return pid == GetCurrentProcessId() && (GetAsyncKeyState(vk) & 0x8000) != 0;
    };
}

bool KeyboardMouseInputSource::poll_keyboard(std::vector<std::uint8_t>& held) noexcept {
    try {
        held = collect_held_keys(probe_);
        return true;
    } catch (...) {
        return false;
    }
}

void KeyboardMouseInputSource::set_rumble(std::uint32_t index, std::uint16_t low, std::uint16_t high) noexcept {
    if (physical_ != nullptr) {
        physical_->set_rumble(index, low, high);
    }
}

bool KeyboardMouseInputSource::poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept {
    if (index != 0u) {
        return physical_ != nullptr && physical_->poll_gamepad(index, out);
    }
    HostGamepadState keys{};
    try {
        keys = mapping_.evaluate(probe_);
    } catch (...) {
        keys = HostGamepadState{};
    }
    HostGamepadState pad{};
    if (physical_ != nullptr && physical_->poll_gamepad(0u, pad)) {
        out = merge_host_gamepads(pad, keys);
    } else {
        out = keys;
    }
    return true;
}

// ---- user settings of the mapping ---------------------------------------------------------------------------

struct TunedConsoleInputSource::Impl {
    ConsoleInputSource* inner{nullptr};
    std::atomic<std::uint32_t> vibration{100};
    std::uint32_t left_dz{0};
    std::uint32_t right_dz{0};
    std::uint32_t left_tz{0};
    std::uint32_t right_tz{0};
    std::mutex mu;
    struct Slot {
        std::uint16_t want_low{0};  // the title's latest request
        std::uint16_t want_high{0};
        std::uint16_t sent_low{0};  // what the controller was last given
        std::uint16_t sent_high{0};
    };
    std::array<Slot, kConsoleGamepadSlots> slots{};
    std::uint64_t sent{0};
    std::uint64_t withheld{0};

    // mu held.
    void apply(std::uint32_t index) noexcept {
        Slot& s = slots[index];
        const std::uint32_t pct = vibration.load();
        const auto scale = [&](std::uint16_t v) {
            return static_cast<std::uint16_t>((static_cast<std::uint32_t>(v) * pct + 50u) / 100u);
        };
        const std::uint16_t lo = scale(s.want_low);
        const std::uint16_t hi = scale(s.want_high);
        if (pct == 0u) {
            if (s.sent_low != 0u || s.sent_high != 0u) {
                inner->set_rumble(index, 0u, 0u);  // what ran before the setting was turned off
                s.sent_low = 0;
                s.sent_high = 0;
            } else if (s.want_low != 0u || s.want_high != 0u) {
                ++withheld;
            }
            return;
        }
        inner->set_rumble(index, lo, hi);
        s.sent_low = lo;
        s.sent_high = hi;
        ++sent;
    }
};

TunedConsoleInputSource::TunedConsoleInputSource(ConsoleInputSource* inner, ConsoleInputTuning tuning)
    : impl_{std::make_unique<Impl>()} {
    impl_->inner = inner;
    impl_->vibration = (std::min)(tuning.vibration_percent, 100u);
    impl_->left_dz = tuning.left_stick_deadzone_percent;
    impl_->right_dz = tuning.right_stick_deadzone_percent;
    impl_->left_tz = tuning.left_trigger_deadzone_percent;
    impl_->right_tz = tuning.right_trigger_deadzone_percent;
}

TunedConsoleInputSource::~TunedConsoleInputSource() = default;

void TunedConsoleInputSource::set_vibration_percent(std::uint32_t percent) noexcept {
    std::lock_guard lk{impl_->mu};
    const std::uint32_t p = (std::min)(percent, 100u);
    if (impl_->vibration.exchange(p) == p || impl_->inner == nullptr) {
        return;
    }
    for (std::uint32_t i = 0; i < kConsoleGamepadSlots; ++i) {
        const Impl::Slot& s = impl_->slots[i];
        if (s.want_low != 0u || s.want_high != 0u || s.sent_low != 0u || s.sent_high != 0u) {
            impl_->apply(i);
        }
    }
}

std::uint32_t TunedConsoleInputSource::vibration_percent() const noexcept {
    return impl_->vibration.load();
}

std::uint64_t TunedConsoleInputSource::rumble_sent() const noexcept {
    std::lock_guard lk{impl_->mu};
    return impl_->sent;
}

std::uint64_t TunedConsoleInputSource::rumble_withheld() const noexcept {
    std::lock_guard lk{impl_->mu};
    return impl_->withheld;
}

bool TunedConsoleInputSource::poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept {
    if (impl_->inner == nullptr || !impl_->inner->poll_gamepad(index, out)) {
        return false;
    }
    apply_stick_deadzone(out.left_x, out.left_y, impl_->left_dz);
    apply_stick_deadzone(out.right_x, out.right_y, impl_->right_dz);
    apply_trigger_deadzone(out.left_trigger, impl_->left_tz);
    apply_trigger_deadzone(out.right_trigger, impl_->right_tz);
    return true;
}

bool TunedConsoleInputSource::poll_keyboard(std::vector<std::uint8_t>& held) noexcept {
    return impl_->inner != nullptr && impl_->inner->poll_keyboard(held);
}

void TunedConsoleInputSource::set_rumble(std::uint32_t index, std::uint16_t low, std::uint16_t high) noexcept {
    if (impl_->inner == nullptr || index >= kConsoleGamepadSlots) {
        return;
    }
    std::lock_guard lk{impl_->mu};
    impl_->slots[index].want_low = low;
    impl_->slots[index].want_high = high;
    impl_->apply(index);
}

RemappedConsoleInputSource::RemappedConsoleInputSource(ConsoleInputSource* inner, ControllerButtonMapping mapping)
    : inner_{inner}, mapping_{mapping} {}

bool RemappedConsoleInputSource::poll_gamepad(std::uint32_t index, HostGamepadState& out) noexcept {
    if (inner_ == nullptr || !inner_->poll_gamepad(index, out)) {
        return false;
    }
    out.buttons = mapping_.apply(out.buttons);
    return true;
}

bool RemappedConsoleInputSource::poll_keyboard(std::vector<std::uint8_t>& held) noexcept {
    return inner_ != nullptr && inner_->poll_keyboard(held);
}

void RemappedConsoleInputSource::set_rumble(std::uint32_t index, std::uint16_t low, std::uint16_t high) noexcept {
    if (inner_ != nullptr) {
        inner_->set_rumble(index, low, high);
    }
}

}  // namespace pz::abi
