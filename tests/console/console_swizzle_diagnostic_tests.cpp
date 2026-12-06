// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 / ADR-064: the DIAGNOSTIC pipe / bank XOR parameters (ConsoleRuntimeConfig::diagnostic_swizzle, the shared
// configuration's diagnostics.textureSwizzle). Textures in the pipe / bank XOR swizzle modes - the default render
// target and depth layouts among them - are addressed only with explicitly supplied parameters; nothing here maps a
// console to a configuration. Every configuration and base XOR below is an arbitrary valid one (valid_rb_plus())
// chosen for the test, not a console's.
//
// console_swizzle_app.c runs with the parameters and without them: xg_xs.dll copies in three XOR modes round-trip
// (or are refused without them), and a render target of the default layout in the title's own memory, drawn with
// clears, is read back into that memory tiled exactly as the texture computer tiles the image (or keeps its contents
// on the host without them). The measurement at the end runs only with PZ_CONSOLE_BENCH=1.

#include <gtest/gtest.h>

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "pz/abi/console_runtime.hpp"
#include "pz/abi/guest_process.hpp"
#include "pz/graphics/console_texture_layout.hpp"

namespace {

using namespace pz::abi;
namespace ct = pz::graphics::console_texture;

// Arbitrary valid parameters (not a console's): 4 pipes, 2 packers; a base XOR of one pipe bit (inside every XOR
// mode's mask under them) and one with a bank bit too (inside the 64 KiB modes' mask 0xf3, outside the 4 KiB modes'
// mask 0x3).
constexpr ConsoleDiagnosticSwizzle kArbitrary{.pipes_log2 = 2u, .packers_log2 = 1u, .pipe_bank_xor = 0x1u};
constexpr ConsoleDiagnosticSwizzle kArbitraryWithBankBits{.pipes_log2 = 2u, .packers_log2 = 1u, .pipe_bank_xor = 0x31u};

// The provider no longer records a line for the setting itself (the owner's decision: that the parameters were
// supplied is the gate report's diagnostic marker, which fails no gate); any line that began so would be a gap again.
constexpr const char* kDiagnosticLinePrefix = "graphics DIAGNOSTIC";

// The limit recorded when a render target in the title's memory cannot be detiled (console_resources.cpp).
constexpr const char* kHostOnlyTitleTexture =
    "d3d12_xs device resource at an address (0x428): a render target, depth or unordered access texture in the "
    "title's own memory that cannot be detiled here (several planes or samples, or a pipe / bank XOR swizzle mode) "
    "keeps its contents on the host alone: contents written by the GPU are not copied back to the title's memory, "
    "and what the title wrote there is not uploaded";

struct SwizzleRun {
    bool ran{false};  // false: skip, `why` says why
    std::string why;
    GuestExitReason reason{};
    std::uint32_t exit_code{0};
    ConsoleRuntimeCounters c{};
    ConsolePresentation p{};
    std::vector<std::string> gaps;
};

SwizzleRun run_swizzle_guest(std::optional<ConsoleDiagnosticSwizzle> diagnostic) {
    SwizzleRun r;
    const std::filesystem::path dir{PZ_CONSOLE_PAYLOAD_DIR};
    ConsoleRuntimeConfig cfg{};
    cfg.enable_debug_layer = true;
    cfg.hidden_window = true;
    cfg.max_error_texts = 16u;
    cfg.diagnostic_swizzle = diagnostic;
    auto console = ConsoleRuntimeProvider::create(cfg);
    if (!console.has_value()) {
        r.why = "the console provider was not created";
        return r;
    }
    GuestProcessConfig gc{};
    gc.host_package_root = dir;
    gc.exe_relative_path = L"console_swizzle_app.exe";
    gc.providers = {console->get()};
    gc.timeout = std::chrono::seconds{60};
    auto gp = GuestProcess::create(std::move(gc));
    if (!gp.has_value()) {
        r.why = "the guest process was not created: " + std::string{gp.error().message};
        return r;
    }
    if (auto loaded = (*gp)->load(); !loaded.has_value()) {
        r.why = "the guest was not loaded: " + std::string{loaded.error().detail};
        return r;
    }
    auto status = (*gp)->run();
    if (!status.has_value()) {
        r.why = "the guest did not run: " + std::string{status.error().message};
        return r;
    }
    (*gp)->teardown();
    r.c = (*console)->counters();
    r.p = (*console)->presentation();
    r.gaps = (*console)->unimplemented_device_methods();
    if (status->exit_code == 0x600Eu && r.c.device_create_refused == 1u) {
        r.why = "console device refused: " + (*console)->device_refusal_reason();
        return r;
    }
    r.reason = status->reason;
    r.exit_code = status->exit_code;
    r.ran = true;
    return r;
}

std::string joined(const std::vector<std::string>& lines) {
    std::string all;
    for (const auto& l : lines) {
        all += l + "\n";
    }
    return all;
}

std::size_t count_starting(const std::vector<std::string>& lines, const std::string& prefix) {
    return static_cast<std::size_t>(
        std::count_if(lines.begin(), lines.end(), [&](const std::string& l) { return l.starts_with(prefix); }));
}

bool has(const std::vector<std::string>& lines, const std::string& line) {
    return std::find(lines.begin(), lines.end(), line) != lines.end();
}

void expect_clean_host(const SwizzleRun& r) {
    EXPECT_TRUE(r.p.host_device_created);
    EXPECT_EQ(r.p.debug_errors, 0u) << joined(r.p.debug_error_texts);
    EXPECT_FALSE(r.p.device_removed);
    EXPECT_TRUE(r.p.torn_down);
    EXPECT_EQ(r.p.host_device_references_left, 0u);
    EXPECT_EQ(r.p.host_objects_abandoned, 0u);
}

// The image console_swizzle_app.c draws into its 64x64 RGBA8 target (RowColour / ColumnColour there).
std::vector<std::uint8_t> guest_image() {
    std::vector<std::uint8_t> rows(64u * 256u);
    for (std::uint32_t y = 0; y < 64u; ++y) {
        for (std::uint32_t x = 0; x < 64u; ++x) {
            std::uint8_t* p = rows.data() + y * 256u + x * 4u;
            const bool column = (x & 1u) != 0u;
            p[0] = column ? std::uint8_t{0x80u} : static_cast<std::uint8_t>(4u * y);
            p[1] = static_cast<std::uint8_t>(column ? 4u * x : 255u - 4u * y);
            p[2] = column ? static_cast<std::uint8_t>(255u - 4u * x) : std::uint8_t{0x40u};
            p[3] = column ? std::uint8_t{0x7fu} : std::uint8_t{0xffu};
        }
    }
    return rows;
}

// The guest's image tiled as a 64x64 RGBA8 texture in `mode` (sentinel 0xCD where it does not reach).
std::vector<std::uint8_t> tiled_image(std::uint32_t mode, std::optional<ct::PipeConfig> pipes,
                                      std::optional<std::uint32_t> pipe_bank_xor) {
    auto t = ct::make_texture(ct::TextureDesc{.dimension = ct::Dimension::Tex2d,
                                              .width = 64u,
                                              .height = 64u,
                                              .depth_or_array = 1u,
                                              .mips = 1u,
                                              .format = 28u,
                                              .samples = 1u,
                                              .swizzle = mode,
                                              .pipes = pipes,
                                              .pipe_bank_xor = {pipe_bank_xor, std::nullopt}});
    EXPECT_TRUE(t.has_value());
    if (!t.has_value()) {
        return {};
    }
    std::vector<std::uint8_t> tiled(t->size, 0xCDu);
    const auto rows = guest_image();
    EXPECT_TRUE(t->planes[0].layout.tile(tiled, 0u, 0u, rows, 256u, 0u).has_value());
    return tiled;
}

// What the guest's comparison of the title target's memory tells apart: the image tiled under the run's parameters
// is not the image tiled with another base XOR, another configuration, or the 64 KiB display mode, so a readback
// with any of those would fail the guest's byte comparison (0x718).
TEST(ConsoleSwizzleDiagnostic, TheGuestsTargetComparisonTellsParametersApart) {
    const ct::PipeConfig run{.pipes_log2 = kArbitrary.pipes_log2, .packers_log2 = kArbitrary.packers_log2};
    const auto expected = tiled_image(ct::kSw64KBRX, run, kArbitrary.pipe_bank_xor);
    ASSERT_EQ(expected.size(), 65536u);
    EXPECT_NE(expected, tiled_image(ct::kSw64KBRX, run, 0u));
    EXPECT_NE(expected, tiled_image(ct::kSw64KBRX, ct::PipeConfig{.pipes_log2 = 3u, .packers_log2 = 1u}, 0x1u));
    EXPECT_NE(expected, tiled_image(ct::kSw64KBD, std::nullopt, std::nullopt));
    // Without the parameters the layout keeps its size and has no addresses.
    auto plain = ct::make_texture(ct::TextureDesc{.dimension = ct::Dimension::Tex2d, .width = 64u, .height = 64u,
                                                  .depth_or_array = 1u, .mips = 1u, .format = 28u, .samples = 1u,
                                                  .swizzle = ct::kSw64KBRX});
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(plain->size, 65536u);
    EXPECT_FALSE(plain->planes[0].layout.addressable());
}

// With the parameters: xg_xs.dll's copies in 64 KiB R_X, 4 KiB S_X (a full chain, its tail included) and 64 KiB Z_X
// round-trip; the render target of the default layout in the title's own memory is registered with the coherency
// component, drawn into, and read back on the CPU's touch: its memory holds exactly the texture computer's tiling of
// the drawn image and not the display mode's. Nothing is recorded as a gap: applying the parameters is not a gap (the
// gate report's diagnostic marker says it), and nothing under them is unsupported here.
TEST(ConsoleSwizzleDiagnostic, XorRenderTargetInTheTitlesMemoryIsReadBackUnderTheParameters) {
    const SwizzleRun r = run_swizzle_guest(kArbitrary);
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0u) << std::hex << r.exit_code << ": 0x7xx names the guest's step that failed\n"
                               << joined(r.gaps);
    EXPECT_EQ(r.c.devices_created, 1u);
    EXPECT_EQ(r.c.resources_at_address, 1u);
    EXPECT_EQ(r.c.graphics_method_gap_calls, 0u);
    // Computers: the three round trips, the render target's and display mode's tilings of step 1, the target's size
    // and its two tilings in step 2. Copies: 1 + 7 + 1 mips in and out, two tilings in step 1, two in step 2.
    EXPECT_EQ(r.c.texture_computers_created, 3u + 2u + 3u);
    EXPECT_EQ(r.c.texture_copies, 2u * (1u + 7u + 1u) + 2u + 2u);
    // Every XOR layout made addressable under them: the three round trips, the render target's tiling (twice) and
    // size, the device's layout of the target in the title's memory. The display mode has no XOR.
    EXPECT_EQ(r.c.diagnostic_swizzle_layouts, 3u + 1u + 1u + 1u + 1u);
    // The render target in the title's memory is kept coherent, written by the GPU and read back once.
    const auto& tt = r.c.title_textures;
    EXPECT_EQ(tt.textures, 1u);
    EXPECT_EQ(tt.to_gpu_owned, 1u);
    EXPECT_EQ(tt.readbacks, 1u);
    EXPECT_EQ(tt.bytes_read_back, 65536u);
    EXPECT_EQ(count_starting(r.gaps, kDiagnosticLinePrefix), 0u) << joined(r.gaps);
    EXPECT_TRUE(r.gaps.empty()) << joined(r.gaps);
    expect_clean_host(r);
}

