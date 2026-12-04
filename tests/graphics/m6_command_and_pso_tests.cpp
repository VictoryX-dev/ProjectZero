// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <thread>
#include <vector>

#include "offscreen_tri_ps.hpp"
#include "offscreen_tri_vs.hpp"
#include "pz/core/error.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/guest_command_stream.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/subresource_state.hpp"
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

[[nodiscard]] std::uint64_t fnv1a_64(std::span<const std::byte> data) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const std::byte b : data) {
        h ^= static_cast<std::uint64_t>(b);
        h *= 1099511628211ULL;
    }
    return h;
}

TEST(M6CommandAndPsoTest, PipelineCacheIdentityAsyncBlobEnvelopeAndDxrRejection) {
    auto rt_res = GraphicsRuntime::create(make_m6_gbv_config());
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto rt = std::move(*rt_res);

    auto cache_res = PipelineCache::create(rt->device(), rt->retirement(), 2);
    ASSERT_TRUE(cache_res.has_value()) << cache_res.error().message;
    auto cache = std::move(*cache_res);

    RootSignatureDesc rs_desc{};
    rs_desc.allow_input_assembler = true;
    rs_desc.debug_name = "m6_test_rs";
    rs_desc.params.push_back(RootParamDesc{
        .kind = RootParamKind::Constants32Bit,
        .shader_register = 0,
        .register_space = 0,
        .count = 4,
        .visibility = ShaderVisibility::All,
    });
    auto rs_res = cache->create_root_signature(rs_desc);
    ASSERT_TRUE(rs_res.has_value()) << rs_res.error().message;
    const RootSignatureHandle rs = *rs_res;

    GraphicsPipelineDesc pso_desc{};
    pso_desc.root_signature = rs;
    pso_desc.vs_dxil = std::as_bytes(std::span{kOffscreenTriVsDxil});
    pso_desc.ps_dxil = std::as_bytes(std::span{kOffscreenTriPsDxil});
    pso_desc.num_render_targets = 1;
    pso_desc.rtv_formats[0] = 28u;  // R8G8B8A8_UNORM
    pso_desc.dsv_format = 0u;
    pso_desc.depth_enable = false;
    pso_desc.cull_mode = 1u;  // NONE
    pso_desc.debug_name = "m6_tri_pso";

    const auto key1 = cache->compute_graphics_key(pso_desc);
    ASSERT_TRUE(key1.has_value());
    EXPECT_TRUE(key1->is_valid());

    GraphicsPipelineDesc pso_desc_diff = pso_desc;
    pso_desc_diff.wireframe = true;
    const auto key2 = cache->compute_graphics_key(pso_desc_diff);
    ASSERT_TRUE(key2.has_value());
    EXPECT_NE(*key1, *key2);

    // DXR seam must deterministically return UnsupportedFeature in M6 (ADR-027).
    GraphicsPipelineDesc dxr_desc = pso_desc;
    dxr_desc.kind = PipelineKind::RaytracingUnsupportedInM6;
    const auto dxr_res = cache->get_or_create_graphics(dxr_desc);
    ASSERT_FALSE(dxr_res.has_value());
    EXPECT_EQ(dxr_res.error().category, core::ErrorCategory::UnsupportedFeature);

    // Cache miss -> hit
    auto pso_res = cache->get_or_create_graphics(pso_desc);
    ASSERT_TRUE(pso_res.has_value()) << pso_res.error().message;
    const PipelineHandle pso = *pso_res;
    EXPECT_NE(cache->native_pipeline(pso), nullptr);

    auto pso_hit = cache->get_or_create_graphics(pso_desc);
    ASSERT_TRUE(pso_hit.has_value());
    EXPECT_EQ(pso_hit->value(), pso.value());

    // Multi-thread concurrent lookup
    std::atomic<int> failures{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 8; ++t) {
        workers.emplace_back([&]() {
            for (int i = 0; i < 16; ++i) {
                auto r = cache->get_or_create_graphics(pso_desc);
                if (!r.has_value() || r->value() != pso.value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    EXPECT_EQ(failures.load(), 0);

    // Async compile on distinct state
    auto async_job = cache->compile_graphics_async(pso_desc_diff);
    ASSERT_TRUE(async_job.has_value()) << async_job.error().message;
    PipelineHandle async_pso{};
    AsyncCompileStatus st = AsyncCompileStatus::Pending;
    for (int iter = 0; iter < 500; ++iter) {
        st = cache->poll_async_compile(*async_job, async_pso);
        if (st != AsyncCompileStatus::Pending) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(st, AsyncCompileStatus::Ready);
    EXPECT_NE(cache->native_pipeline(async_pso), nullptr);

    // Persistent blob save + valid load + corrupt CRC rejection
    auto blob_res = cache->save_cache_blob();
    ASSERT_TRUE(blob_res.has_value()) << blob_res.error().message;
    ASSERT_GT(blob_res->size(), 32u);

    EXPECT_TRUE(cache->load_cache_blob(*blob_res).has_value());
    std::vector<std::byte> corrupt_blob = *blob_res;
    corrupt_blob.back() ^= std::byte{0xFF};
    EXPECT_FALSE(cache->load_cache_blob(corrupt_blob).has_value());

    std::vector<std::byte> bad_magic = *blob_res;
    bad_magic[0] ^= std::byte{0x5A};
    EXPECT_FALSE(cache->load_cache_blob(bad_magic).has_value());

    const auto m = cache->metrics();
    EXPECT_GE(m.cache_hits, 128u);
    EXPECT_GE(m.disk_cache_loads, 1u);
    EXPECT_GE(m.disk_cache_rejections, 2u);

    EXPECT_TRUE(cache->retire_pipeline(pso).has_value());
    EXPECT_TRUE(cache->retire_pipeline(async_pso).has_value());
    EXPECT_TRUE(cache->retire_root_signature(rs).has_value());
    cache->shutdown();

    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

TEST(M6CommandAndPsoTest, GuestCommandValidationAndBitExactDirectVsIrEquivalence) {
    auto rt_res = GraphicsRuntime::create(make_m6_gbv_config());
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto rt = std::move(*rt_res);

    auto cache_res = PipelineCache::create(rt->device(), rt->retirement(), 1);
    ASSERT_TRUE(cache_res.has_value());
    auto cache = std::move(*cache_res);

    RootSignatureDesc rs_desc{};
    rs_desc.allow_input_assembler = true;
    rs_desc.debug_name = "m6_eq_rs";
    rs_desc.params.push_back(RootParamDesc{
        .kind = RootParamKind::Constants32Bit,
        .shader_register = 0,
        .register_space = 0,
        .count = 8,
        .visibility = ShaderVisibility::All,
    });
    auto rs_res = cache->create_root_signature(rs_desc);
    ASSERT_TRUE(rs_res.has_value());
    const RootSignatureHandle rs = *rs_res;

    GraphicsPipelineDesc pso_desc{};
    pso_desc.root_signature = rs;
    pso_desc.vs_dxil = std::as_bytes(std::span{kOffscreenTriVsDxil});
    pso_desc.ps_dxil = std::as_bytes(std::span{kOffscreenTriPsDxil});
    pso_desc.num_render_targets = 1;
    pso_desc.rtv_formats[0] = 28u;
    pso_desc.cull_mode = 1u;
    auto pso_res = cache->get_or_create_graphics(pso_desc);
    ASSERT_TRUE(pso_res.has_value());
    const PipelineHandle pso = *pso_res;

    // 1. Validate malformed guest command streams are rejected deterministically.
    GuestCommandValidator validator{};
    {
        const std::array<std::byte, 4> truncated{std::byte{1}, std::byte{0}, std::byte{0}, std::byte{0}};
        EXPECT_FALSE(validator.validate_stream(truncated, GpuQueueType::Direct, *cache, rt->gpu_memory()).has_value());
    }
    {
        GuestCommandHeader hdr{};
        hdr.opcode = static_cast<std::uint16_t>(GuestCommandOpcode::DispatchRaysUnsupportedInM6);
        hdr.payload_bytes = 0;
        std::array<std::byte, sizeof(hdr)> bytes{};
        std::memcpy(bytes.data(), &hdr, sizeof(hdr));
        auto dxr_stream = validator.validate_stream(bytes, GpuQueueType::Direct, *cache, rt->gpu_memory());
        ASSERT_FALSE(dxr_stream.has_value());
        EXPECT_EQ(dxr_stream.error().category, core::ErrorCategory::UnsupportedFeature);
    }
    {
        GuestCommandStreamBuilder bad_builder;
        bad_builder.append_set_graphics_pipeline(pso);
        bad_builder.append_draw_instanced(3u, 1u);
        // Graphics draw on Copy queue must fail validation!
        EXPECT_FALSE(validator.validate_stream(
            bad_builder.data(), GpuQueueType::Copy, *cache, rt->gpu_memory()).has_value());
    }

    // 2. Render identical triangle via DirectD3d12CommandRecorder vs LinearCommandIrRecorder (coalesced)
    constexpr std::uint32_t kW = 128;
    constexpr std::uint32_t kH = 128;
    constexpr std::uint64_t kRbBytes = static_cast<std::uint64_t>(kW) * kH * 4ULL;

    auto render_with_mode = [&](bool use_command_ir, bool coalesce) -> std::uint64_t {
        auto rt_tex = rt->gpu_memory().create_texture_2d(GpuTexture2DDesc{
            .width = kW,
            .height = kH,
            .dxgi_format = 28u,
            .allow_render_target = true,
        });
        EXPECT_TRUE(rt_tex.has_value());
        auto rb_buf = rt->gpu_memory().create_buffer(GpuBufferDesc{
            .size = core::ByteSize{kRbBytes},
            .domain = GpuHeapDomain::Readback,
            .use_placed_suballocation = false,
        });
        EXPECT_TRUE(rb_buf.has_value());

        auto rtv_cpu = rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Rtv);
        EXPECT_TRUE(rtv_cpu.has_value());
        EXPECT_TRUE(rt->descriptors().create_rtv(*rtv_cpu, rt->gpu_memory().native_resource(*rt_tex)).has_value());
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv_d3d = *rt->descriptors().resolve_cpu_handle(*rtv_cpu);

        const std::array<std::uint32_t, 8> tri_consts{
            0x3F800000u, 0x3E800000u, 0x3E000000u, 0x3F800000u,
            0x3F000000u, 0x3F800000u, 0u, 0u,
        };
        GuestCommandStreamBuilder builder;
        builder.append_begin_marker("m6_equiv_tri");
        builder.append_set_graphics_pipeline(pso);
        builder.append_set_root_constants(false, 0, tri_consts);
        builder.append_set_viewport_scissor(GuestCmdSetViewportScissor{
            .top_left_x = 0.0f,
            .top_left_y = 0.0f,
            .width = static_cast<float>(kW),
            .height = static_cast<float>(kH),
            .min_depth = 0.0f,
            .max_depth = 1.0f,
            .scissor_left = 0,
            .scissor_top = 0,
            .scissor_right = static_cast<std::int32_t>(kW),
            .scissor_bottom = static_cast<std::int32_t>(kH),
        });
        builder.append_draw_instanced(3u, 1u);
        builder.append_resource_transition(*rt_tex, GpuResourceState::RenderTarget, GpuResourceState::CopySource);
        builder.append_end_marker();

        auto validated = validator.validate_stream(
            builder.data(), GpuQueueType::Direct, *cache, rt->gpu_memory());
        EXPECT_TRUE(validated.has_value());

        auto lease = rt->command_pool().acquire_context(GpuQueueType::Direct, use_command_ir, coalesce);
        EXPECT_TRUE(lease.has_value());
        auto& rec = lease->recorder();

        const std::array<float, 4> clear_col{0.05f, 0.07f, 0.12f, 1.0f};
        rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_d3d, 1}, nullptr);
        rec.clear_render_target(rtv_d3d, clear_col.data());
        EXPECT_TRUE(validator.execute_validated_stream(*validated, rec).has_value());

        D3D12_TEXTURE_COPY_LOCATION dst_loc{};
        dst_loc.pResource = rt->gpu_memory().native_resource(*rb_buf);
        dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst_loc.PlacedFootprint.Offset = 0;
        dst_loc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dst_loc.PlacedFootprint.Footprint.Width = kW;
        dst_loc.PlacedFootprint.Footprint.Height = kH;
        dst_loc.PlacedFootprint.Footprint.Depth = 1;
        dst_loc.PlacedFootprint.Footprint.RowPitch = kW * 4u;

        D3D12_TEXTURE_COPY_LOCATION src_loc{};
        src_loc.pResource = rt->gpu_memory().native_resource(*rt_tex);
        src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src_loc.SubresourceIndex = 0;

        rec.copy_texture_region(dst_loc, 0, 0, 0, src_loc);

        auto ticket = rt->command_pool().submit_and_recycle(std::move(*lease), rt->direct_queue());
        EXPECT_TRUE(ticket.has_value());
        EXPECT_TRUE(rt->direct_queue().wait_for_epoch_cpu(ticket->epoch).has_value());

        const auto rb_info = rt->gpu_memory().query_resource(*rb_buf);
        EXPECT_TRUE(rb_info.has_value());
        const std::byte* mapped = rb_info->mapped_cpu_ptr;
        EXPECT_NE(mapped, nullptr);
        const std::uint64_t hash = fnv1a_64(std::span<const std::byte>{mapped, static_cast<std::size_t>(kRbBytes)});

        const std::array<memory::FenceDependency, 1> deps{
            memory::FenceDependency{rt->direct_queue().domain_id(), ticket->epoch},
        };
        EXPECT_TRUE(rt->descriptors().free_cpu_descriptor(*rtv_cpu).has_value());
        EXPECT_TRUE(rt->gpu_memory().retire_resource(*rt_tex, deps).has_value());
        EXPECT_TRUE(rt->gpu_memory().retire_resource(*rb_buf, deps).has_value());
        return hash;
    };

    const std::uint64_t direct_hash = render_with_mode(false, false);
    const std::uint64_t ir_hash = render_with_mode(true, true);
    EXPECT_EQ(direct_hash, ir_hash);

    EXPECT_TRUE(cache->retire_pipeline(pso).has_value());
    EXPECT_TRUE(cache->retire_root_signature(rs).has_value());
    cache->shutdown();

    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

}  // namespace
}  // namespace pz::graphics::tests
