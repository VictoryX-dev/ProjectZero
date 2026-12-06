// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/app/runtime_config.hpp"

#include <fstream>
#include <iterator>
#include <limits>

#include <nlohmann/json.hpp>

#include "pz/abi/console_input.hpp"
#include "pz/graphics/console_texture_layout.hpp"  // valid_rb_plus, widest_pipe_bank_xor_mask (header only)

namespace pz::app {
namespace {

using Json = nlohmann::json;

constexpr std::uintmax_t kMaxDocumentBytes = 1u << 20;
constexpr std::uint64_t kSupportedSchemaVersion = 1;

[[nodiscard]] std::unexpected<std::string> refuse(std::string message) {
    return std::unexpected<std::string>(std::move(message));
}

// "F1" .. "F12" exactly.
[[nodiscard]] bool is_function_key(const std::string& s) noexcept {
    if (s.size() < 2u || s.size() > 3u || s[0] != 'F' || s[1] < '1' || s[1] > '9') {
        return false;
    }
    if (s.size() == 2u) {
        return true;
    }
    return s[1] == '1' && s[2] >= '0' && s[2] <= '2';
}

// diagnostics.textureSwizzle: {} (off) or all three values, a configuration addrlib has RB+ patterns for and a base
// pipe / bank XOR inside the widest XOR mode's mask under it. Nothing is clamped or completed.
[[nodiscard]] std::expected<std::optional<DiagnosticTextureSwizzle>, std::string> diagnostic_texture_swizzle(
    const std::string& key, const Json& value) {
    if (!value.is_object()) {
        return refuse(key + " is not an object");
    }
    constexpr const char* kNames[3] = {"pipesLog2", "packersLog2", "pipeBankXor"};
    constexpr std::uint64_t kMax[3] = {6u, 5u, 255u};
    std::uint32_t values[3]{};
    std::size_t given = 0;
    for (const auto& [name, v] : value.items()) {
        std::size_t i = 0;
        while (i < 3u && name != kNames[i]) {
            ++i;
        }
        if (i == 3u) {
            return refuse(key + "." + name + " is not a parameter of this setting (pipesLog2, packersLog2, pipeBankXor)");
        }
        if (!v.is_number_unsigned() || v.get<std::uint64_t>() > kMax[i]) {
            return refuse(key + "." + name + " is not an integer between 0 and " + std::to_string(kMax[i]));
        }
        values[i] = static_cast<std::uint32_t>(v.get<std::uint64_t>());
        ++given;
    }
    if (given == 0u) {
        return std::optional<DiagnosticTextureSwizzle>{};  // {}: off
    }
    if (given != 3u) {
        return refuse(key + " gives only some of pipesLog2, packersLog2, pipeBankXor (all three or none)");
    }
    const graphics::console_texture::PipeConfig pipes{.pipes_log2 = values[0], .packers_log2 = values[1]};
    if (!graphics::console_texture::valid_rb_plus(pipes)) {
        return refuse(key + ": pipesLog2 " + std::to_string(values[0]) + " with packersLog2 " +
                      std::to_string(values[1]) +
                      " is not a configuration addrlib has RB+ patterns for (packers <= pipes <= packers * 4)");
    }
    const std::uint32_t mask = graphics::console_texture::widest_pipe_bank_xor_mask(pipes);
    if ((values[2] & ~mask) != 0u) {
        return refuse(key + ".pipeBankXor " + std::to_string(values[2]) + " has bits outside the mask " +
                      std::to_string(mask) + " of the pipe / bank XOR modes under these pipes and packers");
    }
    return std::optional<DiagnosticTextureSwizzle>{
        DiagnosticTextureSwizzle{.pipes_log2 = values[0], .packers_log2 = values[1], .pipe_bank_xor = values[2]}};
}

}  // namespace

std::expected<RuntimeConfig, std::string> parse_runtime_config(std::string_view json_text) {
    if (json_text.starts_with("\xEF\xBB\xBF")) {
        json_text.remove_prefix(3);
    }
    const Json doc = Json::parse(json_text.begin(), json_text.end(), nullptr, /*allow_exceptions=*/false);
    if (doc.is_discarded()) {
        return refuse("the configuration is not valid JSON");
    }
    if (!doc.is_object()) {
        return refuse("the configuration is not a JSON object");
    }
    const auto version = doc.find("schemaVersion");
    if (version == doc.end() || !version->is_number_unsigned() ||
        version->get<std::uint64_t>() != kSupportedSchemaVersion) {
        return refuse("schemaVersion is missing or not 1 (this runtime reads version 1 of pz-config.schema.json)");
    }
    const auto global = doc.find("global");
    if (global == doc.end() || !global->is_object()) {
        return refuse("global is missing or not an object");
    }
    const auto settings = global->find("settings");
    if (settings == global->end() || !settings->is_object()) {
        return refuse("global.settings is missing or not an object");
    }

    RuntimeConfig out;
    for (const auto& [group_name, group] : settings->items()) {
        if (!group.is_object()) {
            return refuse("global.settings." + group_name + " is not an object");
        }
        for (const auto& [name, value] : group.items()) {
            const std::string key = group_name + "." + name;
            if (key == "advanced.allowSoftwareAdapter") {
                if (!value.is_boolean()) {
                    return refuse(key + " is not a boolean");
                }
                out.allow_software_adapter = value.get<bool>();
            } else if (key == "advanced.timeoutMs") {
                if (!value.is_number_unsigned() ||
                    value.get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
                    return refuse(key + " is not an integer between 0 and 2147483647");
                }
                const auto ms = static_cast<std::uint32_t>(value.get<std::uint64_t>());
                if (ms != 0u) {
                    out.timeout_ms = ms;
                }
            } else if (key == "console.profile") {
                const std::string profile = value.is_string() ? value.get<std::string>() : std::string();
                if (profile != "series-x" && profile != "series-s") {
                    return refuse(key + " is not one of series-x, series-s");
                }
                out.console_profile = profile;
            } else if (key == "graphics.vsync") {
                if (!value.is_boolean()) {
                    return refuse(key + " is not a boolean");
                }
                out.vsync = value.get<bool>();
            } else if (key == "graphics.fpsLimit") {
                if (!value.is_number_unsigned() || value.get<std::uint64_t>() > 1000u) {
                    return refuse(key + " is not an integer between 0 and 1000");
                }
                const auto fps = static_cast<std::uint32_t>(value.get<std::uint64_t>());
                if (fps != 0u) {
                    out.fps_limit = fps;
                }
            } else if (key == "input.source") {
                const std::string source = value.is_string() ? value.get<std::string>() : std::string();
                if (source != "xinput" && source != "sdl3") {
                    return refuse(key + " is not one of xinput, sdl3");
                }
                out.input_source = source;
            } else if (key == "input.keyboardMouse") {
                if (!value.is_boolean()) {
                    return refuse(key + " is not a boolean");
                }
                out.keyboard_mouse = value.get<bool>();
            } else if (key == "input.keyboardBindings") {
                if (!value.is_object()) {
                    return refuse(key + " is not an object");
                }
                for (const auto& [action, keyname] : value.items()) {
                    if (!keyname.is_string()) {
                        return refuse(key + "." + action + " is not a string");
                    }
                    const std::string k = keyname.get<std::string>();
                    if (!pz::abi::pad_control_from_name(action).has_value()) {
                        return refuse(key + "." + action + " is not a controller action this runtime knows");
                    }
                    if (!k.empty() && !pz::abi::virtual_key_from_name(k).has_value()) {
                        return refuse(key + "." + action + " names a key this runtime does not know: " + k);
                    }
                    out.keyboard_bindings.emplace_back(action, k);
                }
            } else if (key == "input.controllerBindings") {
                if (!value.is_object()) {
                    return refuse(key + " is not an object");
                }
                for (const auto& [target, physical] : value.items()) {
                    if (!physical.is_string()) {
                        return refuse(key + "." + target + " is not a string");
                    }
                    out.controller_bindings.emplace_back(target, physical.get<std::string>());
                }
                std::vector<std::string> problems;
                (void)pz::abi::ControllerButtonMapping::from_bindings(out.controller_bindings, &problems);
                if (!problems.empty()) {
                    return refuse(key + ": " + problems.front());
                }
            } else if (key == "input.vibrationStrength" || key == "input.leftStickDeadzone" ||
                       key == "input.rightStickDeadzone" || key == "input.leftTriggerDeadzone" ||
                       key == "input.rightTriggerDeadzone") {
                const bool vibration = key == "input.vibrationStrength";
                const std::uint64_t max_percent = vibration ? 100u : 50u;
                if (!value.is_number_unsigned() || value.get<std::uint64_t>() > max_percent) {
                    return refuse(key + " is not an integer between 0 and " + std::to_string(max_percent));
                }
                const auto percent = static_cast<std::uint32_t>(value.get<std::uint64_t>());
                if (vibration) {
                    out.vibration_strength = percent;
                } else if (key == "input.leftStickDeadzone") {
                    out.left_stick_deadzone = percent;
                } else if (key == "input.rightStickDeadzone") {
                    out.right_stick_deadzone = percent;
                } else if (key == "input.leftTriggerDeadzone") {
                    out.left_trigger_deadzone = percent;
                } else {
                    out.right_trigger_deadzone = percent;
                }
            } else if (key == "diagnostics.textureSwizzle") {
                auto swizzle = diagnostic_texture_swizzle(key, value);
                if (!swizzle.has_value()) {
                    return refuse(std::move(swizzle.error()));
                }
                out.diagnostic_texture_swizzle = *swizzle;
            } else if (key == "overlay.enabled") {
                if (!value.is_boolean()) {
                    return refuse(key + " is not a boolean");
                }
                out.overlay_enabled = value.get<bool>();
            } else if (key == "overlay.mode") {
                const std::string mode = value.is_string() ? value.get<std::string>() : std::string();
                if (mode != "minimal" && mode != "detailed" && mode != "developer") {
                    return refuse(key + " is not one of minimal, detailed, developer");
                }
                out.overlay_mode = mode;
            } else if (key == "overlay.shortcut") {
                const std::string shortcut = value.is_string() ? value.get<std::string>() : std::string();
                if (!is_function_key(shortcut)) {
                    return refuse(key + " is not one of F1 to F12 (this runtime supports only those keys)");
                }
                out.overlay_shortcut = shortcut;
            } else if (key == "overlay.refreshRateHz") {
                if (!value.is_number_unsigned() || value.get<std::uint64_t>() < 1u || value.get<std::uint64_t>() > 60u) {
                    return refuse(key + " is not an integer between 1 and 60");
                }
                out.overlay_refresh_rate_hz = static_cast<std::uint32_t>(value.get<std::uint64_t>());
            } else if (key == "overlay.position") {
                const std::string position = value.is_string() ? value.get<std::string>() : std::string();
                if (position != "top-left" && position != "top-right" && position != "bottom-left" &&
                    position != "bottom-right") {
                    return refuse(key + " is not one of top-left, top-right, bottom-left, bottom-right");
                }
                out.overlay_position = position;
            } else if (key == "overlay.opacity") {
                if (!value.is_number_unsigned() || value.get<std::uint64_t>() < 20u || value.get<std::uint64_t>() > 100u) {
                    return refuse(key + " is not an integer between 20 and 100");
                }
                out.overlay_opacity = static_cast<std::uint32_t>(value.get<std::uint64_t>());
            } else if (key == "overlay.textSize") {
                if (!value.is_number_unsigned() || value.get<std::uint64_t>() < 50u || value.get<std::uint64_t>() > 250u) {
                    return refuse(key + " is not an integer between 50 and 250");
                }
                out.overlay_text_size = static_cast<std::uint32_t>(value.get<std::uint64_t>());
            } else {
                out.not_applied.push_back(key);
            }
        }
    }
    return out;
}

std::expected<RuntimeConfig, std::string> load_runtime_config(const std::filesystem::path& file) {
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(file, ec);
    if (ec) {
        return refuse("the configuration file cannot be read: " + ec.message());
    }
    if (size > kMaxDocumentBytes) {
        return refuse("the configuration file is larger than 1 MiB");
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return refuse("the configuration file cannot be opened");
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) {
        return refuse("reading the configuration file failed");
    }
    return parse_runtime_config(text);
}

}  // namespace pz::app
