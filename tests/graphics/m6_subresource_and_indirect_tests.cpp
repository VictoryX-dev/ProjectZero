// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/execute_indirect.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/subresource_state.hpp"
#include "scene_cull_indirect_cs.hpp"
#include "scene_mesh_ps.hpp"
#include "scene_mesh_vs.hpp"

namespace pz::graphics::tests {
namespace {

[[nodiscard]] GraphicsRuntimeConfig make_m6_gbv_config() noexcept {
    GraphicsRuntimeConfig cfg{};
    cfg.device.enable_debug_layer = true;
    cfg.device.enable_gpu_based_validation = true;
    return cfg;
}

TEST(M6SubresourceAndIndirectTest, PerMipSubresourceTrackingAndIllegalQueueTransitions) {
    auto rt_res = GraphicsRuntime::create(make_m6_gbv_config());
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto rt = std::move(*rt_res);

    GpuTexture2DDesc tex_desc{};
    tex_desc.width = 64;
    tex_desc.height = 64;
    tex_desc.mip_levels = 4;
    tex_desc.array_size = 1;
    tex_desc.dxgi_format = 28u;  // R8G8B8A8_UNORM

    std::array<SubresourceFootprintInfo, 4> footprints{};
    auto total_res = rt->gpu_memory().query_texture_footprints(tex_desc, footprints);
    ASSERT_TRUE(total_res.has_value()) << total_res.error().message;
    EXPECT_GT(*total_res, 0u);
    for (std::uint32_t m = 0; m < 4; ++m) {
        EXPECT_EQ(footprints[m].offset % 512ULL, 0ULL);
        EXPECT_EQ(footprints[m].row_pitch % 256u, 0u);
    }

    auto tex_res = rt->gpu_memory().create_texture_2d(tex_desc);
    ASSERT_TRUE(tex_res.has_value()) << tex_res.error().message;
    ID3D12Resource* tex_native = rt->gpu_memory().native_resource(*tex_res);
    ASSERT_NE(tex_native, nullptr);

    SubresourceStateTracker tracker{};
    ASSERT_TRUE(tracker.register_resource(tex_native, GpuResourceState::Common, 4, 1, 1).has_value());
    EXPECT_TRUE(tracker.is_uniform(tex_native));

    // Illegal Copy queue transition to RenderTarget / UnorderedAccess must fail!
    EXPECT_FALSE(tracker.require_state(
        tex_native, GpuResourceState::RenderTarget, GpuQueueType::Copy, 0).has_value());
    EXPECT_FALSE(tracker.require_state(
        tex_native, GpuResourceState::UnorderedAccess, GpuQueueType::Copy, 0).has_value());

    // Illegal Compute queue transition to RenderTarget must fail!
    EXPECT_FALSE(tracker.require_state(
        tex_native, GpuResourceState::RenderTarget, GpuQueueType::Compute, 0).has_value());

    // Split mip 0 to CopyDest while mips 1..3 remain Common
    ASSERT_TRUE(tracker.require_state(
        tex_native, GpuResourceState::CopyDest, GpuQueueType::Copy, 0).has_value());
    EXPECT_FALSE(tracker.is_uniform(tex_native));
    EXPECT_EQ(*tracker.query_state(tex_native, 0), GpuResourceState::CopyDest);
    EXPECT_EQ(*tracker.query_state(tex_native, 1), GpuResourceState::Common);

    auto copy_lease = rt->command_pool().acquire_context(GpuQueueType::Copy);
    ASSERT_TRUE(copy_lease.has_value());
    EXPECT_GE(tracker.emit_barriers(copy_lease->recorder()), 1u);
    // Transition mip 0 back to Common on Copy queue before Direct queue uses all mips
    ASSERT_TRUE(tracker.require_state(
        tex_native, GpuResourceState::Common, GpuQueueType::Copy, 0).has_value());
    EXPECT_GE(tracker.emit_barriers(copy_lease->recorder()), 1u);
    EXPECT_TRUE(tracker.is_uniform(tex_native));
    auto copy_ticket = rt->command_pool().submit_and_recycle(std::move(*copy_lease), rt->copy_queue());
    ASSERT_TRUE(copy_ticket.has_value());
    ASSERT_TRUE(rt->copy_queue().wait_for_epoch_cpu(copy_ticket->epoch).has_value());

    // Transition all subresources to PixelShaderResource on Direct queue
    EXPECT_TRUE(tracker.require_state(
        tex_native, GpuResourceState::PixelShaderResource, GpuQueueType::Direct, kAllSubresources).has_value());
    auto direct_lease = rt->command_pool().acquire_context(GpuQueueType::Direct);
    ASSERT_TRUE(direct_lease.has_value());
    EXPECT_GE(tracker.emit_barriers(direct_lease->recorder()), 1u);
    auto direct_ticket = rt->command_pool().submit_and_recycle(std::move(*direct_lease), rt->direct_queue());
    ASSERT_TRUE(direct_ticket.has_value());
    ASSERT_TRUE(rt->direct_queue().wait_for_epoch_cpu(direct_ticket->epoch).has_value());

    const auto st = tracker.stats();
    EXPECT_GE(st.subresource_splits, 1u);
    EXPECT_GE(st.transition_barriers_emitted, 3u);

    tracker.unregister_resource(tex_native);
    const std::array<memory::FenceDependency, 1> deps{
        memory::FenceDependency{rt->direct_queue().domain_id(), direct_ticket->epoch},
    };
    EXPECT_TRUE(rt->gpu_memory().retire_resource(*tex_res, deps).has_value());

    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

TEST(M6SubresourceAndIndirectTest, ExecuteIndirectValidationAndComputeCullToDraw) {
    auto rt_res = GraphicsRuntime::create(make_m6_gbv_config());
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto rt = std::move(*rt_res);

    auto cache_res = PipelineCache::create(rt->device(), rt->retirement(), 1);
    ASSERT_TRUE(cache_res.has_value());
    auto cache = std::move(*cache_res);

    auto indirect_res = IndirectExecutionManager::create(
        rt->device(), rt->gpu_memory(), *cache, rt->retirement());
    ASSERT_TRUE(indirect_res.has_value()) << indirect_res.error().message;
    auto indirect = std::move(*indirect_res);

    // 1. Create DrawIndexed indirect signature
    IndirectSignatureDesc sig_desc{};
    sig_desc.byte_stride = 20u;  // sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)
    sig_desc.args.push_back(IndirectArgDesc{.kind = IndirectArgKind::DrawIndexed});
    sig_desc.debug_name = "m6_draw_indexed_sig";
    auto sig_res = indirect->create_signature(sig_desc);
    ASSERT_TRUE(sig_res.has_value()) << sig_res.error().message;
    const IndirectSignatureHandle sig = *sig_res;

    // 2. Reject invalid stride / missing root sig for Constant arg
    {
        IndirectSignatureDesc bad_stride = sig_desc;
        bad_stride.byte_stride = 19u;  // not 4-byte aligned and too small
        EXPECT_FALSE(indirect->create_signature(bad_stride).has_value());

        IndirectSignatureDesc missing_rs{};
        missing_rs.byte_stride = 24u;
        missing_rs.args.push_back(IndirectArgDesc{
            .kind = IndirectArgKind::Constant,
            .root_parameter_index = 1,
            .dest_offset_32bit = 0,
            .num_32bit_values = 1,
        });
        missing_rs.args.push_back(IndirectArgDesc{.kind = IndirectArgKind::DrawIndexed});
        EXPECT_FALSE(indirect->create_signature(missing_rs).has_value());
    }

    // 3. Allocate buffers for compute cull -> ExecuteIndirect draw
    constexpr std::uint32_t kMaxInstances = 16;
    auto arg_buf = rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = core::ByteSize{kMaxInstances * 20ULL},
        .allow_uav = true,
    });
    ASSERT_TRUE(arg_buf.has_value());

