// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/app/runtime_config.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

#include <gtest/gtest.h>

namespace {

using pz::app::load_runtime_config;
using pz::app::parse_runtime_config;

[[nodiscard]] std::string document(const std::string& settings) {
    return R"({"schemaVersion":1,"runtime":{},"launcher":{},"selectedGameId":null,)"
           R"("global":{"settings":)" + settings + R"(},"profiles":[],"games":[]})";
}

TEST(RuntimeConfig, AppliesTheSettingsThisRuntimeImplements) {
    const auto cfg = parse_runtime_config(document(R"({"advanced":{"allowSoftwareAdapter":true,"timeoutMs":45000}})"));
    ASSERT_TRUE(cfg.has_value()) << cfg.error();
    ASSERT_TRUE(cfg->allow_software_adapter.has_value());
    EXPECT_TRUE(*cfg->allow_software_adapter);
    ASSERT_TRUE(cfg->timeout_ms.has_value());
    EXPECT_EQ(*cfg->timeout_ms, 45000u);
    EXPECT_TRUE(cfg->not_applied.empty());
}

TEST(RuntimeConfig, EmptySettingsAndZeroTimeoutLeaveTheDefaults) {
    const auto empty = parse_runtime_config(document("{}"));
    ASSERT_TRUE(empty.has_value()) << empty.error();
    EXPECT_FALSE(empty->allow_software_adapter.has_value());
    EXPECT_FALSE(empty->timeout_ms.has_value());

    const auto zero = parse_runtime_config(document(R"({"advanced":{"timeoutMs":0,"allowSoftwareAdapter":false}})"));
    ASSERT_TRUE(zero.has_value()) << zero.error();
    EXPECT_FALSE(zero->timeout_ms.has_value());
    ASSERT_TRUE(zero->allow_software_adapter.has_value());
    EXPECT_FALSE(*zero->allow_software_adapter);
}

TEST(RuntimeConfig, NamesEverySettingItDoesNotApply) {
    const auto cfg = parse_runtime_config(
        document(R"({"graphics":{"fpsUnlocked":true,"upscaler":"fsr"},"overlay":{"enabled":true},"advanced":{"timeoutMs":1000}})"));
    ASSERT_TRUE(cfg.has_value()) << cfg.error();
    auto keys = cfg->not_applied;
    std::sort(keys.begin(), keys.end());
    const std::vector<std::string> expected{"graphics.fpsUnlocked", "graphics.upscaler"};
    EXPECT_EQ(keys, expected);
    ASSERT_TRUE(cfg->timeout_ms.has_value());
    EXPECT_EQ(*cfg->timeout_ms, 1000u);
}

TEST(RuntimeConfig, RefusesDocumentsItCannotTrust) {
    EXPECT_FALSE(parse_runtime_config("").has_value());
    EXPECT_FALSE(parse_runtime_config("{not json").has_value());
    EXPECT_FALSE(parse_runtime_config("[1,2]").has_value());
    EXPECT_FALSE(parse_runtime_config(R"({"global":{"settings":{}}})").has_value());
    EXPECT_FALSE(parse_runtime_config(R"({"schemaVersion":2,"global":{"settings":{}}})").has_value());
    EXPECT_FALSE(parse_runtime_config(R"({"schemaVersion":1})").has_value());
    EXPECT_FALSE(parse_runtime_config(R"({"schemaVersion":1,"global":{"settings":[]}})").has_value());
    EXPECT_FALSE(parse_runtime_config(document(R"({"advanced":7})")).has_value());
    EXPECT_FALSE(parse_runtime_config(document(R"({"advanced":{"allowSoftwareAdapter":"yes"}})")).has_value());
    EXPECT_FALSE(parse_runtime_config(document(R"({"advanced":{"timeoutMs":-5}})")).has_value());
    EXPECT_FALSE(parse_runtime_config(document(R"({"advanced":{"timeoutMs":1.5}})")).has_value());
    EXPECT_FALSE(parse_runtime_config(document(R"({"advanced":{"timeoutMs":2147483648}})")).has_value());
}

TEST(RuntimeConfig, AppliesTheConsoleProfile) {
    for (const char* profile : {"series-x", "series-s"}) {
        const auto cfg = parse_runtime_config(document(std::string(R"({"console":{"profile":")") + profile + R"("}})"));
        ASSERT_TRUE(cfg.has_value()) << profile << ": " << cfg.error();
        ASSERT_TRUE(cfg->console_profile.has_value());
        EXPECT_EQ(*cfg->console_profile, profile);
        EXPECT_TRUE(cfg->not_applied.empty());
    }
    for (const char* profile : {"", "series-z", "Series-S", "series_s", "xbox-one", "series-s "}) {
        const auto cfg = parse_runtime_config(document(std::string(R"({"console":{"profile":")") + profile + R"("}})"));
        ASSERT_FALSE(cfg.has_value()) << "\"" << profile << "\" must be refused";
        EXPECT_NE(cfg.error().find("console.profile"), std::string::npos) << cfg.error();
    }
    EXPECT_FALSE(parse_runtime_config(document(R"({"console":{"profile":1}})")).has_value());
    const auto absent = parse_runtime_config(document(R"({"console":{}})"));
    ASSERT_TRUE(absent.has_value()) << absent.error();
    EXPECT_FALSE(absent->console_profile.has_value());
}

TEST(RuntimeConfig, AppliesTheOverlaySettings) {
    const auto cfg = parse_runtime_config(document(
        R"({"overlay":{"enabled":true,"mode":"developer","shortcut":"F12","refreshRateHz":30,"position":"top-right","opacity":50,"textSize":150,"metrics":["baseFps"]}})"));
    ASSERT_TRUE(cfg.has_value()) << cfg.error();
    ASSERT_TRUE(cfg->overlay_enabled.has_value());
    EXPECT_TRUE(*cfg->overlay_enabled);
    ASSERT_TRUE(cfg->overlay_mode.has_value());
    EXPECT_EQ(*cfg->overlay_mode, "developer");
    ASSERT_TRUE(cfg->overlay_shortcut.has_value());
    EXPECT_EQ(*cfg->overlay_shortcut, "F12");
    ASSERT_TRUE(cfg->overlay_refresh_rate_hz.has_value());
    EXPECT_EQ(*cfg->overlay_refresh_rate_hz, 30u);
    ASSERT_TRUE(cfg->overlay_position.has_value());
    EXPECT_EQ(*cfg->overlay_position, "top-right");
    ASSERT_TRUE(cfg->overlay_opacity.has_value());
    EXPECT_EQ(*cfg->overlay_opacity, 50u);
    ASSERT_TRUE(cfg->overlay_text_size.has_value());
    EXPECT_EQ(*cfg->overlay_text_size, 150u);
    // overlay.metrics stays unapplied and is named (position, opacity and textSize were applied
    // when this test was written with them as unapplied keys).
    auto keys = cfg->not_applied;
    std::sort(keys.begin(), keys.end());
    const std::vector<std::string> expected{"overlay.metrics"};
    EXPECT_EQ(keys, expected);

    const auto absent = parse_runtime_config(document(R"({"overlay":{}})"));
    ASSERT_TRUE(absent.has_value()) << absent.error();
    EXPECT_FALSE(absent->overlay_enabled.has_value());
    EXPECT_FALSE(absent->overlay_mode.has_value());
    EXPECT_FALSE(absent->overlay_shortcut.has_value());
    EXPECT_FALSE(absent->overlay_refresh_rate_hz.has_value());
    EXPECT_FALSE(absent->overlay_position.has_value());
    EXPECT_FALSE(absent->overlay_opacity.has_value());
    EXPECT_FALSE(absent->overlay_text_size.has_value());
}

TEST(RuntimeConfig, AppliesTheOverlayAppearanceSettingsWithinTheSchemaRanges) {
    for (const char* position : {"top-left", "top-right", "bottom-left", "bottom-right"}) {
        const auto cfg = parse_runtime_config(document(std::string(R"({"overlay":{"position":")") + position + R"("}})"));
        ASSERT_TRUE(cfg.has_value()) << position << ": " << cfg.error();
        EXPECT_EQ(*cfg->overlay_position, position);
    }
    for (const char* position : {"", "center", "Top-Left", "top_left", "left", "top-left ", "bottom"}) {
        const auto cfg = parse_runtime_config(document(std::string(R"({"overlay":{"position":")") + position + R"("}})"));
        ASSERT_FALSE(cfg.has_value()) << "\"" << position << "\" must be refused";
        EXPECT_NE(cfg.error().find("overlay.position"), std::string::npos) << cfg.error();
    }
    EXPECT_FALSE(parse_runtime_config(document(R"({"overlay":{"position":1}})")).has_value());

    for (const char* opacity : {"20", "21", "85", "99", "100"}) {
        const auto cfg = parse_runtime_config(document(std::string(R"({"overlay":{"opacity":)") + opacity + "}}"));
        ASSERT_TRUE(cfg.has_value()) << opacity << ": " << cfg.error();
        EXPECT_EQ(*cfg->overlay_opacity, static_cast<std::uint32_t>(std::stoul(opacity)));
    }
    for (const char* opacity : {"0", "19", "101", "-1", "85.5", "\"85\"", "true", "null"}) {
        const auto cfg = parse_runtime_config(document(std::string(R"({"overlay":{"opacity":)") + opacity + "}}"));
        ASSERT_FALSE(cfg.has_value()) << opacity << " must be refused";
        EXPECT_NE(cfg.error().find("overlay.opacity"), std::string::npos) << cfg.error();
    }

    for (const char* size : {"50", "51", "100", "249", "250"}) {
        const auto cfg = parse_runtime_config(document(std::string(R"({"overlay":{"textSize":)") + size + "}}"));
        ASSERT_TRUE(cfg.has_value()) << size << ": " << cfg.error();
        EXPECT_EQ(*cfg->overlay_text_size, static_cast<std::uint32_t>(std::stoul(size)));
    }
    for (const char* size : {"0", "49", "251", "1000", "-100", "100.5", "\"100\"", "false"}) {
        const auto cfg = parse_runtime_config(document(std::string(R"({"overlay":{"textSize":)") + size + "}}"));
        ASSERT_FALSE(cfg.has_value()) << size << " must be refused";
        EXPECT_NE(cfg.error().find("overlay.textSize"), std::string::npos) << cfg.error();
    }
}

TEST(RuntimeConfig, AppliesVsyncAndTheFrameRateLimit) {
    const auto cfg = parse_runtime_config(document(R"({"graphics":{"vsync":false,"fpsLimit":144,"fpsUnlocked":true}})"));
    ASSERT_TRUE(cfg.has_value()) << cfg.error();
    ASSERT_TRUE(cfg->vsync.has_value());
    EXPECT_FALSE(*cfg->vsync);
    ASSERT_TRUE(cfg->fps_limit.has_value());
    EXPECT_EQ(*cfg->fps_limit, 144u);
    // Only fpsUnlocked stays unapplied.
    const std::vector<std::string> expected{"graphics.fpsUnlocked"};
    EXPECT_EQ(cfg->not_applied, expected);

    const auto on = parse_runtime_config(document(R"({"graphics":{"vsync":true,"fpsLimit":0}})"));
    ASSERT_TRUE(on.has_value()) << on.error();
    ASSERT_TRUE(on->vsync.has_value());
    EXPECT_TRUE(*on->vsync);
    EXPECT_FALSE(on->fps_limit.has_value()) << "0 means no limit";

    const auto absent = parse_runtime_config(document(R"({"graphics":{}})"));
    ASSERT_TRUE(absent.has_value()) << absent.error();
    EXPECT_FALSE(absent->vsync.has_value());
    EXPECT_FALSE(absent->fps_limit.has_value());

    for (const char* fps : {"1", "30", "60", "999", "1000"}) {
        const auto c = parse_runtime_config(document(std::string(R"({"graphics":{"fpsLimit":)") + fps + "}}"));
        ASSERT_TRUE(c.has_value()) << fps << ": " << c.error();
        EXPECT_EQ(*c->fps_limit, static_cast<std::uint32_t>(std::stoul(fps)));
    }
    for (const char* fps : {"1001", "100000", "-1", "60.5", "\"60\"", "true", "null"}) {
        const auto c = parse_runtime_config(document(std::string(R"({"graphics":{"fpsLimit":)") + fps + "}}"));
        ASSERT_FALSE(c.has_value()) << fps << " must be refused";
        EXPECT_NE(c.error().find("graphics.fpsLimit"), std::string::npos) << c.error();
    }
    for (const char* v : {"1", "0", "\"true\"", "null", "[]"}) {
        const auto c = parse_runtime_config(document(std::string(R"({"graphics":{"vsync":)") + v + "}}"));
        ASSERT_FALSE(c.has_value()) << v << " must be refused";
        EXPECT_NE(c.error().find("graphics.vsync"), std::string::npos) << c.error();
    }
}

TEST(RuntimeConfig, AcceptsExactlyTheFunctionKeysAsOverlayShortcut) {
    for (const char* key : {"F1", "F2", "F9", "F10", "F11", "F12"}) {
        const auto cfg = parse_runtime_config(document(std::string(R"({"overlay":{"shortcut":")") + key + R"("}})"));
        ASSERT_TRUE(cfg.has_value()) << key << ": " << cfg.error();
        EXPECT_EQ(*cfg->overlay_shortcut, key);
    }
    for (const char* key : {"", "F0", "F13", "F01", "f10", "Ctrl+F10", "Insert", "F", "F100", "10"}) {
        const auto cfg = parse_runtime_config(document(std::string(R"({"overlay":{"shortcut":")") + key + R"("}})"));
        ASSERT_FALSE(cfg.has_value()) << "\"" << key << "\" must be refused";
        EXPECT_NE(cfg.error().find("overlay.shortcut"), std::string::npos) << cfg.error();
    }
    EXPECT_FALSE(parse_runtime_config(document(R"({"overlay":{"shortcut":10}})")).has_value());
}

TEST(RuntimeConfig, RefusesOverlayValuesOutsideTheirDomain) {
    EXPECT_FALSE(parse_runtime_config(document(R"({"overlay":{"enabled":"yes"}})")).has_value());
    EXPECT_FALSE(parse_runtime_config(document(R"({"overlay":{"mode":"verbose"}})")).has_value());
    EXPECT_FALSE(parse_runtime_config(document(R"({"overlay":{"mode":1}})")).has_value());
    EXPECT_FALSE(parse_runtime_config(document(R"({"overlay":{"refreshRateHz":0}})")).has_value());
    EXPECT_FALSE(parse_runtime_config(document(R"({"overlay":{"refreshRateHz":61}})")).has_value());
    EXPECT_FALSE(parse_runtime_config(document(R"({"overlay":{"refreshRateHz":2.5}})")).has_value());
    for (const char* mode : {"minimal", "detailed", "developer"}) {
        const auto cfg = parse_runtime_config(document(std::string(R"({"overlay":{"mode":")") + mode + R"("}})"));
        ASSERT_TRUE(cfg.has_value()) << mode << ": " << cfg.error();
        EXPECT_EQ(*cfg->overlay_mode, mode);
    }
}

TEST(RuntimeConfig, LoadsAFileWithByteOrderMarkAndReportsAMissingOne) {
    const std::filesystem::path dir = std::filesystem::temp_directory_path();
    const std::filesystem::path file = dir / "pz_runtime_config_test.json";
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << "\xEF\xBB\xBF" << document(R"({"advanced":{"timeoutMs":2500}})");
    }
    const auto cfg = load_runtime_config(file);
    std::error_code ec;
    std::filesystem::remove(file, ec);
    ASSERT_TRUE(cfg.has_value()) << cfg.error();
    ASSERT_TRUE(cfg->timeout_ms.has_value());
    EXPECT_EQ(*cfg->timeout_ms, 2500u);

    EXPECT_FALSE(load_runtime_config(dir / "pz_runtime_config_missing.json").has_value());
}

// diagnostics.textureSwizzle: {} is off, all three values in range a configuration addrlib has RB+ patterns for (the
// values here are arbitrary valid ones, not a console's); a partial setting, an unknown member, a pair without RB+
// patterns and a XOR outside the widest mode's mask are refused, never clamped.
TEST(RuntimeConfig, AppliesTheDiagnosticTextureSwizzleOnlyWhenComplete) {
    const auto on = parse_runtime_config(
        document(R"({"diagnostics":{"textureSwizzle":{"pipesLog2":2,"packersLog2":1,"pipeBankXor":3}}})"));
    ASSERT_TRUE(on.has_value()) << on.error();
    ASSERT_TRUE(on->diagnostic_texture_swizzle.has_value());
    EXPECT_EQ(*on->diagnostic_texture_swizzle,
              (pz::app::DiagnosticTextureSwizzle{.pipes_log2 = 2u, .packers_log2 = 1u, .pipe_bank_xor = 3u}));
    EXPECT_TRUE(on->not_applied.empty());

    // The widest mask under 2 pipes log2: two pipe bits, then four bank bits past two column bits (0xf3).
    const auto banks = parse_runtime_config(
        document(R"({"diagnostics":{"textureSwizzle":{"pipesLog2":2,"packersLog2":1,"pipeBankXor":243}}})"));
    ASSERT_TRUE(banks.has_value()) << banks.error();

    for (const char* off : {R"({"diagnostics":{"textureSwizzle":{}}})", R"({"diagnostics":{}})", "{}"}) {
        const auto c = parse_runtime_config(document(off));
        ASSERT_TRUE(c.has_value()) << off << ": " << c.error();
        EXPECT_FALSE(c->diagnostic_texture_swizzle.has_value()) << off;
        EXPECT_TRUE(c->not_applied.empty()) << off;
    }

    for (const char* body : {R"({"diagnostics":{"textureSwizzle":{"pipesLog2":2,"packersLog2":1}}})",
                             R"({"diagnostics":{"textureSwizzle":{"pipeBankXor":0}}})",
                             R"({"diagnostics":{"textureSwizzle":{"pipesLog2":2,"packersLog2":1,"pipeBankXor":3,"x":1}}})",
                             R"({"diagnostics":{"textureSwizzle":{"pipesLog2":3,"packersLog2":0,"pipeBankXor":0}}})",
                             R"({"diagnostics":{"textureSwizzle":{"pipesLog2":0,"packersLog2":1,"pipeBankXor":0}}})",
                             R"({"diagnostics":{"textureSwizzle":{"pipesLog2":7,"packersLog2":5,"pipeBankXor":0}}})",
                             R"({"diagnostics":{"textureSwizzle":{"pipesLog2":2,"packersLog2":1,"pipeBankXor":4}}})",
                             R"({"diagnostics":{"textureSwizzle":{"pipesLog2":2,"packersLog2":1,"pipeBankXor":256}}})",
                             R"({"diagnostics":{"textureSwizzle":{"pipesLog2":-1,"packersLog2":0,"pipeBankXor":0}}})",
                             R"({"diagnostics":{"textureSwizzle":{"pipesLog2":"2","packersLog2":1,"pipeBankXor":0}}})",
                             R"({"diagnostics":{"textureSwizzle":[2,1,0]}})", R"({"diagnostics":{"textureSwizzle":null}})"}) {
        const auto c = parse_runtime_config(document(body));
        ASSERT_FALSE(c.has_value()) << body << " must be refused";
        EXPECT_NE(c.error().find("diagnostics.textureSwizzle"), std::string::npos) << c.error();
    }
}

}  // namespace

TEST(RuntimeConfig, AppliesTheControllerBackendAndTheKeyboardMouseSettings) {
    const auto cfg = parse_runtime_config(document(
        R"({"input":{"source":"sdl3","keyboardMouse":true,"keyboardBindings":{"a":"Space","leftStickUp":"Up","b":"","x":"Mouse1"},"mouseSensitivity":2}})"));
    ASSERT_TRUE(cfg.has_value()) << cfg.error();
    ASSERT_TRUE(cfg->input_source.has_value());
    EXPECT_EQ(*cfg->input_source, "sdl3");
    ASSERT_TRUE(cfg->keyboard_mouse.has_value());
    EXPECT_TRUE(*cfg->keyboard_mouse);
    ASSERT_EQ(cfg->keyboard_bindings.size(), 4u);
    EXPECT_EQ(cfg->keyboard_bindings[0].first, "a");
    EXPECT_EQ(cfg->keyboard_bindings[0].second, "Space");
    // Only what the runtime does not apply is named.
    const std::vector<std::string> expected{"input.mouseSensitivity"};
    EXPECT_EQ(cfg->not_applied, expected);

    const auto none = parse_runtime_config(document(R"({"input":{}})"));
    ASSERT_TRUE(none.has_value()) << none.error();
    EXPECT_FALSE(none->input_source.has_value());
    EXPECT_FALSE(none->keyboard_mouse.has_value());
    EXPECT_TRUE(none->keyboard_bindings.empty());
}

TEST(RuntimeConfig, AppliesTheVibrationStrengthAndTheStickDeadZones) {
    const auto cfg = parse_runtime_config(document(
        R"({"input":{"vibrationStrength":0,"leftStickDeadzone":12,"rightStickDeadzone":50,"mouseSensitivity":50}})"));
    ASSERT_TRUE(cfg.has_value()) << cfg.error();
    ASSERT_TRUE(cfg->vibration_strength.has_value());
    EXPECT_EQ(*cfg->vibration_strength, 0u);
    ASSERT_TRUE(cfg->left_stick_deadzone.has_value());
    EXPECT_EQ(*cfg->left_stick_deadzone, 12u);
    ASSERT_TRUE(cfg->right_stick_deadzone.has_value());
    EXPECT_EQ(*cfg->right_stick_deadzone, 50u);
    // Mouse readings are not served: the sensitivity stays unapplied.
    const std::vector<std::string> expected{"input.mouseSensitivity"};
    EXPECT_EQ(cfg->not_applied, expected);

    const auto none = parse_runtime_config(document(R"({"input":{}})"));
    ASSERT_TRUE(none.has_value()) << none.error();
    EXPECT_FALSE(none->vibration_strength.has_value());
    EXPECT_FALSE(none->left_stick_deadzone.has_value());
    EXPECT_FALSE(none->right_stick_deadzone.has_value());

    for (const char* body : {R"({"input":{"vibrationStrength":101}})", R"({"input":{"vibrationStrength":-1}})",
                             R"({"input":{"vibrationStrength":true}})", R"({"input":{"leftStickDeadzone":51}})",
                             R"({"input":{"rightStickDeadzone":"10"}})"}) {
        const auto c = parse_runtime_config(document(body));
        ASSERT_FALSE(c.has_value()) << body << " must be refused";
        EXPECT_NE(c.error().find("input."), std::string::npos) << c.error();
    }
}

TEST(RuntimeConfig, AppliesTheTriggerDeadZonesAndTheControllerBindings) {
    const auto cfg = parse_runtime_config(document(
        R"({"input":{"leftTriggerDeadzone":8,"rightTriggerDeadzone":50,"controllerBindings":{"a":"b","B":"a","x":""}}})"));
    ASSERT_TRUE(cfg.has_value()) << cfg.error();
    ASSERT_TRUE(cfg->left_trigger_deadzone.has_value());
    EXPECT_EQ(*cfg->left_trigger_deadzone, 8u);
    ASSERT_TRUE(cfg->right_trigger_deadzone.has_value());
    EXPECT_EQ(*cfg->right_trigger_deadzone, 50u);
    EXPECT_EQ(cfg->controller_bindings.size(), 3u);
    EXPECT_TRUE(cfg->not_applied.empty());

    const auto none = parse_runtime_config(document(R"({"input":{}})"));
    ASSERT_TRUE(none.has_value()) << none.error();
    EXPECT_FALSE(none->left_trigger_deadzone.has_value());
    EXPECT_FALSE(none->right_trigger_deadzone.has_value());
    EXPECT_TRUE(none->controller_bindings.empty());
}

TEST(RuntimeConfig, RefusesTriggerDeadZonesAndControllerBindingsItCannotUse) {
    for (const char* body : {R"({"input":{"leftTriggerDeadzone":51}})", R"({"input":{"rightTriggerDeadzone":-1}})",
                             R"({"input":{"leftTriggerDeadzone":"5"}})", R"({"input":{"controllerBindings":[]}})",
                             R"({"input":{"controllerBindings":{"a":5}}})",
                             R"({"input":{"controllerBindings":{"jump":"a"}}})",
                             R"({"input":{"controllerBindings":{"a":"Space"}}})",
                             R"({"input":{"controllerBindings":{"leftTrigger":"a"}}})",
                             R"({"input":{"controllerBindings":{"a":"rightTrigger"}}})",
                             R"({"input":{"controllerBindings":{"a":"b","A":"x"}}})"}) {
        const auto c = parse_runtime_config(document(body));
        ASSERT_FALSE(c.has_value()) << body << " must be refused";
        EXPECT_NE(c.error().find("input."), std::string::npos) << c.error();
    }
}

TEST(RuntimeConfig, RefusesControllerSettingsOutsideTheirDomainAndBindingsItCannotUse) {
    for (const char* body : {R"({"input":{"source":"directinput"}})", R"({"input":{"source":3}})",
                             R"({"input":{"keyboardMouse":"yes"}})", R"({"input":{"keyboardBindings":[]}})",
                             R"({"input":{"keyboardBindings":{"a":5}}})",
                             R"({"input":{"keyboardBindings":{"jump":"Space"}}})",
                             R"({"input":{"keyboardBindings":{"a":"Hyper"}}})"}) {
        const auto c = parse_runtime_config(document(body));
        ASSERT_FALSE(c.has_value()) << body << " must be refused";
        EXPECT_NE(c.error().find("input."), std::string::npos) << c.error();
    }
}

