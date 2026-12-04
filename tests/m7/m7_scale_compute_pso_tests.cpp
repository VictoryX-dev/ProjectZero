// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <thread>
#include <vector>

#include "m7_async_particle_sim_cs.hpp"
#include "m7_heavy_scene_ps.hpp"
#include "m7_heavy_scene_vs.hpp"
#include "pz/core/error.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/guest_command_stream.hpp"
#include "pz/graphics/pipeline_cache.hpp"

namespace pz::m7::tests {
namespace {

[[nodiscard]] graphics::GraphicsRuntimeConfig make_m7_gbv_config() noexcept {
    graphics::GraphicsRuntimeConfig cfg{};
    cfg.device.enable_debug_layer = true;
    cfg.device.enable_gpu_based_validation = true;
    cfg.descriptors.cpu_cbv_srv_uav_capacity = 16384u;
    cfg.descriptors.gpu_cbv_srv_uav_ring_capacity = 16384u;
    return cfg;
}

TEST(M7ScaleComputePsoTest, ParallelLowering2048DrawsAndBatchSubmit) {
    auto rt_res = graphics::GraphicsRuntime::create(make_m7_gbv_config());
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto rt = std::move(*rt_res);

    auto cache_res = graphics::PipelineCache::create(rt->device(), rt->retirement(), 2);
    ASSERT_TRUE(cache_res.has_value());
    auto cache = std::move(*cache_res);

    ASSERT_TRUE(rt->command_pool().prewarm_contexts(graphics::GpuQueueType::Direct, 4).has_value());

    graphics::RootSignatureDesc rs_desc{};
    rs_desc.allow_input_assembler = true;
    rs_desc.params.push_back(graphics::RootParamDesc{
        .kind = graphics::RootParamKind::Cbv,
        .shader_register = 0,
    });
    rs_desc.params.push_back(graphics::RootParamDesc{
        .kind = graphics::RootParamKind::Constants32Bit,
        .shader_register = 1,
        .count = 4,
    });
    rs_desc.params.push_back(graphics::RootParamDesc{
        .kind = graphics::RootParamKind::DescriptorTableSrv,
        .shader_register = 0,
        .count = 1,
    });
    rs_desc.params.push_back(graphics::RootParamDesc{
        .kind = graphics::RootParamKind::DescriptorTableSrv,
        .shader_register = 1,
        .count = 1,
    });
    rs_desc.static_samplers.push_back(graphics::StaticSamplerDesc{.shader_register = 0});
    const auto rs = *cache->create_root_signature(rs_desc);

    graphics::GraphicsPipelineDesc pso_desc{};
    pso_desc.root_signature = rs;
    pso_desc.vs_dxil = std::as_bytes(std::span{kM7HeavySceneVsDxil});
    pso_desc.ps_dxil = std::as_bytes(std::span{kM7HeavyScenePsDxil});
    pso_desc.input_layout = {
        graphics::InputElementDesc{.semantic_name = "POSITION", .dxgi_format = 6u, .aligned_byte_offset = 0u},
        graphics::InputElementDesc{.semantic_name = "NORMAL", .dxgi_format = 6u, .aligned_byte_offset = 12u},
        graphics::InputElementDesc{.semantic_name = "TEXCOORD", .dxgi_format = 16u, .aligned_byte_offset = 24u},
    };
    pso_desc.num_render_targets = 1;
    pso_desc.rtv_formats[0] = 28u;
    pso_desc.cull_mode = 1u;
    const auto pso = *cache->get_or_create_graphics(pso_desc);

    // Allocate 2,048 active placed GPU buffers + 2,048 descriptors to validate scale
    std::vector<graphics::GpuResourceId> scale_bufs;
    std::vector<graphics::CpuDescriptorHandle> scale_descs;
    scale_bufs.reserve(2048);
    scale_descs.reserve(2048);
    for (int i = 0; i < 2048; ++i) {
        auto b = rt->gpu_memory().create_buffer(graphics::GpuBufferDesc{
            .size = core::ByteSize{256},
            .use_placed_suballocation = true,
        });
        ASSERT_TRUE(b.has_value()) << i << ": " << b.error().message;
        scale_bufs.push_back(*b);

        auto d = rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::CbvSrvUav);
        ASSERT_TRUE(d.has_value());
        scale_descs.push_back(*d);
    }
    EXPECT_GE(rt->gpu_memory().active_resource_count(), 2048u);