// The same guest without the parameters: the XOR copies are refused (E_NOTIMPL, recorded), the render target in the
// title's memory keeps its contents on the host (the recorded limit, no coherency, no readback: its memory keeps the
// guest's sentinel), and no DIAGNOSTIC line or count appears - exactly as before the parameters existed.
TEST(ConsoleSwizzleDiagnostic, WithoutTheParametersXorLayoutsStayUnaddressable) {
    const SwizzleRun r = run_swizzle_guest(std::nullopt);
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0x6A0Fu) << std::hex << r.exit_code << "\n" << joined(r.gaps);
    EXPECT_EQ(r.c.diagnostic_swizzle_layouts, 0u);
    EXPECT_EQ(r.c.texture_copies, 0u);
    EXPECT_EQ(r.c.title_textures.textures, 0u);
    EXPECT_EQ(r.c.title_textures.readbacks, 0u);
    EXPECT_EQ(count_starting(r.gaps, "graphics DIAGNOSTIC"), 0u) << joined(r.gaps);
    ASSERT_EQ(r.gaps.size(), 3u) << joined(r.gaps);
    EXPECT_EQ(r.gaps[0], "xg_xs.dll texture computer copy into a subresource (0x40): a copy of swizzle mode 0x0000001B "
                         "or a multisampled layout is not implemented (E_NOTIMPL)");
    EXPECT_EQ(r.gaps[1], "xg_xs.dll texture computer copy into a subresource (0x40): a copy of swizzle mode 0x00000015 "
                         "or a multisampled layout is not implemented (E_NOTIMPL)");
    EXPECT_EQ(r.gaps[2], kHostOnlyTitleTexture);
    expect_clean_host(r);
}

