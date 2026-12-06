// SPDX-License-Identifier: GPL-3.0-or-later
// Names of the console gamepad controls and of host keys, for the keyboard / mouse mapping and for the
// validation of the shared configuration (input.keyboardBindings): no state, no dependency besides the
// Windows virtual-key constants, so the configuration reader can use it without the console runtime.

#include "pz/abi/console_input.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace pz::abi {

namespace {

constexpr std::array<std::string_view, static_cast<std::size_t>(PadControl::kCount)> kControlNames = {
    "menu", "view", "a", "b", "x", "y", "up", "down", "left", "right", "leftShoulder", "rightShoulder",
    "leftStick", "rightStick", "leftTrigger", "rightTrigger",
    "leftStickUp", "leftStickDown", "leftStickLeft", "leftStickRight",
    "rightStickUp", "rightStickDown", "rightStickLeft", "rightStickRight"};

bool equals_ignoring_case(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
}

struct NamedKey {
    std::string_view name;
    std::uint8_t vk;
};
constexpr NamedKey kNamedKeys[] = {
    {"Enter", VK_RETURN},    {"Escape", VK_ESCAPE},   {"Tab", VK_TAB},        {"Backspace", VK_BACK},
    {"Space", VK_SPACE},     {"Up", VK_UP},           {"Down", VK_DOWN},      {"Left", VK_LEFT},
    {"Right", VK_RIGHT},     {"Insert", VK_INSERT},   {"Delete", VK_DELETE},  {"Home", VK_HOME},
    {"End", VK_END},         {"PageUp", VK_PRIOR},    {"PageDown", VK_NEXT},  {"CapsLock", VK_CAPITAL},
    {"Shift", VK_SHIFT},     {"LeftShift", VK_LSHIFT}, {"RightShift", VK_RSHIFT},
    {"Ctrl", VK_CONTROL},    {"LeftCtrl", VK_LCONTROL}, {"RightCtrl", VK_RCONTROL},
    {"Alt", VK_MENU},        {"LeftAlt", VK_LMENU},   {"RightAlt", VK_RMENU},
    {"Mouse1", VK_LBUTTON},  {"Mouse2", VK_RBUTTON},  {"Mouse3", VK_MBUTTON},
    {"Mouse4", VK_XBUTTON1}, {"Mouse5", VK_XBUTTON2},
};

bool all_digits(std::string_view s) noexcept {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

}  // namespace

std::string_view pad_control_name(PadControl control) noexcept {
    const auto i = static_cast<std::size_t>(control);
    return i < kControlNames.size() ? kControlNames[i] : std::string_view{};
}

std::optional<PadControl> pad_control_from_name(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kControlNames.size(); ++i) {
        if (equals_ignoring_case(name, kControlNames[i])) {
            return static_cast<PadControl>(i);
        }
    }
    return std::nullopt;
}

namespace {

// The host button bit of each of the 14 button controls of PadControl (menu .. rightStick).
constexpr std::array<std::uint16_t, 14> kHostBitOf = {
    host_pad_button::kStart,         host_pad_button::kBack,          host_pad_button::kA,
    host_pad_button::kB,             host_pad_button::kX,             host_pad_button::kY,
    host_pad_button::kDpadUp,        host_pad_button::kDpadDown,      host_pad_button::kDpadLeft,
    host_pad_button::kDpadRight,     host_pad_button::kLeftShoulder,  host_pad_button::kRightShoulder,
    host_pad_button::kLeftThumb,     host_pad_button::kRightThumb};

std::optional<std::size_t> button_index(std::string_view name) noexcept {
    const std::optional<PadControl> c = pad_control_from_name(name);
    if (c && static_cast<std::size_t>(*c) < kHostBitOf.size()) {
        return static_cast<std::size_t>(*c);
    }
    return std::nullopt;
}

}  // namespace

ControllerButtonMapping ControllerButtonMapping::identity() noexcept {
    ControllerButtonMapping m;
    m.source_ = kHostBitOf;
    return m;
}