    auto count_buf = rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = core::ByteSize{256},
        .allow_uav = true,
    });
    ASSERT_TRUE(count_buf.has_value());

    // Reject out-of-bounds or overlapping count_buffer
    {
        IndirectExecutionDesc oob{};
        oob.signature = sig;
        oob.max_command_count = kMaxInstances + 1;
        oob.argument_buffer = *arg_buf;
        EXPECT_FALSE(indirect->validate_execution(oob).has_value());

        IndirectExecutionDesc overlap{};
        overlap.signature = sig;
        overlap.max_command_count = 1;
        overlap.argument_buffer = *arg_buf;
        overlap.count_buffer = *arg_buf;
        overlap.count_buffer_offset = 0;
        EXPECT_FALSE(indirect->validate_execution(overlap).has_value());
    }

    // Reject ExecuteIndirect on Copy queue
    {
        IndirectExecutionDesc copy_exec{};
        copy_exec.signature = sig;
        copy_exec.max_command_count = 1;
        copy_exec.argument_buffer = *arg_buf;
        copy_exec.queue = GpuQueueType::Copy;
        EXPECT_FALSE(indirect->validate_execution(copy_exec).has_value());
    }

    // Build compute cull PSO (scene_cull_indirect_cs)
    RootSignatureDesc cull_rs_desc{};
    cull_rs_desc.allow_input_assembler = false;
    cull_rs_desc.params.push_back(RootParamDesc{
        .kind = RootParamKind::Constants32Bit,
        .shader_register = 0,
        .count = 12,
    });
    cull_rs_desc.params.push_back(RootParamDesc{
        .kind = RootParamKind::DescriptorTableSrv,
        .shader_register = 0,
        .count = 1,
    });
    cull_rs_desc.params.push_back(RootParamDesc{
        .kind = RootParamKind::DescriptorTableUav,
        .shader_register = 0,
        .count = 3,
    });
    auto cull_rs = cache->create_root_signature(cull_rs_desc);
    ASSERT_TRUE(cull_rs.has_value()) << cull_rs.error().message;

    ComputePipelineDesc cull_pso_desc{};
    cull_pso_desc.root_signature = *cull_rs;
    cull_pso_desc.cs_dxil = std::as_bytes(std::span{kSceneCullIndirectCsDxil});
    auto cull_pso = cache->get_or_create_compute(cull_pso_desc);
    ASSERT_TRUE(cull_pso.has_value()) << cull_pso.error().message;

    // Verify scene_mesh_vs_ps PSO also compiles cleanly against D3D12 + GBV
    RootSignatureDesc scene_rs_desc{};
    scene_rs_desc.allow_input_assembler = true;
    scene_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::Cbv, .shader_register = 0});
    scene_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::Constants32Bit, .shader_register = 1, .count = 4});
    scene_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::DescriptorTableSrv, .shader_register = 0, .count = 1});
    scene_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::DescriptorTableSrv, .shader_register = 1, .count = 1});
    scene_rs_desc.static_samplers.push_back(StaticSamplerDesc{.shader_register = 0, .linear_filter = true});
    auto scene_rs = cache->create_root_signature(scene_rs_desc);
    ASSERT_TRUE(scene_rs.has_value()) << scene_rs.error().message;

    GraphicsPipelineDesc scene_pso_desc{};
    scene_pso_desc.root_signature = *scene_rs;
    scene_pso_desc.vs_dxil = std::as_bytes(std::span{kSceneMeshVsDxil});
    scene_pso_desc.ps_dxil = std::as_bytes(std::span{kSceneMeshPsDxil});
    scene_pso_desc.input_layout = {
        InputElementDesc{.semantic_name = "POSITION", .dxgi_format = 6u, .aligned_byte_offset = 0u},
        InputElementDesc{.semantic_name = "NORMAL", .dxgi_format = 6u, .aligned_byte_offset = 12u},
        InputElementDesc{.semantic_name = "TEXCOORD", .dxgi_format = 16u, .aligned_byte_offset = 24u},
    };
    scene_pso_desc.num_render_targets = 1;
    scene_pso_desc.rtv_formats[0] = 28u;
    scene_pso_desc.dsv_format = 40u;  // D32_FLOAT
    scene_pso_desc.depth_enable = true;
    auto scene_pso = cache->get_or_create_graphics(scene_pso_desc);
    ASSERT_TRUE(scene_pso.has_value()) << scene_pso.error().message;

    EXPECT_TRUE(indirect->retire_signature(sig).has_value());
    EXPECT_TRUE(cache->retire_pipeline(*cull_pso).has_value());
    EXPECT_TRUE(cache->retire_pipeline(*scene_pso).has_value());
    EXPECT_TRUE(cache->retire_root_signature(*cull_rs).has_value());
    EXPECT_TRUE(cache->retire_root_signature(*scene_rs).has_value());
    EXPECT_TRUE(rt->gpu_memory().retire_resource(*arg_buf, {}).has_value());
    EXPECT_TRUE(rt->gpu_memory().retire_resource(*count_buf, {}).has_value());

    indirect->shutdown();
    cache->shutdown();

    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

}  // namespace
}  // namespace pz::graphics::tests