// A base XOR inside the 64 KiB modes' mask but outside the 4 KiB modes' mask under the same configuration: the 64 KiB
// layouts are addressed (the target is read back as before), the 4 KiB S_X texture stays unsupported - its copies are
// refused and the reason recorded once; nothing is clamped.
TEST(ConsoleSwizzleDiagnostic, ABaseXorOutsideAModesMaskLeavesThatModeUnsupported) {
    const SwizzleRun r = run_swizzle_guest(kArbitraryWithBankBits);
    if (!r.ran) {
        GTEST_SKIP() << r.why;
    }
    EXPECT_EQ(r.reason, GuestExitReason::ReturnedFromEntry);
    EXPECT_EQ(r.exit_code, 0x6A01u) << std::hex << r.exit_code << "\n" << joined(r.gaps);
    EXPECT_EQ(r.c.title_textures.readbacks, 1u);
    EXPECT_TRUE(has(r.gaps, "xg_xs.dll XGCreateTextureComputer: a texture of swizzle mode 0x00000015 is not "
                            "addressable under the diagnostic parameters: the base pipe / bank XOR 0x00000031 has bits "
                            "outside the mode's mask 0x00000003 (not implemented; never clamped)"))
        << joined(r.gaps);
    EXPECT_TRUE(has(r.gaps, "xg_xs.dll texture computer copy into a subresource (0x40): a copy of swizzle mode "
                            "0x00000015 or a multisampled layout is not implemented (E_NOTIMPL)"))
        << joined(r.gaps);
    EXPECT_EQ(count_starting(r.gaps, kDiagnosticLinePrefix), 0u) << joined(r.gaps);  // no gap for the setting itself
    EXPECT_FALSE(has(r.gaps, kHostOnlyTitleTexture)) << joined(r.gaps);
    expect_clean_host(r);
}