    // Build 2,048-command GuestCommandStream for parallel lowering
    graphics::GuestCommandStreamBuilder builder;
    const graphics::GuestCmdSetViewportScissor vp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f, 0, 0, 64, 64};
    for (std::uint32_t i = 0; i < 2048u; ++i) {
        builder.append_set_viewport_scissor(vp);
    }

    graphics::GuestCommandValidator validator{};
    const auto validated = *validator.validate_stream(
        builder.data(), graphics::GpuQueueType::Direct, *cache, rt->gpu_memory());
    EXPECT_EQ(validated.commands.size(), 2048u);

    std::vector<graphics::CommandContextLease> leases;
    leases.reserve(4);
    for (int i = 0; i < 4; ++i) {
        auto l = rt->command_pool().acquire_context(graphics::GpuQueueType::Direct);
        ASSERT_TRUE(l.has_value());
        leases.push_back(std::move(*l));
    }

    const std::array<graphics::ParallelStreamSlice, 4> slices{{
        {0u, 512u},
        {512u, 1024u},
        {1024u, 1536u},
        {1536u, 2048u},
    }};
    ASSERT_TRUE(validator.lower_stream_parallel(validated, leases, slices).has_value());

    auto ticket = rt->command_pool().submit_batch_and_recycle(leases, rt->direct_queue());
    ASSERT_TRUE(ticket.has_value()) << ticket.error().message;
    ASSERT_TRUE(rt->direct_queue().wait_for_epoch_cpu(ticket->epoch).has_value());

