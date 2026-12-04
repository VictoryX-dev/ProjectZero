// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <filesystem>

#include "pz/graphics/advanced_graphics.hpp"
#include "pz/graphics/differential_validator.hpp"
#include "pz/graphics/dxil_ingestion.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/raytracing.hpp"

namespace {

TEST(M10DifferentialDxrMeshTest, AllFourPassesPassZeroFallbacksUnderStrictExactOnly) {
    pz::graphics::GraphicsRuntimeConfig gcfg{};
    gcfg.device.enable_debug_layer = true;
    auto rt_res = pz::graphics::GraphicsRuntime::create(gcfg);
    ASSERT_TRUE(rt_res.has_value());
    auto& rt = **rt_res;

    auto cache = *pz::graphics::PipelineCache::create(rt.device(), rt.retirement(), 2);
    auto rt_mgr = *pz::graphics::RaytracingManager::create(
        rt.device(), rt.gpu_memory(), rt.retirement(), rt.timelines());
    auto adv_mgr = *pz::graphics::AdvancedGraphicsManager::create(
        rt.device(), *cache, rt.gpu_memory(), rt.retirement());
    auto ingestor = *pz::graphics::ExternalDxilIngestor::create_with_options(
        &rt.device(), {.allow_m10_raytracing_and_mesh = true});

    const auto shader_dir = (std::filesystem::path(PZ_EXTERNAL_ASSETS_DIR) / "shaders").string();
    const auto report = pz::graphics::DifferentialRenderValidator::run_m10_dxr_and_advanced_suite(
        rt, *rt_mgr, *adv_mgr, *ingestor, shader_dir, 256u, 256u, true);
    ASSERT_TRUE(report.has_value()) << report.error().message;
    EXPECT_TRUE(report->all_passed);
    EXPECT_EQ(report->total_fallback_substitutions, 0u);
    ASSERT_GE(report->passes.size(), 4u);
    for (const auto& p : report->passes) {
        EXPECT_TRUE(p.passed) << "Pass failed: " << p.pass_name;
    }
    EXPECT_FALSE(report->guest_rgba_image.empty());
    EXPECT_FALSE(report->native_rgba_image.empty());
    for (const auto& msg : rt.device().drain_info_queue_messages()) {
        std::cerr << "[InfoQueue M10Diff] " << msg << "\n";
    }
    EXPECT_EQ(rt.device().info_queue_error_count(), 0u);
}

}  // namespace