// The cost of the XOR modes' element-by-element copies: one 1920x1080 RGBA8 render target in 64 KiB R_X detiled under
// an arbitrary valid configuration (beside the same target in the 64 KiB display mode, which copies in runs). A
// measurement: runs only with PZ_CONSOLE_BENCH=1.
//
// BASELINE for a future run-based optimisation (recorded 2026-12-06, the development machine, release build, the XOR
// path one element at a time): 4.119 ms in the 64 KiB R_X XOR mode against 1.043 ms in the 64 KiB display mode (best
// of 5, one 1920x1080 RGBA8 render target). The XOR path is deliberately not optimised yet (owner's decision).
TEST(ConsoleSwizzleDiagnostic, BenchDetileOfA1080pXorRenderTarget) {
    char on[8]{};
    if (GetEnvironmentVariableA("PZ_CONSOLE_BENCH", on, sizeof on) != 1u || on[0] != '1') {
        GTEST_SKIP() << "a measurement: runs with PZ_CONSOLE_BENCH=1";
    }
    const auto layout = [](std::uint32_t mode, bool with_xor) {
        ct::Desc d{.dimension = ct::Dimension::Tex2d, .width = 1920u, .height = 1080u, .depth = 1u, .mips = 1u,
                   .element_bytes = 4u, .block = 1u, .samples = 1u, .swizzle = mode};
        if (with_xor) {
            d.pipes = ct::PipeConfig{.pipes_log2 = kArbitrary.pipes_log2, .packers_log2 = kArbitrary.packers_log2};
            d.pipe_bank_xor = kArbitrary.pipe_bank_xor;
        }
        auto l = ct::Layout::make(d);
        EXPECT_TRUE(l.has_value());
        return std::move(*l);
    };
    const ct::Layout xor_layout = layout(ct::kSw64KBRX, true);
    const ct::Layout display = layout(ct::kSw64KBD, false);
    ASSERT_TRUE(xor_layout.addressable());
    std::vector<std::uint8_t> tiled(std::max(xor_layout.size, display.size));
    for (std::size_t i = 0; i < tiled.size(); ++i) {
        tiled[i] = static_cast<std::uint8_t>(i * 2654435761u >> 13);
    }
    std::vector<std::uint8_t> linear(1920u * 4u * 1080u);
    const auto time = [&](const ct::Layout& l) {
        double best = 1e30;
        for (int i = 0; i < 5; ++i) {
            const auto start = std::chrono::steady_clock::now();
            EXPECT_TRUE(l.detile(tiled, 0u, 0u, linear, 1920u * 4u, 0u).has_value());
            best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        }
        return best;
    };
    const double xor_ms = time(xor_layout);
    const double display_ms = time(display);
    std::printf("detile of one 1920x1080 RGBA8 render target (best of 5): 64 KiB R_X under arbitrary diagnostic "
                "parameters %.3f ms; 64 KiB display mode (runs) %.3f ms\n",
                xor_ms, display_ms);
}

}  // namespace