    for (const auto d : scale_descs) {
        EXPECT_TRUE(rt->descriptors().free_cpu_descriptor(d).has_value());
    }
    for (const auto b : scale_bufs) {
        EXPECT_TRUE(rt->gpu_memory().retire_resource(b, {}).has_value());
    }
    EXPECT_TRUE(cache->retire_pipeline(pso).has_value());
    EXPECT_TRUE(cache->retire_root_signature(rs).has_value());
    cache->shutdown();

    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

TEST(M7ScaleComputePsoTest, AsyncComputeQueueSyncAndAsyncPsoPermutationBurst) {
    auto rt_res = graphics::GraphicsRuntime::create(make_m7_gbv_config());
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto rt = std::move(*rt_res);

    auto cache_res = graphics::PipelineCache::create(rt->device(), rt->retirement(), 2);
    ASSERT_TRUE(cache_res.has_value());
    auto cache = std::move(*cache_res);

    // 1. Async Compute PSO compile + ComputeQueue dispatch + DirectQueue GPU-side wait_for_queue
    graphics::RootSignatureDesc cmp_rs_desc{};
    cmp_rs_desc.allow_input_assembler = false;
    cmp_rs_desc.params.push_back(graphics::RootParamDesc{
        .kind = graphics::RootParamKind::Constants32Bit,
        .shader_register = 0,
        .count = 8,
    });
    cmp_rs_desc.params.push_back(graphics::RootParamDesc{
        .kind = graphics::RootParamKind::DescriptorTableSrv,
        .shader_register = 0,
        .count = 1,
    });
    cmp_rs_desc.params.push_back(graphics::RootParamDesc{
        .kind = graphics::RootParamKind::DescriptorTableUav,
        .shader_register = 0,
        .count = 1,
    });
    const auto cmp_rs = *cache->create_root_signature(cmp_rs_desc);

    graphics::ComputePipelineDesc cmp_desc{};
    cmp_desc.root_signature = cmp_rs;
    cmp_desc.cs_dxil = std::as_bytes(std::span{kM7AsyncParticleSimCsDxil});
    const auto cmp_job = *cache->compile_compute_async(cmp_desc);
    graphics::PipelineHandle cmp_pso{};
    while (cache->poll_async_compile(cmp_job, cmp_pso) == graphics::AsyncCompileStatus::Pending) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_NE(cache->native_pipeline(cmp_pso), nullptr);

    // 2. Async Graphics PSO burst (16 permutations) + fallback substitution tracking
    graphics::RootSignatureDesc gfx_rs_desc{};
    gfx_rs_desc.allow_input_assembler = true;
    gfx_rs_desc.params.push_back(graphics::RootParamDesc{.kind = graphics::RootParamKind::Cbv, .shader_register = 0});
    gfx_rs_desc.params.push_back(graphics::RootParamDesc{.kind = graphics::RootParamKind::Constants32Bit, .shader_register = 1, .count = 4});
    gfx_rs_desc.params.push_back(graphics::RootParamDesc{.kind = graphics::RootParamKind::DescriptorTableSrv, .shader_register = 0, .count = 1});
    gfx_rs_desc.params.push_back(graphics::RootParamDesc{.kind = graphics::RootParamKind::DescriptorTableSrv, .shader_register = 1, .count = 1});
    gfx_rs_desc.static_samplers.push_back(graphics::StaticSamplerDesc{.shader_register = 0});
    const auto gfx_rs = *cache->create_root_signature(gfx_rs_desc);

    std::vector<std::uint64_t> jobs;
    for (int i = 0; i < 16; ++i) {
        graphics::GraphicsPipelineDesc d{};
        d.root_signature = gfx_rs;
        d.vs_dxil = std::as_bytes(std::span{kM7HeavySceneVsDxil});
        d.ps_dxil = std::as_bytes(std::span{kM7HeavyScenePsDxil});
        d.input_layout = {
            graphics::InputElementDesc{.semantic_name = "POSITION", .dxgi_format = 6u, .aligned_byte_offset = 0u},
            graphics::InputElementDesc{.semantic_name = "NORMAL", .dxgi_format = 6u, .aligned_byte_offset = 12u},
            graphics::InputElementDesc{.semantic_name = "TEXCOORD", .dxgi_format = 16u, .aligned_byte_offset = 24u},
        };
        d.num_render_targets = 1;
        d.rtv_formats[0] = 28u;
        d.cull_mode = static_cast<std::uint32_t>(1 + (i % 3));
        d.wireframe = ((i & 1) != 0);
        d.blend_enable = ((i & 2) != 0);
        d.depth_enable = ((i & 4) != 0);
        d.depth_write = ((i & 8) != 0);
        d.dsv_format = d.depth_enable ? 40u : 0u;
        if (i >= 12) {
            d.cull_mode = 1u;
            d.rtv_formats[0] = (i == 12 || i == 13) ? 29u : 28u;
        }
        jobs.push_back(*cache->compile_graphics_async(d));
    }

    std::vector<graphics::PipelineHandle> compiled_psos;
    for (const auto jid : jobs) {
        graphics::PipelineHandle h{};
        while (cache->poll_async_compile(jid, h) == graphics::AsyncCompileStatus::Pending) {
            cache->record_fallback_substitution();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        EXPECT_NE(cache->native_pipeline(h), nullptr);
        compiled_psos.push_back(h);
    }

    // 3. Submit trivial Compute work and GPU-sync DirectQueue onto ComputeQueue without CPU wait
    auto cmp_lease = *rt->command_pool().acquire_context(graphics::GpuQueueType::Compute);
    auto cmp_ticket = *rt->command_pool().submit_and_recycle(std::move(cmp_lease), rt->compute_queue());
    ASSERT_TRUE(rt->direct_queue().wait_for_queue(rt->compute_queue(), cmp_ticket.epoch).has_value());

    auto dir_lease = *rt->command_pool().acquire_context(graphics::GpuQueueType::Direct);
    auto dir_ticket = *rt->command_pool().submit_and_recycle(std::move(dir_lease), rt->direct_queue());
    ASSERT_TRUE(rt->direct_queue().wait_for_epoch_cpu(dir_ticket.epoch).has_value());

    const auto pm = cache->metrics();
    EXPECT_GE(pm.async_jobs_completed, 17u);
    EXPECT_EQ(pm.async_jobs_pending, 0u);
    EXPECT_GT(pm.compile_p50_ns, 0u);
    EXPECT_GE(pm.compile_max_ns, pm.compile_p50_ns);

    for (const auto h : compiled_psos) {
        EXPECT_TRUE(cache->retire_pipeline(h).has_value());
    }
    EXPECT_TRUE(cache->retire_pipeline(cmp_pso).has_value());
    EXPECT_TRUE(cache->retire_root_signature(cmp_rs).has_value());
    EXPECT_TRUE(cache->retire_root_signature(gfx_rs).has_value());
    cache->shutdown();

    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

}  // namespace
}  // namespace pz::m7::tests
