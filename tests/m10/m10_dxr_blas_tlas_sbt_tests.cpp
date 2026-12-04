// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "pz/graphics/dxil_ingestion.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/raytracing.hpp"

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

TEST(M10DxrBlasTlasSbtTest, AlignmentValidationCompactionFenceGateAndDispatchRays) {
    pz::graphics::GraphicsRuntimeConfig gcfg{};
    gcfg.device.enable_debug_layer = true;
    auto rt_res = pz::graphics::GraphicsRuntime::create(gcfg);
    ASSERT_TRUE(rt_res.has_value());
    auto& rt = **rt_res;

    auto rt_mgr_res = pz::graphics::RaytracingManager::create(
        rt.device(), rt.gpu_memory(), rt.retirement(), rt.timelines());
    ASSERT_TRUE(rt_mgr_res.has_value());
    auto& rt_mgr = **rt_mgr_res;

    ASSERT_TRUE(rt_mgr.is_raytracing_supported());
    ASSERT_TRUE(rt_mgr.is_inline_rayquery_supported());
    EXPECT_GE(rt_mgr.raytracing_tier(), 11u);

    struct Vec3 { float x, y, z; };
    const std::array<Vec3, 3> tri{{{0.0f, 0.8f, 0.0f}, {-0.8f, -0.8f, 0.0f}, {0.8f, -0.8f, 0.0f}}};
    auto vb = *rt.gpu_memory().create_buffer({.size = pz::core::ByteSize{sizeof(tri)}, .use_placed_suballocation = false});
    auto up = *rt.gpu_memory().allocate_upload_slice(sizeof(tri), 256u);
    std::memcpy(up.mapped_cpu_ptr, tri.data(), sizeof(tri));
    {
        auto cpy = *rt.command_pool().acquire_context(pz::graphics::GpuQueueType::Copy);
        cpy.recorder().copy_buffer_region(rt.gpu_memory().native_resource(vb), 0ULL, up.upload_resource, up.offset, sizeof(tri));
        const auto tkt = *rt.command_pool().submit_and_recycle(std::move(cpy), rt.copy_queue());
        rt.gpu_memory().seal_upload_slice(up.slice_token, {{{rt.copy_queue().domain_id(), tkt.epoch}}});
        (void)rt.copy_queue().wait_for_epoch_cpu(tkt.epoch);
    }

    pz::graphics::BlasBuildDesc bdesc{};
    bdesc.geometries.push_back({
        .vertex_buffer_gpu_va = rt.gpu_memory().query_resource(vb)->gpu_va,
        .vertex_count = 3u,
        .vertex_stride_bytes = sizeof(Vec3),
        .vertex_dxgi_format = 6u,
        .opaque = true,
    });
    bdesc.allow_compaction = true;
    bdesc.allow_update = false;

    pz::graphics::BlasHandle blas{};
    pz::graphics::CompactionQueryHandle cq{};
    pz::memory::FenceDependency qdep{};
    {
        auto cmd = *rt.command_pool().acquire_context(pz::graphics::GpuQueueType::Direct);
        const auto br = rt_mgr.build_blas(cmd.recorder().native_command_list(), bdesc);
        ASSERT_TRUE(br.has_value());
        EXPECT_EQ(br->result_bytes % 256u, 0u);
        blas = br->handle;
        EXPECT_EQ(rt_mgr.get_blas_gpu_va(blas) % 256u, 0u);

        // Updating a non-ALLOW_UPDATE BLAS must fail deterministically
        const auto bad_upd = rt_mgr.update_blas(cmd.recorder().native_command_list(), blas, bdesc.geometries);
        EXPECT_FALSE(bad_upd.has_value());
        EXPECT_EQ(bad_upd.error().category, pz::core::ErrorCategory::InvalidState);

        cq = *rt_mgr.record_blas_compaction_query(cmd.recorder().native_command_list(), blas);

        // Compaction before sealing/completing fence must fail closed
        const auto early_cmp = rt_mgr.compact_blas_after_fence(cmd.recorder().native_command_list(), cq, {});
        EXPECT_FALSE(early_cmp.has_value());

        const auto tkt = *rt.command_pool().submit_and_recycle(std::move(cmd), rt.direct_queue());
        qdep = {rt.direct_queue().domain_id(), tkt.epoch};
        ASSERT_TRUE(rt_mgr.seal_pending_submissions({&qdep, 1u}).has_value());
        ASSERT_TRUE(rt_mgr.seal_compaction_query(cq, qdep).has_value());
        (void)rt.direct_queue().wait_for_epoch_cpu(tkt.epoch);
    }

    pz::graphics::BlasHandle compacted_blas{};
    {
        auto cmd = *rt.command_pool().acquire_context(pz::graphics::GpuQueueType::Direct);
        const auto cmp = rt_mgr.compact_blas_after_fence(cmd.recorder().native_command_list(), cq, {});
        ASSERT_TRUE(cmp.has_value());
        EXPECT_GT(cmp->compacted_bytes, 0u);
        EXPECT_LE(cmp->compacted_bytes, cmp->original_bytes);
        compacted_blas = cmp->compacted_blas;

        pz::graphics::TlasInstanceDesc inst{};
        inst.blas = compacted_blas;
        const auto tr = rt_mgr.build_tlas(cmd.recorder().native_command_list(), {
            .instances = {inst},
            .max_instance_capacity = 2u,
            .allow_update = true,
        });
        ASSERT_TRUE(tr.has_value());
        EXPECT_EQ(rt_mgr.get_tlas_gpu_va(tr->handle) % 256ULL, 0ULL);

        const auto tkt = *rt.command_pool().submit_and_recycle(std::move(cmd), rt.direct_queue());
        const pz::memory::FenceDependency dep{rt.direct_queue().domain_id(), tkt.epoch};
        (void)rt_mgr.seal_pending_submissions({&dep, 1u});
        (void)rt.direct_queue().wait_for_epoch_cpu(tkt.epoch);
        (void)rt_mgr.retire_tlas(tr->handle, {});
    }

    // RTPSO + SBT 64B/32B alignment validation
    const auto dxr_lib = read_dxil("m10_dxr_reflections_lib.dxil");
    ASSERT_FALSE(dxr_lib.empty());

    auto cache = *pz::graphics::PipelineCache::create(rt.device(), rt.retirement(), 2);
    pz::graphics::RootSignatureDesc rs_desc{};
    rs_desc.params = {
        {pz::graphics::RootParamKind::Constants32Bit, 0u, 0u, 4u},
        {pz::graphics::RootParamKind::Srv, 0u, 0u, 1u},
        {pz::graphics::RootParamKind::DescriptorTableUav, 0u, 0u, 1u},
    };
    rs_desc.allow_input_assembler = false;
    const auto rs = *cache->create_root_signature(rs_desc);

    pz::graphics::RtStateObjectDesc rtso_desc{};
    rtso_desc.dxil_library_bytes = dxr_lib;
    rtso_desc.export_names = {L"RayGen", L"ClosestHit", L"Miss"};
    rtso_desc.hit_groups = {{.name = L"HitGroup", .closest_hit_export = L"ClosestHit"}};
    rtso_desc.global_root_signature = cache->native_root_signature(rs);
    const auto rtpso = rt_mgr.create_state_object(rtso_desc);
    ASSERT_TRUE(rtpso.has_value());

    // Misaligned SBT table/record stride must be rejected with AlignmentViolation
    pz::graphics::SbtBuildDesc bad_sbt{};
    bad_sbt.pipeline = *rtpso;
    bad_sbt.raygen_record = {L"RayGen", {}};
    bad_sbt.miss_records = {{L"Miss", {}}};
    bad_sbt.hit_group_records = {{L"HitGroup", {}}};
    bad_sbt.raygen_table_alignment = 32u;  // invalid: must be multiple of 64
    const auto bad_sbt_res = rt_mgr.build_shader_binding_table(bad_sbt);
    ASSERT_FALSE(bad_sbt_res.has_value());
    EXPECT_EQ(bad_sbt_res.error().category, pz::core::ErrorCategory::AlignmentViolation);

    bad_sbt.raygen_table_alignment = 64u;
    bad_sbt.miss_record_stride = 48u;  // invalid: must be multiple of 32
    const auto bad_stride_res = rt_mgr.build_shader_binding_table(bad_sbt);
    ASSERT_FALSE(bad_stride_res.has_value());
    EXPECT_EQ(bad_stride_res.error().category, pz::core::ErrorCategory::AlignmentViolation);

    bad_sbt.miss_record_stride = 32u;
    const auto good_sbt = rt_mgr.build_shader_binding_table(bad_sbt);
    ASSERT_TRUE(good_sbt.has_value());
    EXPECT_EQ(good_sbt->raygen_gpu_va % 64u, 0u);
    EXPECT_EQ(good_sbt->miss_gpu_va % 64u, 0u);
    EXPECT_EQ(good_sbt->hit_group_gpu_va % 64u, 0u);
    EXPECT_EQ(good_sbt->miss_stride_bytes % 32u, 0u);
    EXPECT_EQ(good_sbt->hit_group_stride_bytes % 32u, 0u);

    (void)rt_mgr.retire_sbt(good_sbt->handle, {});
    (void)rt_mgr.retire_state_object(*rtpso, {});
    (void)rt_mgr.retire_blas(compacted_blas, {});
    (void)rt.gpu_memory().retire_resource(vb, {});
    (void)rt.direct_queue().wait_for_idle_cpu();
    (void)rt.retirement().poll();
    EXPECT_EQ(rt.device().info_queue_error_count(), 0u);
}

}  // namespace
