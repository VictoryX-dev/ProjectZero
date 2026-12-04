// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>

#include "pz/app/external_app_harness.hpp"
#include "pz/core/compatibility_diagnostics.hpp"

namespace pz::m9::tests {
namespace {

TEST(M9FullBudgetAnd8StageGateTest, EightStageUntailoredExternalAppPassesZeroFallbacks) {
    core::CompatibilityDiagnostics::instance().clear();

    const auto scratch = std::filesystem::temp_directory_path() / "pz_m9_8stage_gate_test";
    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
    std::filesystem::create_directories(scratch, ec);

    app::ExternalAppHarnessConfig cfg{};
    cfg.payload_dir = PZ_PAYLOAD_DIR;
    cfg.external_assets_dir = PZ_EXTERNAL_ASSETS_DIR;
    cfg.save_root = scratch / "saves";
    cfg.memory_profile = memory::ConsoleMemoryProfile::SeriesX_13_5GB;
    cfg.width = 640u;
    cfg.height = 360u;
    cfg.memory_target_mib = 512ULL;
    cfg.residency_cap_mib = 256ULL;
    cfg.loop_frames = 32ULL;
    cfg.enable_debug_layer = false;

    const auto res = app::ExternalAppCompatibilityHarness::run(cfg);
    ASSERT_TRUE(res.has_value()) << res.error().message;
    const auto& s = *res;

    EXPECT_TRUE(s.all_eight_gates_passed);
    for (std::size_t i = 0; i < 8; ++i) {
        EXPECT_TRUE(s.gates[i].passed)
            << "Stage " << (i + 1) << " (" << s.gates[i].name << "): " << s.gates[i].detail;
    }
    EXPECT_EQ(s.bridge_magic, 0x45585439u);
    EXPECT_EQ(s.fallback_pso_substitutions, 0u);
    EXPECT_EQ(s.d3d12_info_queue_errors, 0u);
    EXPECT_EQ(s.device_lost_count, 0u);
    EXPECT_GT(s.first_frame_non_black_pixels, 0u);
    EXPECT_GE(s.save_commits, 1u);
    EXPECT_GE(s.save_verifications, 1u);
    EXPECT_GE(s.audio_quanta_mixed, 1u);
    EXPECT_EQ(s.audio_underruns, 0u);
    EXPECT_GE(s.total_frames, 32u);
    EXPECT_GT(s.memory_footprint.committed_bytes, 0u);
    EXPECT_GT(s.memory_footprint.actively_accessed_bytes, 0u);
    EXPECT_GT(s.residency_overhead.actual_dxgi_local_usage_bytes, 0u);

    std::filesystem::remove_all(scratch, ec);
}

}  // namespace
}  // namespace pz::m9::tests
