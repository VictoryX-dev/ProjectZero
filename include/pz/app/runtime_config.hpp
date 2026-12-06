// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime side of the shared configuration (schemas/pz-config.schema.json).
//
// The launcher writes one effective configuration document per run and passes it with
// `--config <file>`. The runtime reads the settings under `global.settings` and applies those it
// implements. A setting it does not implement is never applied partially or approximated: it is
// returned in `not_applied` so that the caller can say so. The capability report
// (`--capabilities-json`) is the list of what is applied; both must change together.
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pz::app {

// diagnostics.textureSwizzle: explicitly supplied parameters for addressing console textures in the pipe / bank XOR
// swizzle modes (pz/graphics/console_texture_layout.hpp: PipeConfig and one base pipe / bank XOR). DIAGNOSTIC: not
// verified against console hardware, never derived from console.profile, not a compatibility setting.
struct DiagnosticTextureSwizzle {
    std::uint32_t pipes_log2{0};
    std::uint32_t packers_log2{0};
    std::uint32_t pipe_bank_xor{0};
    [[nodiscard]] bool operator==(const DiagnosticTextureSwizzle&) const noexcept = default;
};

struct RuntimeConfig {
    // advanced.allowSoftwareAdapter
    std::optional<bool> allow_software_adapter;
    // advanced.timeoutMs; a value of 0 in the document means "runtime default" and leaves this empty.
    std::optional<std::uint32_t> timeout_ms;
    // console.profile: "series-x" | "series-s" (the console a console title is told it runs on)
    std::optional<std::string> console_profile;
    // overlay.enabled
    std::optional<bool> overlay_enabled;
    // overlay.mode: "minimal" | "detailed" | "developer"
    std::optional<std::string> overlay_mode;
    // overlay.shortcut: "F1" .. "F12"
    std::optional<std::string> overlay_shortcut;
    // overlay.refreshRateHz: 1..60 (how often the overlay's statistics and metrics are refreshed)
    std::optional<std::uint32_t> overlay_refresh_rate_hz;
    // overlay.position: "top-left" | "top-right" | "bottom-left" | "bottom-right"
    std::optional<std::string> overlay_position;
    // overlay.opacity: 20..100 (percent)
    std::optional<std::uint32_t> overlay_opacity;
    // overlay.textSize: 50..250 (percent)
    std::optional<std::uint32_t> overlay_text_size;
    // graphics.vsync: synchronize presentation with the display (true: sync interval 1; false: 0, with
    // tearing where the swap chain and the system allow it). Empty: the setting is not configured and
    // presentation is exactly what it is without it.
    std::optional<bool> vsync;
    // graphics.fpsLimit: 1..1000 frames per second; the document's 0 ("no limit") leaves this empty.
    std::optional<std::uint32_t> fps_limit;
    // input.source: "xinput" | "sdl3" (where a console title's controllers come from; sdl3 falls back to
    // xinput when SDL3 is not in the build or cannot start)
    std::optional<std::string> input_source;
    // input.keyboardMouse: the keyboard and mouse buttons drive controller 1 of a console title
    std::optional<bool> keyboard_mouse;
    // input.keyboardBindings: {action, key} overrides of the keyboard layout (action: a gamepad control name,
    // key: a key name, empty = unbound; both checked against pz/abi/console_input.hpp's names)
    std::vector<std::pair<std::string, std::string>> keyboard_bindings;
    // input.vibrationStrength: 0..100 (percent of the title's rumble levels; 0 = vibration off)
    std::optional<std::uint32_t> vibration_strength;
    // input.leftStickDeadzone / input.rightStickDeadzone: 0..50 (percent; 0 = raw)
    std::optional<std::uint32_t> left_stick_deadzone;
    std::optional<std::uint32_t> right_stick_deadzone;
    // input.leftTriggerDeadzone / input.rightTriggerDeadzone: 0..50 (percent; 0 = raw)
    std::optional<std::uint32_t> left_trigger_deadzone;
    std::optional<std::uint32_t> right_trigger_deadzone;
    // input.controllerBindings: {title button, physical button} entries (names of pz/abi/console_input.hpp's
    // PadControl buttons; empty physical button = unbound); checked with ControllerButtonMapping::from_bindings.
    std::vector<std::pair<std::string, std::string>> controller_bindings;
    // diagnostics.textureSwizzle: empty when absent or {} (off). All three values or none; checked when the document
    // is read: the pipe / packer pair must be one addrlib has RB+ patterns for (valid_rb_plus()) and the XOR must fit
    // widest_pipe_bank_xor_mask() under it. A texture whose own mode takes fewer XOR bits is refused per texture by
    // the console runtime (recorded), never clamped.
    std::optional<DiagnosticTextureSwizzle> diagnostic_texture_swizzle;
    // "<group>.<setting>" keys present in the document that this runtime does not apply.
    std::vector<std::string> not_applied;
};

// The error text names what is wrong with the document; a document that is refused is not applied
// in part.
[[nodiscard]] std::expected<RuntimeConfig, std::string> parse_runtime_config(std::string_view json_text);
[[nodiscard]] std::expected<RuntimeConfig, std::string> load_runtime_config(const std::filesystem::path& file);

}  // namespace pz::app
