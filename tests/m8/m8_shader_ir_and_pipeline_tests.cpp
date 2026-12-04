// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/error.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/shader_translation.hpp"

namespace pz::m8::tests {
namespace {

[[nodiscard]] graphics::GuestShaderIrModule make_test_vs() {
    graphics::GuestShaderIrModule vs{};
    vs.stage = graphics::GuestShaderStage::Vertex;
    vs.entry_name = "main";
    vs.num_temps = 8;
    vs.inputs = {
        {graphics::IrSemantic::Position, 0, graphics::IrValueType::Float4, graphics::IrInterpolationMode::Linear},
        {graphics::IrSemantic::TexCoord, 0, graphics::IrValueType::Float4, graphics::IrInterpolationMode::Linear},
    };
    vs.outputs = {
        {graphics::IrSemantic::SvPosition, 0, graphics::IrValueType::Float4, graphics::IrInterpolationMode::Linear},
        {graphics::IrSemantic::TexCoord, 0, graphics::IrValueType::Float4, graphics::IrInterpolationMode::Linear},
    };
    vs.resources = {
        {graphics::IrResourceKind::ConstantBuffer, 0, 0, 4},
    };
    vs.instructions = {
        {graphics::IrOpcode::LoadCbvVec4, graphics::IrOperand::temp(0), 0x0Fu,
         {{graphics::IrOperand::resource(0), graphics::IrOperand::imm_u4(0), graphics::IrOperand{}}}, 0},
        {graphics::IrOpcode::Add, graphics::IrOperand::output(0), 0x0Fu,
         {{graphics::IrOperand::input(0), graphics::IrOperand::temp(0), graphics::IrOperand{}}}, 0},
        {graphics::IrOpcode::Mov, graphics::IrOperand::output(1), 0x0Fu,
         {{graphics::IrOperand::input(1), graphics::IrOperand{}, graphics::IrOperand{}}}, 0},
        {graphics::IrOpcode::Return, graphics::IrOperand{}, 0x0Fu,
         {{graphics::IrOperand{}, graphics::IrOperand{}, graphics::IrOperand{}}}, 0},
    };
    return vs;
}

[[nodiscard]] graphics::GuestShaderIrModule make_test_ps() {
    graphics::GuestShaderIrModule ps{};
    ps.stage = graphics::GuestShaderStage::Pixel;
    ps.entry_name = "main";
    ps.num_temps = 8;
    ps.inputs = {
        {graphics::IrSemantic::SvPosition, 0, graphics::IrValueType::Float4, graphics::IrInterpolationMode::Linear},
        {graphics::IrSemantic::TexCoord, 0, graphics::IrValueType::Float4, graphics::IrInterpolationMode::Linear},
    };
    ps.outputs = {
        {graphics::IrSemantic::SvTarget, 0, graphics::IrValueType::Float4, graphics::IrInterpolationMode::Linear},
    };
    ps.resources = {
        {graphics::IrResourceKind::Texture2D, 0, 0, 1},
        {graphics::IrResourceKind::Sampler, 0, 0, 1},
    };
    ps.instructions = {
        {graphics::IrOpcode::SampleTex2D, graphics::IrOperand::temp(0), 0x0Fu,
         {{graphics::IrOperand::resource(0), graphics::IrOperand::input(1), graphics::IrOperand{}}}, 1},
        {graphics::IrOpcode::Saturate, graphics::IrOperand::output(0), 0x0Fu,
         {{graphics::IrOperand::temp(0), graphics::IrOperand{}, graphics::IrOperand{}}}, 0},
        {graphics::IrOpcode::Return, graphics::IrOperand{}, 0x0Fu,
         {{graphics::IrOperand{}, graphics::IrOperand{}, graphics::IrOperand{}}}, 0},
    };
    return ps;
}

[[nodiscard]] graphics::GuestShaderIrModule make_test_cs() {
    graphics::GuestShaderIrModule cs{};
    cs.stage = graphics::GuestShaderStage::Compute;
    cs.entry_name = "main";
    cs.num_temps = 8;
    cs.compute_threads_x = 64;
    cs.compute_threads_y = 1;
    cs.compute_threads_z = 1;
    cs.inputs = {
        {graphics::IrSemantic::SvDispatchThreadId, 0, graphics::IrValueType::Uint4, graphics::IrInterpolationMode::NoInterpolation},
    };
    cs.resources = {
        {graphics::IrResourceKind::RWByteAddressBuffer, 0, 0, 1},
    };
    cs.instructions = {
        {graphics::IrOpcode::AtomicAddU32, graphics::IrOperand::temp(0), 0x01u,
         {{graphics::IrOperand::resource(0), graphics::IrOperand::imm_u4(0), graphics::IrOperand::imm_u4(1)}}, 0},
        {graphics::IrOpcode::GroupBarrierWithSync, graphics::IrOperand{}, 0x0Fu,
         {{graphics::IrOperand{}, graphics::IrOperand{}, graphics::IrOperand{}}}, 0},
        {graphics::IrOpcode::Return, graphics::IrOperand{}, 0x0Fu,
         {{graphics::IrOperand{}, graphics::IrOperand{}, graphics::IrOperand{}}}, 0},
    };
    return cs;
}

TEST(M8ShaderIrAndPipelineTest, PzshSerializeRoundtripVerifyAndInProcessDxilCompile) {
    auto translator_res = graphics::ShaderTranslator::create();
    ASSERT_TRUE(translator_res.has_value()) << translator_res.error().message;
    auto translator = std::move(*translator_res);
    ASSERT_TRUE(translator->is_dxc_loaded());

    const auto vs = make_test_vs();
    const auto ps = make_test_ps();
    const auto cs = make_test_cs();

    // PZSH binary round-trip + CRC corruption detection
    const auto vs_bin = graphics::GuestShaderIrModule::serialize(vs);
    ASSERT_TRUE(vs_bin.has_value()) << vs_bin.error().message;
    ASSERT_GE(vs_bin->size(), 16u);
    EXPECT_EQ(std::memcmp(vs_bin->data(), graphics::kPzshMagic, 4), 0);

    const auto vs_decoded = graphics::GuestShaderIrModule::deserialize(*vs_bin);
    ASSERT_TRUE(vs_decoded.has_value()) << vs_decoded.error().message;
    EXPECT_EQ(vs_decoded->stage, graphics::GuestShaderStage::Vertex);
    EXPECT_EQ(vs_decoded->instructions.size(), vs.instructions.size());

    auto corrupted = *vs_bin;
    corrupted.back() ^= std::byte{0xFF};
    EXPECT_FALSE(graphics::GuestShaderIrModule::deserialize(corrupted).has_value());

    // Live in-process DXIL translation + 128-bit cache hit check
    const auto vs_art1 = translator->translate_pzsh_binary(*vs_bin);
    ASSERT_TRUE(vs_art1.has_value()) << vs_art1.error().message;
    EXPECT_FALSE(vs_art1->cache_hit);
    ASSERT_GE(vs_art1->dxil_bytes.size(), 32u);
    EXPECT_EQ(std::memcmp(vs_art1->dxil_bytes.data(), "DXBC", 4), 0);

    const auto vs_art2 = translator->translate_module(vs);
    ASSERT_TRUE(vs_art2.has_value()) << vs_art2.error().message;
    EXPECT_TRUE(vs_art2->cache_hit);
    EXPECT_EQ(vs_art1->dxil_bytes.size(), vs_art2->dxil_bytes.size());

    const auto ps_art = translator->translate_module(ps);
    ASSERT_TRUE(ps_art.has_value()) << ps_art.error().message;
    const auto cs_art = translator->translate_module(cs);
    ASSERT_TRUE(cs_art.has_value()) << cs_art.error().message;

    // Pipeline reconstruction
    graphics::GuestRenderStateDesc rstate{};
    rstate.num_render_targets = 1;
    rstate.rtv_formats[0] = 28u;
    rstate.depth_enable = true;
    rstate.depth_func = graphics::CompareFunc::GreaterEqual;  // Reversed-Z
    rstate.dsv_format = 40u;
    const auto gfx_rec = graphics::PipelineReconstructor::reconstruct_graphics(*vs_art1, *ps_art, rstate);
    ASSERT_TRUE(gfx_rec.has_value()) << gfx_rec.error().message;
    EXPECT_EQ(gfx_rec->pipeline_desc.depth_func, graphics::CompareFunc::GreaterEqual);

    const auto cmp_rec = graphics::PipelineReconstructor::reconstruct_compute(*cs_art, "m8_test_cs");
    ASSERT_TRUE(cmp_rec.has_value()) << cmp_rec.error().message;

    // Compile reconstructed PSOs into a real D3D12 PipelineCache with StrictExactOnly
    auto rt_res = graphics::GraphicsRuntime::create({});
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto rt = std::move(*rt_res);
    auto cache = *graphics::PipelineCache::create(rt->device(), rt->retirement(), 1);
    cache->set_fallback_policy(graphics::PipelineFallbackPolicy::StrictExactOnly);

    const auto rs = *cache->create_root_signature(gfx_rec->root_signature_desc);
    auto pso_desc = gfx_rec->pipeline_desc;
    pso_desc.root_signature = rs;
    const auto pso = cache->get_or_create_graphics(pso_desc);
    ASSERT_TRUE(pso.has_value()) << pso.error().message;
    EXPECT_NE(cache->native_pipeline(*pso), nullptr);

    const auto crs = *cache->create_root_signature(cmp_rec->root_signature_desc);
    auto cpso_desc = cmp_rec->pipeline_desc;
    cpso_desc.root_signature = crs;
    const auto cpso = cache->get_or_create_compute(cpso_desc);
    ASSERT_TRUE(cpso.has_value()) << cpso.error().message;

    EXPECT_TRUE(cache->retire_pipeline(*pso).has_value());
    EXPECT_TRUE(cache->retire_pipeline(*cpso).has_value());
    EXPECT_TRUE(cache->retire_root_signature(rs).has_value());
    EXPECT_TRUE(cache->retire_root_signature(crs).has_value());
    cache->shutdown();
    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

TEST(M8ShaderIrAndPipelineTest, UnsupportedStagesOpcodesAndStrictFallbackRejectedWithDiagnostics) {
    auto& diag = core::CompatibilityDiagnostics::instance();
    diag.clear();

    auto translator_res = graphics::ShaderTranslator::create();
    ASSERT_TRUE(translator_res.has_value()) << translator_res.error().message;
    auto translator = std::move(*translator_res);

    // Unsupported shader stages
    for (const auto stage : {
             graphics::GuestShaderStage::Geometry,
             graphics::GuestShaderStage::Hull,
             graphics::GuestShaderStage::Domain,
             graphics::GuestShaderStage::Mesh,
             graphics::GuestShaderStage::Raytracing,
         }) {
        graphics::GuestShaderIrModule bad = make_test_vs();
        bad.stage = stage;
        const auto res = translator->translate_module(bad);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().category, core::ErrorCategory::UnsupportedFeature);
    }

    // Unsupported opcodes (>= 0xFF00)
    for (const auto op : {
             graphics::IrOpcode::WaveMatrixMultiplyUnsupported,
             graphics::IrOpcode::RayQueryInlineUnsupported,
             graphics::IrOpcode::QuadReadAcrossUnsupported,
         }) {
        graphics::GuestShaderIrModule bad = make_test_cs();
        bad.instructions.insert(bad.instructions.begin(),
            graphics::IrInstruction{op, graphics::IrOperand{}, 0x0Fu,
                {{graphics::IrOperand{}, graphics::IrOperand{}, graphics::IrOperand{}}}, 0});
        const auto res = translator->translate_module(bad);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().category, core::ErrorCategory::UnsupportedFeature);
    }

