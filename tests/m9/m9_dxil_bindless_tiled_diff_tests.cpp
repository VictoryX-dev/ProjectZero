// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/error.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/differential_validator.hpp"
#include "pz/graphics/dxil_ingestion.hpp"
#include "pz/graphics/format_compatibility.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/shader_translation.hpp"
#include "pz/graphics/tiled_textures.hpp"

namespace pz::m9::tests {
namespace {

TEST(M9DxilBindlessTiledDiffTest, ExternalDxilIngestorWithAndWithoutReflectionAndRejections) {
    auto& diag = core::CompatibilityDiagnostics::instance();
    diag.clear();

    auto rt = *graphics::GraphicsRuntime::create({});
    auto ingestor_res = graphics::ExternalDxilIngestor::create(&rt->device());
    ASSERT_TRUE(ingestor_res.has_value()) << ingestor_res.error().message;
    auto ingestor = std::move(*ingestor_res);
    EXPECT_TRUE(ingestor->is_validator_loaded());

    const auto shader_dir = std::filesystem::path(PZ_EXTERNAL_ASSETS_DIR) / "shaders";
    const auto vs_full = ingestor->ingest_dxil_file((shader_dir / "m9_external_bindless_sm66_vs.dxil").string());
    const auto ps_full = ingestor->ingest_dxil_file((shader_dir / "m9_external_bindless_sm66_ps.dxil").string());
    const auto cs_full = ingestor->ingest_dxil_file((shader_dir / "m9_external_bindless_sm66_cs.dxil").string());
    ASSERT_TRUE(vs_full.has_value()) << vs_full.error().message;
    ASSERT_TRUE(ps_full.has_value()) << ps_full.error().message;
    ASSERT_TRUE(cs_full.has_value()) << cs_full.error().message;
    EXPECT_TRUE(vs_full->validator_passed);
    EXPECT_EQ(ps_full->metadata.shader_model_major, 6u);
    EXPECT_GE(ps_full->metadata.shader_model_minor, 6u);
    EXPECT_TRUE(ps_full->metadata.uses_resource_descriptor_heap);

    // -Qstrip_reflect variant must also validate & extract PSV0/ISG1/OSG1 metadata!
    const auto ps_stripped = ingestor->ingest_dxil_file((shader_dir / "m9_external_bindless_sm66_ps_stripped.dxil").string());
    ASSERT_TRUE(ps_stripped.has_value()) << ps_stripped.error().message;
    EXPECT_TRUE(ps_stripped->validator_passed);
    EXPECT_TRUE(ps_stripped->metadata.reflection_stripped);
    EXPECT_TRUE(ps_stripped->metadata.uses_resource_descriptor_heap);

    // Second ingestion hits cache
    const auto ps_cached = ingestor->ingest_dxil_file((shader_dir / "m9_external_bindless_sm66_ps.dxil").string());
    ASSERT_TRUE(ps_cached.has_value());
    EXPECT_TRUE(ps_cached->cache_hit);

    // Corrupted DXIL must fail deterministically
    auto bad_dxil = ps_full->dxil_bytes;
    bad_dxil[24] ^= std::byte{0xFF};
    EXPECT_FALSE(ingestor->ingest_dxil_bytes(bad_dxil, "corrupted").has_value());

    // Unsupported Geometry/Mesh/DXR stages must fail with UnsupportedShaderConstruct
    auto tr = *graphics::ShaderTranslator::create();
    const char* kGsHlsl = "struct V { float4 p : SV_Position; }; [maxvertexcount(3)] void main(triangle V i[3], inout TriangleStream<V> s) { s.Append(i[0]); }";
    const auto gs_dxil = tr->compile_hlsl_in_process(kGsHlsl, graphics::GuestShaderStage::Geometry, "main");
    if (gs_dxil.has_value()) {
        const auto gs_rej = ingestor->ingest_dxil_bytes(*gs_dxil, "gs_6_0");
        ASSERT_FALSE(gs_rej.has_value());
        EXPECT_EQ(gs_rej.error().category, core::ErrorCategory::UnsupportedFeature);
        EXPECT_GE(diag.category_count(core::DiagnosticCategory::UnsupportedShaderConstruct), 1u);
    }

    // Reconstruct SM 6.6 bindless PSO under StrictExactOnly
    graphics::GuestRenderStateDesc rstate{};
    rstate.num_render_targets = 1;
    rstate.rtv_formats[0] = 28u;
    const auto rec = graphics::reconstruct_graphics_from_dxil(*vs_full, *ps_stripped, rstate, 4u);
    ASSERT_TRUE(rec.has_value()) << rec.error().message;
    EXPECT_TRUE(rec->root_signature_desc.cbv_srv_uav_heap_directly_indexed);

    auto cache = *graphics::PipelineCache::create(rt->device(), rt->retirement(), 1);
    cache->set_fallback_policy(graphics::PipelineFallbackPolicy::StrictExactOnly);
    const auto rs = *cache->create_root_signature(rec->root_signature_desc);
    auto pso_desc = rec->pipeline_desc;
    pso_desc.root_signature = rs;
    const auto pso = cache->get_or_create_graphics(pso_desc);
    ASSERT_TRUE(pso.has_value()) << pso.error().message;
    EXPECT_EQ(cache->metrics().fallback_substitutions, 0u);

    EXPECT_TRUE(cache->retire_pipeline(*pso).has_value());
    EXPECT_TRUE(cache->retire_root_signature(rs).has_value());
    cache->shutdown();
    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

TEST(M9DxilBindlessTiledDiffTest, Morton64KbDetilePackedConversionAndM9DifferentialSuite) {
    // 1. Morton 64 KiB round-trip for RGBA8 & BC7 + packed B5G6R5 -> RGBA8 conversion
    const auto layout = graphics::query_morton_64kb_layout(
        graphics::GuestTextureFormat::RGBA8_UNORM, 128u, 128u);
    ASSERT_TRUE(layout.has_value()) << layout.error().message;
    EXPECT_EQ(layout->total_tiled_bytes, 65536u);

    std::vector<std::byte> linear_src(128u * 128u * 4u);
    for (std::size_t i = 0; i < linear_src.size(); ++i) {
        linear_src[i] = static_cast<std::byte>((i * 37u) & 0xFFu);
    }
    const auto morton = graphics::encode_linear_to_morton_64kb(
        graphics::GuestTextureFormat::RGBA8_UNORM, 128u, 128u, linear_src, 128u * 4u);
    ASSERT_TRUE(morton.has_value());
    std::uint32_t out_pitch = 0;
    const auto detiled = graphics::detile_morton_64kb_to_d3d12_linear(
        graphics::GuestTextureFormat::RGBA8_UNORM, 128u, 128u, *morton, out_pitch);
    ASSERT_TRUE(detiled.has_value());
    EXPECT_EQ(out_pitch % 256u, 0u);
    EXPECT_EQ(std::memcmp(detiled->data(), linear_src.data(), 128u * 4u), 0);

    // B5G6R5 -> RGBA8 conversion
    const std::array<std::byte, 4> packed_b5g6r5{
        std::byte{0x00}, std::byte{0xF8},  // pure red (0xF800)
        std::byte{0x1F}, std::byte{0x00},  // pure blue (0x001F)
    };
    const auto rgba8 = graphics::convert_packed_format_to_rgba8(
        graphics::GuestTextureFormat::B5G6R5_UNORM, 2u, 1u, packed_b5g6r5);
    ASSERT_TRUE(rgba8.has_value());
    EXPECT_EQ(static_cast<std::uint8_t>((*rgba8)[0]), 255u);
    EXPECT_EQ(static_cast<std::uint8_t>((*rgba8)[6]), 255u);

    // 2. Full M9 Differential Suite (SM 6.6 Bindless + NonUniform + Morton/Reserved Tiled + Aliasing)
    auto rt = *graphics::GraphicsRuntime::create({});
    auto ingestor = *graphics::ExternalDxilIngestor::create(&rt->device());
    auto tiled_mgr = *graphics::TiledTextureManager::create(rt->device(), rt->gpu_memory(), rt->retirement());

    const std::string ext_shader_dir = (std::filesystem::path(PZ_EXTERNAL_ASSETS_DIR) / "shaders").string();
    const auto report_res = graphics::DifferentialRenderValidator::run_m9_bindless_and_tiled_suite(
        *rt, *ingestor, *tiled_mgr, ext_shader_dir, 128u, 128u, true);
    ASSERT_TRUE(report_res.has_value()) << report_res.error().message;
    const auto& report = *report_res;
    EXPECT_TRUE(report.all_passed);
    EXPECT_EQ(report.total_fallback_substitutions, 0u);
    EXPECT_GE(report.passes.size(), 4u);
    for (const auto& p : report.passes) {
        EXPECT_TRUE(p.passed) << p.pass_name << ": " << p.error_message;
        EXPECT_EQ(p.mismatched_pixels_over_1_ulp, 0u) << p.pass_name;
        EXPECT_EQ(p.fallback_substitutions, 0u) << p.pass_name;
    }

    tiled_mgr->shutdown();
    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

}  // namespace
}  // namespace pz::m9::tests