ControllerButtonMapping ControllerButtonMapping::from_bindings(
    const std::vector<std::pair<std::string, std::string>>& bindings, std::vector<std::string>* problems) {
    ControllerButtonMapping m = identity();
    const auto note = [&](std::string text) {
        if (problems != nullptr) {
            problems->push_back(std::move(text));
        }
    };
    std::array<bool, 14> listed{};
    std::array<bool, 14> claimed{};  // physical buttons named by an entry
    std::array<std::uint16_t, 14> chosen{};
    for (const auto& [title_name, physical_name] : bindings) {
        const std::optional<std::size_t> target = button_index(title_name);
        if (!target) {
            note(pad_control_from_name(title_name) ? "\"" + title_name + "\" is not a button (sticks and triggers cannot be remapped)"
                                                    : "unknown controller button \"" + title_name + "\"");
            continue;
        }
        std::uint16_t bit = 0;
        std::optional<std::size_t> physical;
        if (!physical_name.empty()) {
            physical = button_index(physical_name);
            if (!physical) {
                note("unknown physical button \"" + physical_name + "\" for \"" + title_name + "\"");
                continue;
            }
            bit = kHostBitOf[*physical];
        }
        if (listed[*target]) {
            note("controller button \"" + title_name + "\" is bound twice");
            continue;
        }
        listed[*target] = true;
        chosen[*target] = bit;
        if (physical) {
            claimed[*physical] = true;
        }
    }
    for (std::size_t i = 0; i < m.source_.size(); ++i) {
        if (listed[i]) {
            m.source_[i] = chosen[i];
        } else if (claimed[i]) {
            m.source_[i] = 0;  // its physical button was bound to other controls
        }
    }
    return m;
}

std::uint16_t ControllerButtonMapping::apply(std::uint16_t host_buttons) const noexcept {
    std::uint16_t out = 0;
    for (std::size_t i = 0; i < source_.size(); ++i) {
        if (source_[i] != 0u && (host_buttons & source_[i]) != 0u) {
            out = static_cast<std::uint16_t>(out | kHostBitOf[i]);
        }
    }
    // Bits that are not one of the 14 buttons pass through unchanged.
    std::uint16_t known = 0;
    for (const std::uint16_t b : kHostBitOf) {
        known = static_cast<std::uint16_t>(known | b);
    }
    return static_cast<std::uint16_t>(out | (host_buttons & ~known));
}

bool ControllerButtonMapping::is_identity() const noexcept {
    return source_ == kHostBitOf;
}

std::uint16_t ControllerButtonMapping::source_of(PadControl control) const noexcept {
    const auto i = static_cast<std::size_t>(control);
    return i < source_.size() ? source_[i] : std::uint16_t{0};
}

std::optional<std::uint8_t> virtual_key_from_name(std::string_view name) noexcept {
    if (name.size() == 1u) {
        const char c = static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])));
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            return static_cast<std::uint8_t>(c);  // the virtual-key code of a letter or digit is its ASCII code
        }
        return std::nullopt;
    }
    if ((name[0] == 'F' || name[0] == 'f') && all_digits(name.substr(1))) {
        const int n = std::atoi(std::string{name.substr(1)}.c_str());
        if (n >= 1 && n <= 24) {
            return static_cast<std::uint8_t>(VK_F1 + n - 1);
        }
        return std::nullopt;
    }
    constexpr std::string_view kNumpad = "numpad";
    if (name.size() == kNumpad.size() + 1u && equals_ignoring_case(name.substr(0, kNumpad.size()), kNumpad) &&
        all_digits(name.substr(kNumpad.size()))) {
        return static_cast<std::uint8_t>(VK_NUMPAD0 + (name.back() - '0'));
    }
    for (const NamedKey& k : kNamedKeys) {
        if (equals_ignoring_case(name, k.name)) {
            return k.vk;
        }
    }
    return std::nullopt;
}

}  // namespace pz::abi