    EXPECT_GE(diag.category_count(core::DiagnosticCategory::UnsupportedShaderConstruct), 8u);

    // VS->PS signature mismatch rejected by PipelineReconstructor
    auto vs_no_uv = make_test_vs();
    vs_no_uv.outputs.pop_back();
    vs_no_uv.instructions.erase(vs_no_uv.instructions.begin() + 2);
    const auto vs_art = *translator->translate_module(vs_no_uv);
    const auto ps_art = *translator->translate_module(make_test_ps());
    const auto mismatch = graphics::PipelineReconstructor::reconstruct_graphics(
        vs_art, ps_art, graphics::GuestRenderStateDesc{});
    EXPECT_FALSE(mismatch.has_value());

    // StrictExactOnly forbids fallback PSO substitutions; DiagnosticLoadingFallback logs diagnostic
    auto rt = *graphics::GraphicsRuntime::create({});
    auto cache = *graphics::PipelineCache::create(rt->device(), rt->retirement(), 1);
    cache->set_fallback_policy(graphics::PipelineFallbackPolicy::StrictExactOnly);
    EXPECT_FALSE(cache->request_fallback_substitution("strict_test").has_value());
    EXPECT_EQ(cache->metrics().fallback_substitutions, 0u);

    cache->set_fallback_policy(graphics::PipelineFallbackPolicy::DiagnosticLoadingFallback);
    EXPECT_TRUE(cache->request_fallback_substitution("diag_test").has_value());
    EXPECT_EQ(cache->metrics().fallback_substitutions, 1u);
    EXPECT_GE(diag.category_count(core::DiagnosticCategory::DiagnosticPipelineFallbackUsed), 1u);

    cache->shutdown();
    ASSERT_TRUE(rt->shutdown().has_value());
}

}  // namespace
}  // namespace pz::m8::tests
