// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <d3d12.h>

#include <filesystem>
#include <fstream>
#include <vector>

#include "pz/graphics/advanced_graphics.hpp"
#include "pz/graphics/dxil_ingestion.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/pipeline_cache.hpp"

namespace {

std::vector<std::byte> read_dxil(const char* name) {
    const auto p = std::filesystem::path(PZ_EXTERNAL_ASSETS_DIR) / "shaders" / name;
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return {};
    const auto sz = ifs.tellg();
    std::vector<std::byte> out(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    ifs.read(reinterpret_cast<char*>(out.data()), sz);
    return out;
}

TEST(M10MeshVrsFeedbackBarriersTest, MeshPipelineVrsEnhancedBarriersAndSamplerFeedbackGate) {
    pz::graphics::GraphicsRuntimeConfig gcfg{};
    gcfg.device.enable_debug_layer = true;
    auto rt_res = pz::graphics::GraphicsRuntime::create(gcfg);
    ASSERT_TRUE(rt_res.has_value());
    auto& rt = **rt_res;

    auto cache = *pz::graphics::PipelineCache::create(rt.device(), rt.retirement(), 2);
    auto adv_res = pz::graphics::AdvancedGraphicsManager::create(
        rt.device(), *cache, rt.gpu_memory(), rt.retirement());
    ASSERT_TRUE(adv_res.has_value());
    auto& adv = **adv_res;

    const auto& caps = adv.capabilities();
    EXPECT_GE(caps.mesh_shader_tier, 10u);
    EXPECT_GE(caps.variable_shading_rate_tier, 1u);
    EXPECT_TRUE(caps.enhanced_barriers_supported);

    // DispatchMesh bounds validation
    EXPECT_TRUE(adv.validate_dispatch_mesh_args(4u, 4u, 1u).has_value());
    EXPECT_FALSE(adv.validate_dispatch_mesh_args(65536u, 1u, 1u).has_value());
    EXPECT_FALSE(adv.validate_dispatch_mesh_args(4096u, 4096u, 1u).has_value());

    const auto as_dxil = read_dxil("m10_meshlet_cull_as.dxil");
    const auto ms_dxil = read_dxil("m10_meshlet_cull_ms.dxil");
    const auto ps_dxil = read_dxil("m10_meshlet_cull_ps.dxil");
    ASSERT_FALSE(as_dxil.empty());
    ASSERT_FALSE(ms_dxil.empty());
    ASSERT_FALSE(ps_dxil.empty());

    // Verify ExternalDxilIngestor opt-in for M10 stages vs legacy rejection
    auto ingestor_m9 = *pz::graphics::ExternalDxilIngestor::create(&rt.device());
    EXPECT_FALSE(ingestor_m9->ingest_dxil_bytes(ms_dxil, "m10_ms_rejected").has_value());

    auto ingestor_m10 = *pz::graphics::ExternalDxilIngestor::create_with_options(
        &rt.device(), {.allow_m10_raytracing_and_mesh = true});
    EXPECT_TRUE(ingestor_m10->ingest_dxil_bytes(as_dxil, "m10_as_accepted").has_value());
    EXPECT_TRUE(ingestor_m10->ingest_dxil_bytes(ms_dxil, "m10_ms_accepted").has_value());

    pz::graphics::RootSignatureDesc rs_desc{};
    rs_desc.params = {
        {pz::graphics::RootParamKind::Constants32Bit, 0u, 0u, 4u},
    };
    rs_desc.allow_input_assembler = false;
    const auto rs = *cache->create_root_signature(rs_desc);

    const auto mesh_pso = adv.create_mesh_pipeline({
        .root_signature = rs,
        .as_dxil = as_dxil,
        .ms_dxil = ms_dxil,
        .ps_dxil = ps_dxil,
        .rtv_formats = {28u, 0, 0, 0, 0, 0, 0, 0},
        .num_render_targets = 1u,
        .debug_name = "m10_test_mesh_pso",
    });
    ASSERT_TRUE(mesh_pso.has_value());

    const auto rt_tex = *rt.gpu_memory().create_texture_2d({
        .width = 256u, .height = 256u, .dxgi_format = 28u,
        .allow_render_target = true, .use_placed_suballocation = false});
    const auto rtv = *rt.descriptors().allocate_cpu_descriptor(pz::graphics::DescriptorHeapKind::Rtv);
    ASSERT_TRUE(rt.descriptors().create_rtv(rtv, rt.gpu_memory().native_resource(rt_tex), nullptr).has_value());

    {
        auto prep = *rt.command_pool().acquire_context(pz::graphics::GpuQueueType::Direct);
        prep.recorder().transition_resource(rt.gpu_memory().native_resource(rt_tex),
            pz::graphics::GpuResourceState::RenderTarget, pz::graphics::GpuResourceState::Common);
        prep.recorder().flush_barriers();
        const auto ptkt = *rt.command_pool().submit_and_recycle(std::move(prep), rt.direct_queue());
        (void)rt.direct_queue().wait_for_epoch_cpu(ptkt.epoch);
    }
    {
        auto cmd = *rt.command_pool().acquire_context(pz::graphics::GpuQueueType::Direct);
        auto& rec = cmd.recorder();
        D3D12_TEXTURE_BARRIER tb_to_rt{};
        tb_to_rt.SyncBefore = D3D12_BARRIER_SYNC_NONE;
        tb_to_rt.SyncAfter = D3D12_BARRIER_SYNC_RENDER_TARGET;
        tb_to_rt.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
        tb_to_rt.AccessAfter = D3D12_BARRIER_ACCESS_RENDER_TARGET;
        tb_to_rt.LayoutBefore = D3D12_BARRIER_LAYOUT_COMMON;
        tb_to_rt.LayoutAfter = D3D12_BARRIER_LAYOUT_RENDER_TARGET;
        tb_to_rt.pResource = rt.gpu_memory().native_resource(rt_tex);
        tb_to_rt.Subresources = {0xFFFFFFFFu, 0u, 0u, 0u, 0u, 0u};
        rec.enhanced_texture_barrier(tb_to_rt);

        const auto rtv_d3d = *rt.descriptors().resolve_cpu_handle(rtv);
        const float clr[4]{0.02f, 0.04f, 0.08f, 1.0f};
        rec.set_render_targets({&rtv_d3d, 1}, nullptr);
        rec.clear_render_target(rtv_d3d, clr);
        rec.set_viewport_and_scissor({0.0f, 0.0f, 256.0f, 256.0f, 0.0f, 1.0f}, {0, 0, 256, 256});
        rec.set_shading_rate(D3D12_SHADING_RATE_2X2, nullptr);

        struct { std::uint32_t gx, gy; float rad, phase; } cb{4u, 4u, 0.9f, 0.0f};
        rec.set_graphics_pipeline(adv.native_mesh_root_signature(*mesh_pso), adv.native_mesh_pipeline(*mesh_pso));
        rec.set_graphics_root_32bit_constants(0, 4, &cb);
        rec.dispatch_mesh(2u, 1u, 1u);

        D3D12_TEXTURE_BARRIER tb_to_srv{};
        tb_to_srv.SyncBefore = D3D12_BARRIER_SYNC_RENDER_TARGET;
        tb_to_srv.SyncAfter = D3D12_BARRIER_SYNC_PIXEL_SHADING;
        tb_to_srv.AccessBefore = D3D12_BARRIER_ACCESS_RENDER_TARGET;
        tb_to_srv.AccessAfter = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
        tb_to_srv.LayoutBefore = D3D12_BARRIER_LAYOUT_RENDER_TARGET;
        tb_to_srv.LayoutAfter = D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;
        tb_to_srv.pResource = rt.gpu_memory().native_resource(rt_tex);
        tb_to_srv.Subresources = {0xFFFFFFFFu, 0u, 0u, 0u, 0u, 0u};
        rec.enhanced_texture_barrier(tb_to_srv);

        D3D12_TEXTURE_BARRIER tb_back{};
        tb_back.SyncBefore = D3D12_BARRIER_SYNC_PIXEL_SHADING;
        tb_back.SyncAfter = D3D12_BARRIER_SYNC_RENDER_TARGET;
        tb_back.AccessBefore = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
        tb_back.AccessAfter = D3D12_BARRIER_ACCESS_RENDER_TARGET;
        tb_back.LayoutBefore = D3D12_BARRIER_LAYOUT_SHADER_RESOURCE;
        tb_back.LayoutAfter = D3D12_BARRIER_LAYOUT_RENDER_TARGET;
        tb_back.pResource = rt.gpu_memory().native_resource(rt_tex);
        tb_back.Subresources = {0xFFFFFFFFu, 0u, 0u, 0u, 0u, 0u};
        rec.enhanced_texture_barrier(tb_back);
        const auto tkt = *rt.command_pool().submit_and_recycle(std::move(cmd), rt.direct_queue());
        (void)rt.direct_queue().wait_for_epoch_cpu(tkt.epoch);
    }

    // Capability-gated Sampler Feedback test
    const auto fb_uav = *rt.descriptors().allocate_cpu_descriptor(pz::graphics::DescriptorHeapKind::CbvSrvUav);
    const auto fb_res = adv.create_sampler_feedback_map(
        {.target_width = 256u, .target_height = 256u},
        rt.gpu_memory().native_resource(rt_tex),
        rt.descriptors(), fb_uav);
    if (caps.sampler_feedback_tier >= 90u) {
        ASSERT_TRUE(fb_res.has_value());
        (void)adv.retire_sampler_feedback_map(*fb_res, {});
    } else {
        ASSERT_FALSE(fb_res.has_value());
        EXPECT_EQ(fb_res.error().category, pz::core::ErrorCategory::UnsupportedFeature);
    }

    (void)adv.retire_mesh_pipeline(*mesh_pso, {});
    (void)rt.gpu_memory().retire_resource(rt_tex, {});
    (void)rt.direct_queue().wait_for_idle_cpu();
    (void)rt.retirement().poll();
    for (const auto& msg : rt.device().drain_info_queue_messages()) {
        std::cerr << "[InfoQueue M10Mesh] " << msg << "\n";
    }
    EXPECT_EQ(rt.device().info_queue_error_count(), 0u);
}

}  // namespace
