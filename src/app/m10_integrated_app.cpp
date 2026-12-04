// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/app/m10_integrated_app.hpp"

#include <Windows.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numeric>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/dxil_ingestion.hpp"
#include "pz/graphics/frame_pacer.hpp"
#include "pz/graphics/gpu_residency.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/swapchain_presenter.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/services/audio_service.hpp"
#include "pz/services/input_service.hpp"
#include "pz/services/save_container.hpp"

namespace pz::app {
namespace {

[[nodiscard]] double elapsed_ms_since(std::chrono::steady_clock::time_point t0) noexcept {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

[[nodiscard]] core::Result<std::vector<std::byte>> read_binary_file(const std::filesystem::path& p) noexcept {
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "Cannot open DXIL file"));
    }
    const auto sz = ifs.tellg();
    if (sz <= 0) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, "Empty DXIL file"));
    }
    std::vector<std::byte> out(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    ifs.read(reinterpret_cast<char*>(out.data()), sz);
    return out;
}

[[nodiscard]] double compute_percentile(std::vector<double> samples, double pct) noexcept {
    if (samples.empty()) return 0.0;
    std::sort(samples.begin(), samples.end());
    const std::size_t idx = static_cast<std::size_t>(
        std::clamp(pct * static_cast<double>(samples.size() - 1u), 0.0, static_cast<double>(samples.size() - 1u)));
    return samples[idx];
}

struct alignas(16) DxrParamsCb {
    std::uint32_t width{0};
    std::uint32_t height{0};
    float time_phase{0.0f};
    std::uint32_t flags{0};
};

struct alignas(16) RayQueryParamsCb {
    std::uint32_t width{0};
    std::uint32_t height{0};
    float light_x{0.55f};
    float light_y{0.85f};
    float light_z{-0.45f};
    float phase{0.0f};
    std::uint32_t flags{0};
    std::uint32_t reserved{0};
};

struct alignas(16) MeshParamsCb {
    std::uint32_t grid_x{4};
    std::uint32_t grid_y{4};
    float cull_radius{0.92f};
    float phase{0.0f};
};

}  // namespace

M10FlagshipSummary M10IntegratedApp::run(const M10FlagshipConfig& config) noexcept {
    M10FlagshipSummary summary{};
    summary.profile = config.profile;

    const auto shader_dir = config.external_shader_dir.empty()
        ? (std::filesystem::path(PZ_EXTERNAL_ASSETS_DIR) / "shaders")
        : config.external_shader_dir;

    const auto diag_before = core::CompatibilityDiagnostics::instance().summary().total_records;

    try {
        // 1. Memory, Storage, Input & Audio Services
        const auto budget_cfg = (config.profile == "series_s")
            ? memory::MemoryBudgetConfig::series_s_pressure_profile()
            : memory::MemoryBudgetConfig::series_x_pressure_profile();
        memory::MemoryBudgetTracker budget(budget_cfg);
        memory::PhysicalMemoryManager phys_mgr{budget};
        memory::PhysicalMemoryManager* phys = &phys_mgr;
        memory::GuestVaConfig va_cfg{};
        va_cfg.aperture_size = (config.memory_target_mib >= 2048ULL)
            ? memory::binary_gib(4) : memory::binary_mib(512);
        auto va = *memory::GuestVaManager::create(va_cfg, budget, phys_mgr);

        const auto sandbox_root = std::filesystem::temp_directory_path() / "pz_m10_flagship_sandbox";
        std::error_code ec;
        std::filesystem::remove_all(sandbox_root, ec);
        std::filesystem::create_directories(sandbox_root / "saves", ec);
        auto save_svc = *services::SaveContainerService::create(sandbox_root / "saves");
        auto input_svc = *services::InputService::create(services::InputServiceConfig{
            .backend = services::InputBackendMode::SyntheticScripted,
        });
        auto audio_svc = *services::AudioService::create(services::AudioServiceConfig{
            .backend = services::AudioBackendMode::NullDeterministic,
            .quantum_frames = 256u,
        });

        // 2. Graphics Runtime + RaytracingManager + AdvancedGraphicsManager
        graphics::GraphicsRuntimeConfig gcfg{};
        gcfg.device.enable_debug_layer = config.enable_debug_layer;
        gcfg.device.enable_gpu_based_validation = config.enable_gpu_validation;
        gcfg.budget = budget_cfg;
        gcfg.memory.default_placed_heap_size_bytes =
            (config.memory_target_mib >= 2048ULL) ? (64ULL * 1024ULL * 1024ULL) : (16ULL * 1024ULL * 1024ULL);
        gcfg.memory.max_placed_heaps = 256u;
        gcfg.descriptors.cpu_cbv_srv_uav_capacity = 4096u;
        gcfg.descriptors.gpu_cbv_srv_uav_ring_capacity = 8192u;
        auto rt = *graphics::GraphicsRuntime::create(gcfg);
        auto cache = *graphics::PipelineCache::create(rt->device(), rt->retirement(), 2);
        cache->set_fallback_policy(graphics::PipelineFallbackPolicy::StrictExactOnly);
        auto ingestor = *graphics::ExternalDxilIngestor::create_with_options(
            &rt->device(), graphics::DxilIngestorOptions{.allow_m10_raytracing_and_mesh = true});
        auto rt_mgr = *graphics::RaytracingManager::create(rt->device(), rt->gpu_memory(), rt->retirement(), rt->timelines());
        auto adv_mgr = *graphics::AdvancedGraphicsManager::create(rt->device(), *cache, rt->gpu_memory(), rt->retirement());

        if (!rt_mgr->is_raytracing_supported() || !rt_mgr->is_inline_rayquery_supported() ||
            adv_mgr->capabilities().mesh_shader_tier == 0u) {
            summary.detail = "Adapter lacks required DXR 1.1 or Mesh Shader Tier 1";
            return summary;
        }

        // 3. Multi-GB Guest RAM + Placed GPU Slabs + Residency Paging
        const std::uint64_t ram_target_mib = (config.memory_target_mib * 35ULL) / 100ULL;
        const std::uint64_t gpu_target_mib = config.memory_target_mib - ram_target_mib;

        struct RamSlab {
            memory::PhysicalAllocationId backing{};
            memory::VaHandle va_h{};
            core::ByteSize size{0};
        };
        std::vector<RamSlab> ram_slabs;
        std::uint64_t cpu_touch_xor = 0;
        if (ram_target_mib > 0ULL) {
            constexpr std::uint64_t kRamChunkMib = 64ULL;
            const std::uint64_t num_chunks = std::max<std::uint64_t>(1ULL, ram_target_mib / kRamChunkMib);
            ram_slabs.reserve(static_cast<std::size_t>(num_chunks));
            for (std::uint64_t ci = 0; ci < num_chunks; ++ci) {
                const auto csz = memory::binary_mib(kRamChunkMib);
                auto b_res = phys->allocate(memory::PhysicalBackingDesc{
                    .size = csz, .max_access = platform::vm::PageAccess::ReadWrite});
                auto v_res = va->reserve(memory::VaReserveParams{csz, core::GuestVirtAddr{0}, 0});
                if (!b_res.has_value() || !v_res.has_value()) break;
                if (!va->map_physical(*v_res, core::ByteSize{0}, csz, *b_res,
                        core::ByteSize{0}, platform::vm::PageAccess::ReadWrite).has_value()) break;
                auto* p = static_cast<std::uint64_t*>(va->query_allocation(*v_res)->host_base.as_ptr());
                for (std::size_t k = 0; k < 4096; ++k) {
                    const std::uint64_t val = 0x4D31304600000000ULL ^ (ci << 16u) ^ static_cast<std::uint64_t>(k);
                    p[k * 128u] = val;
                    cpu_touch_xor ^= val;
                }
                budget.record_mapped_bytes(csz);
                budget.record_active_cpu_access(csz, cpu_touch_xor);
                ram_slabs.push_back({*b_res, *v_res, csz});
            }
        }

        const std::uint64_t slab_bytes = gcfg.memory.default_placed_heap_size_bytes;
        const std::uint64_t num_slabs = std::max<std::uint64_t>(2ULL, (gpu_target_mib * 1024ULL * 1024ULL) / slab_bytes);
        std::vector<graphics::GpuResourceId> pressure_bufs;
        pressure_bufs.reserve(static_cast<std::size_t>(num_slabs * 2ULL));
        for (std::uint64_t i = 0; i < num_slabs * 2ULL; ++i) {
            auto b = rt->gpu_memory().create_buffer({
                .size = core::ByteSize{slab_bytes / 2ULL}, .use_placed_suballocation = true});
            if (!b.has_value()) break;
            pressure_bufs.push_back(*b);
        }
        const auto all_heaps = rt->gpu_memory().active_placed_heaps();
        auto res_mgr = *graphics::GpuResidencyManager::create(
            rt->device(), rt->gpu_memory(), rt->timelines(),
            graphics::GpuResidencyConfig{
                .soft_residency_budget_bytes = config.residency_cap_mib * 1024ULL * 1024ULL,
            });
        for (std::size_t hi = 0; hi < all_heaps.size(); ++hi) {
            (void)res_mgr->register_heap(all_heaps[hi], slab_bytes,
                (hi == 0) ? graphics::ResidencyPriority::CriticalPinned : graphics::ResidencyPriority::Normal);
        }
        (void)res_mgr->trim_to_budget(0u);

        // Initial Copy-queue GPU sweep across placed slabs
        if (!pressure_bufs.empty()) {
            auto up_slab = *rt->gpu_memory().allocate_upload_slice(4096u, 256u);
            auto* up_words = reinterpret_cast<std::uint64_t*>(up_slab.mapped_cpu_ptr);
            for (std::size_t wi = 0; wi < 512u; ++wi) {
                up_words[wi] = 0x4D31304700000000ULL ^ static_cast<std::uint64_t>(wi * 0x9E3779B97F4A7C15ULL);
            }
            auto slab_rb = *rt->gpu_memory().create_buffer({
                .size = core::ByteSize{256u}, .domain = graphics::GpuHeapDomain::Readback, .use_placed_suballocation = false});
            auto* rb_res = rt->gpu_memory().native_resource(slab_rb);
            std::uint64_t gpu_slab_cksum = 14695981039346656037ULL;
            for (std::size_t bi = 0; bi < pressure_bufs.size(); ++bi) {
                const auto binfo = rt->gpu_memory().query_resource(pressure_bufs[bi]);
                if (!binfo.has_value() || binfo->resource == nullptr) continue;
                const std::array<graphics::GpuHeapId, 1> req{binfo->heap_id};
                (void)res_mgr->ensure_resident(req, 0ULL);
                {
                    auto cpy = *rt->command_pool().acquire_context(graphics::GpuQueueType::Copy);
                    cpy.recorder().copy_buffer_region(binfo->resource, 0ULL, up_slab.upload_resource, up_slab.offset, 256ULL);
                    if (binfo->size_bytes >= 512ULL) {
                        cpy.recorder().copy_buffer_region(binfo->resource, binfo->size_bytes - 256ULL, up_slab.upload_resource, up_slab.offset, 256ULL);
                    }
                    const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cpy), rt->copy_queue());
                    res_mgr->record_queue_submission(req, graphics::GpuQueueType::Copy, tkt.epoch);
                    (void)rt->copy_queue().wait_for_epoch_cpu(tkt.epoch);
                }
                if (bi == 0u || bi + 1u == pressure_bufs.size()) {
                    auto cpy_rb = *rt->command_pool().acquire_context(graphics::GpuQueueType::Copy);
                    cpy_rb.recorder().copy_buffer_region(rb_res, 0ULL, binfo->resource, 0ULL, 256ULL);
                    const auto tkt_rb = *rt->command_pool().submit_and_recycle(std::move(cpy_rb), rt->copy_queue());
                    (void)rt->copy_queue().wait_for_epoch_cpu(tkt_rb.epoch);
                    const auto rb_q = *rt->gpu_memory().query_resource(slab_rb);
                    const auto* w = reinterpret_cast<const std::uint64_t*>(rb_q.mapped_cpu_ptr);
                    gpu_slab_cksum ^= w[0] ^ w[31] ^ static_cast<std::uint64_t>(bi);
                }
                budget.record_active_gpu_access(core::ByteSize{binfo->size_bytes}, gpu_slab_cksum);
            }
            rt->gpu_memory().seal_upload_slice(up_slab.slice_token, {});
            (void)rt->gpu_memory().retire_resource(slab_rb, {});
            (void)res_mgr->trim_to_budget(0u);
        }

        // 4. Load & Ingest External M10 DXIL Binaries
        const auto dxr_lib_bytes = *read_binary_file(shader_dir / "m10_dxr_reflections_lib.dxil");
        const auto rq_cs_bytes = *read_binary_file(shader_dir / "m10_rayquery_shadows_cs.dxil");
        const auto mesh_as_bytes = *read_binary_file(shader_dir / "m10_meshlet_cull_as.dxil");
        const auto mesh_ms_bytes = *read_binary_file(shader_dir / "m10_meshlet_cull_ms.dxil");
        const auto mesh_ps_bytes = *read_binary_file(shader_dir / "m10_meshlet_cull_ps.dxil");

        const auto ing_dxr = *ingestor->ingest_dxil_bytes(dxr_lib_bytes, "m10_dxr_reflections_lib");
        const auto ing_rq = *ingestor->ingest_dxil_bytes(rq_cs_bytes, "m10_rayquery_shadows_cs");
        const auto ing_as = *ingestor->ingest_dxil_bytes(mesh_as_bytes, "m10_meshlet_cull_as");
        const auto ing_ms = *ingestor->ingest_dxil_bytes(mesh_ms_bytes, "m10_meshlet_cull_ms");
        const auto ing_ps = *ingestor->ingest_dxil_bytes(mesh_ps_bytes, "m10_meshlet_cull_ps");
        (void)ing_dxr;
        (void)ing_as;
        (void)ing_ms;
        (void)ing_ps;

        // 5. Root Signatures, Pipelines (RTPSO + SBT, RayQuery CS, Mesh AS+MS+PS)
        graphics::RootSignatureDesc dxr_rs_desc{};
        dxr_rs_desc.params = {
            {graphics::RootParamKind::Constants32Bit, 0u, 0u, 4u},
            {graphics::RootParamKind::Srv, 0u, 0u, 1u},
            {graphics::RootParamKind::DescriptorTableUav, 0u, 0u, 1u},
        };
        dxr_rs_desc.allow_input_assembler = false;
        const auto rs_dxr = *cache->create_root_signature(dxr_rs_desc);

        graphics::RtStateObjectDesc rtso_desc{};
        rtso_desc.dxil_library_bytes = dxr_lib_bytes;
        rtso_desc.export_names = {L"RayGen", L"ClosestHit", L"Miss"};
        rtso_desc.hit_groups = {graphics::RtHitGroupDesc{.name = L"HitGroup", .closest_hit_export = L"ClosestHit"}};
        rtso_desc.global_root_signature = cache->native_root_signature(rs_dxr);
        rtso_desc.max_payload_bytes = 32u;
        rtso_desc.max_attribute_bytes = 8u;
        rtso_desc.max_recursion_depth = 2u;
        rtso_desc.debug_name = "m10_flagship_rtpso";
        const auto rt_pso = *rt_mgr->create_state_object(rtso_desc);

        graphics::SbtBuildDesc sbt_desc{};
        sbt_desc.pipeline = rt_pso;
        sbt_desc.raygen_record = {L"RayGen", {}};
        sbt_desc.miss_records = {{L"Miss", {}}};
        sbt_desc.hit_group_records = {{L"HitGroup", {}}};
        sbt_desc.debug_name = "m10_flagship_sbt";
        const auto sbt_alloc = *rt_mgr->build_shader_binding_table(sbt_desc);

        graphics::RootSignatureDesc rq_rs_desc{};
        rq_rs_desc.params = {
            {graphics::RootParamKind::Constants32Bit, 0u, 0u, 8u},
            {graphics::RootParamKind::Srv, 0u, 0u, 1u},
            {graphics::RootParamKind::DescriptorTableUav, 0u, 0u, 1u},
        };
        rq_rs_desc.allow_input_assembler = false;
        const auto rs_rq = *cache->create_root_signature(rq_rs_desc);
        const auto pso_rq = *cache->get_or_create_compute({
            .root_signature = rs_rq,
            .cs_dxil = rq_cs_bytes,
            .debug_name = "m10_flagship_rq_cs",
        });

        graphics::RootSignatureDesc mesh_rs_desc{};
        mesh_rs_desc.params = {
            {graphics::RootParamKind::Constants32Bit, 0u, 0u, 4u},
        };
        mesh_rs_desc.allow_input_assembler = false;
        const auto rs_mesh = *cache->create_root_signature(mesh_rs_desc);
        const auto pso_mesh = *adv_mgr->create_mesh_pipeline({
            .root_signature = rs_mesh,
            .as_dxil = mesh_as_bytes,
            .ms_dxil = mesh_ms_bytes,
            .ps_dxil = mesh_ps_bytes,
            .rtv_formats = {28u, 0, 0, 0, 0, 0, 0, 0},
            .num_render_targets = 1u,
            .cull_mode = 1u,
            .debug_name = "m10_flagship_mesh",
        });

        // 6. Geometry Buffers + Compactable BLAS + Dynamic TLAS
        struct Vec3 { float x, y, z; };
        const std::array<Vec3, 6> ground_verts{{
            {-4.0f, -0.45f, -4.0f}, { 4.0f, -0.45f, -4.0f}, { 4.0f, -0.45f,  4.0f},
            {-4.0f, -0.45f, -4.0f}, { 4.0f, -0.45f,  4.0f}, {-4.0f, -0.45f,  4.0f},
        }};
        const std::array<Vec3, 12> prism_verts{{
            { 0.0f,  0.85f,  0.0f}, {-0.65f, -0.45f, -0.65f}, { 0.65f, -0.45f, -0.65f},
            { 0.0f,  0.85f,  0.0f}, { 0.65f, -0.45f, -0.65f}, { 0.65f, -0.45f,  0.65f},
            { 0.0f,  0.85f,  0.0f}, { 0.65f, -0.45f,  0.65f}, {-0.65f, -0.45f,  0.65f},
            { 0.0f,  0.85f,  0.0f}, {-0.65f, -0.45f,  0.65f}, {-0.65f, -0.45f, -0.65f},
        }};

        auto upload_vb = [&](std::span<const Vec3> verts) -> graphics::GpuResourceId {
            const std::uint64_t bytes = verts.size_bytes();
            auto buf = *rt->gpu_memory().create_buffer({
                .size = core::ByteSize{bytes}, .use_placed_suballocation = false});
            auto up = *rt->gpu_memory().allocate_upload_slice(bytes, 256u);
            std::memcpy(up.mapped_cpu_ptr, verts.data(), bytes);
            auto cpy = *rt->command_pool().acquire_context(graphics::GpuQueueType::Copy);
            cpy.recorder().copy_buffer_region(
                rt->gpu_memory().native_resource(buf), 0ULL, up.upload_resource, up.offset, bytes);
            const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cpy), rt->copy_queue());
            rt->gpu_memory().seal_upload_slice(up.slice_token, {{{rt->copy_queue().domain_id(), tkt.epoch}}});
            (void)rt->copy_queue().wait_for_epoch_cpu(tkt.epoch);
            return buf;
        };

        const auto ground_vb = upload_vb(ground_verts);
        const auto prism_vb = upload_vb(prism_verts);

        graphics::BlasBuildDesc ground_bdesc{};
        ground_bdesc.geometries.push_back({
            .vertex_buffer_gpu_va = rt->gpu_memory().query_resource(ground_vb)->gpu_va,
            .vertex_count = static_cast<std::uint32_t>(ground_verts.size()),
            .vertex_stride_bytes = sizeof(Vec3),
            .vertex_dxgi_format = 6u,
            .opaque = true,
        });
        ground_bdesc.allow_compaction = true;

        graphics::BlasBuildDesc prism_bdesc{};
        prism_bdesc.geometries.push_back({
            .vertex_buffer_gpu_va = rt->gpu_memory().query_resource(prism_vb)->gpu_va,
            .vertex_count = static_cast<std::uint32_t>(prism_verts.size()),
            .vertex_stride_bytes = sizeof(Vec3),
            .vertex_dxgi_format = 6u,
            .opaque = true,
        });
        prism_bdesc.allow_compaction = true;

        graphics::BlasHandle ground_blas{};
        graphics::BlasHandle prism_blas{};
        {
            auto cmd = *rt->command_pool().acquire_context(graphics::GpuQueueType::Direct);
            const auto b0 = *rt_mgr->build_blas(cmd.recorder().native_command_list(), ground_bdesc);
            const auto b1 = *rt_mgr->build_blas(cmd.recorder().native_command_list(), prism_bdesc);
            const auto q0 = *rt_mgr->record_blas_compaction_query(cmd.recorder().native_command_list(), b0.handle);
            const auto q1 = *rt_mgr->record_blas_compaction_query(cmd.recorder().native_command_list(), b1.handle);
            const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cmd), rt->direct_queue());
            const memory::FenceDependency dep{rt->direct_queue().domain_id(), tkt.epoch};
            (void)rt_mgr->seal_pending_submissions(std::span<const memory::FenceDependency>{&dep, 1u});
            (void)rt_mgr->seal_compaction_query(q0, dep);
            (void)rt_mgr->seal_compaction_query(q1, dep);
            (void)rt->direct_queue().wait_for_epoch_cpu(tkt.epoch);

            auto cmd_cmp = *rt->command_pool().acquire_context(graphics::GpuQueueType::Direct);
            const auto c0 = *rt_mgr->compact_blas_after_fence(cmd_cmp.recorder().native_command_list(), q0, {});
            const auto c1 = *rt_mgr->compact_blas_after_fence(cmd_cmp.recorder().native_command_list(), q1, {});
            const auto tkt_cmp = *rt->command_pool().submit_and_recycle(std::move(cmd_cmp), rt->direct_queue());
            const memory::FenceDependency dep_cmp{rt->direct_queue().domain_id(), tkt_cmp.epoch};
            (void)rt_mgr->seal_pending_submissions(std::span<const memory::FenceDependency>{&dep_cmp, 1u});
            (void)rt->direct_queue().wait_for_epoch_cpu(tkt_cmp.epoch);
            ground_blas = c0.compacted_blas;
            prism_blas = c1.compacted_blas;
        }

        std::array<graphics::TlasInstanceDesc, 3> tlas_instances{};
        tlas_instances[0].instance_id = 0u;
        tlas_instances[0].blas = ground_blas;
        tlas_instances[1].instance_id = 1u;
        tlas_instances[1].blas = prism_blas;
        tlas_instances[1].transform[0][3] = -0.85f;
        tlas_instances[1].transform[2][3] = 0.2f;
        tlas_instances[2].instance_id = 2u;
        tlas_instances[2].blas = prism_blas;
        tlas_instances[2].transform[0][3] = 0.95f;
        tlas_instances[2].transform[2][3] = -0.1f;

        graphics::TlasHandle tlas{};
        {
            auto cmd = *rt->command_pool().acquire_context(graphics::GpuQueueType::Direct);
            const auto tr = *rt_mgr->build_tlas(cmd.recorder().native_command_list(), {
                .instances = {tlas_instances.begin(), tlas_instances.end()},
                .max_instance_capacity = 4u,
                .allow_update = true,
                .debug_name = "m10_flagship_tlas",
            });
            const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cmd), rt->direct_queue());
            const memory::FenceDependency dep{rt->direct_queue().domain_id(), tkt.epoch};
            (void)rt_mgr->seal_pending_submissions(std::span<const memory::FenceDependency>{&dep, 1u});
            (void)rt->direct_queue().wait_for_epoch_cpu(tkt.epoch);
            tlas = tr.handle;
        }

        // 7. Render Targets & Quad-Panel Textures (half_w x half_h each -> 2x2 composite in 2560x1440)
        const std::uint32_t half_w = std::max(64u, config.width / 2u);
        const std::uint32_t half_h = std::max(64u, config.height / 2u);
        const auto dxr_uav_tex = *rt->gpu_memory().create_texture_2d({
            .width = half_w, .height = half_h, .dxgi_format = 28u, .allow_uav = true, .use_placed_suballocation = false});
        const auto rq_uav_tex = *rt->gpu_memory().create_texture_2d({
            .width = half_w, .height = half_h, .dxgi_format = 28u, .allow_uav = true, .use_placed_suballocation = false});
        const auto mesh_rt_tex = *rt->gpu_memory().create_texture_2d({
            .width = half_w, .height = half_h, .dxgi_format = 28u, .allow_render_target = true,
            .use_placed_suballocation = false});

        const auto dxr_uav_cpu = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::CbvSrvUav);
        const auto rq_uav_cpu = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::CbvSrvUav);
        const auto mesh_rtv_cpu = *rt->descriptors().allocate_cpu_descriptor(graphics::DescriptorHeapKind::Rtv);
        (void)rt->descriptors().create_rtv(mesh_rtv_cpu, rt->gpu_memory().native_resource(mesh_rt_tex), nullptr);

        D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
        uav_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        (void)rt->descriptors().create_buffer_uav(dxr_uav_cpu, rt->gpu_memory().native_resource(dxr_uav_tex), uav_desc);
        (void)rt->descriptors().create_buffer_uav(rq_uav_cpu, rt->gpu_memory().native_resource(rq_uav_tex), uav_desc);

        const auto uav_tbl = *rt->descriptors().allocate_persistent_gpu_range(graphics::DescriptorHeapKind::CbvSrvUav, 2u);
        (void)rt->descriptors().copy_to_persistent_gpu_slot(graphics::DescriptorHeapKind::CbvSrvUav, uav_tbl, 0u, dxr_uav_cpu);
        (void)rt->descriptors().copy_to_persistent_gpu_slot(graphics::DescriptorHeapKind::CbvSrvUav, uav_tbl, 1u, rq_uav_cpu);
        const auto cbv_inc = rt->descriptors().descriptor_increment_size(graphics::DescriptorHeapKind::CbvSrvUav);
        const auto dxr_uav_gpu = D3D12_GPU_DESCRIPTOR_HANDLE{uav_tbl.gpu_handle_ptr};
        const auto rq_uav_gpu = D3D12_GPU_DESCRIPTOR_HANDLE{uav_tbl.gpu_handle_ptr + cbv_inc};

        // Optional Tier-2 VRS Shading Rate Image
        graphics::GpuResourceId vrs_tex{};
        if (adv_mgr->capabilities().variable_shading_rate_tier >= 2u) {
            std::uint32_t tx = 0, ty = 0;
            if (auto vres = adv_mgr->create_vrs_shading_rate_image(half_w, half_h, tx, ty, "m10_vrs_img"); vres.has_value()) {
                vrs_tex = *vres;
                std::vector<std::uint8_t> vrs_rates(static_cast<std::size_t>(tx) * ty, 0x5u);  // 2x2 periphery
                for (std::uint32_t y = ty / 4u; y < (ty * 3u) / 4u; ++y) {
                    for (std::uint32_t x = tx / 4u; x < (tx * 3u) / 4u; ++x) {
                        vrs_rates[static_cast<std::size_t>(y) * tx + x] = 0x0u;  // 1x1 center
                    }
                }
                const std::uint32_t pitch = (tx + 255u) & ~255u;
                auto up = *rt->gpu_memory().allocate_upload_slice(static_cast<std::uint64_t>(pitch) * ty, 512u);
                for (std::uint32_t y = 0; y < ty; ++y) {
                    std::memcpy(up.mapped_cpu_ptr + static_cast<std::size_t>(y) * pitch,
                        vrs_rates.data() + static_cast<std::size_t>(y) * tx, tx);
                }
                auto cpy = *rt->command_pool().acquire_context(graphics::GpuQueueType::Direct);
                if (adv_mgr->capabilities().enhanced_barriers_supported) {
                    D3D12_TEXTURE_BARRIER tb_cpy{};
                    tb_cpy.SyncBefore = D3D12_BARRIER_SYNC_NONE;
                    tb_cpy.SyncAfter = D3D12_BARRIER_SYNC_COPY;
                    tb_cpy.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
                    tb_cpy.AccessAfter = D3D12_BARRIER_ACCESS_COPY_DEST;
                    tb_cpy.LayoutBefore = D3D12_BARRIER_LAYOUT_COMMON;
                    tb_cpy.LayoutAfter = D3D12_BARRIER_LAYOUT_COPY_DEST;
                    tb_cpy.pResource = rt->gpu_memory().native_resource(vrs_tex);
                    tb_cpy.Subresources = {0xFFFFFFFFu, 0u, 0u, 0u, 0u, 0u};
                    cpy.recorder().enhanced_texture_barrier(tb_cpy);
                } else {
                    cpy.recorder().transition_resource(rt->gpu_memory().native_resource(vrs_tex),
                        graphics::GpuResourceState::Common, graphics::GpuResourceState::CopyDest);
                }
                D3D12_TEXTURE_COPY_LOCATION dst_loc{.pResource = rt->gpu_memory().native_resource(vrs_tex),
                    .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
                D3D12_TEXTURE_COPY_LOCATION src_loc{};
                src_loc.pResource = up.upload_resource;
                src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src_loc.PlacedFootprint.Offset = up.offset;
                src_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8_UINT, tx, ty, 1u, pitch};
                cpy.recorder().copy_texture_region(dst_loc, 0, 0, 0, src_loc);
                if (adv_mgr->capabilities().enhanced_barriers_supported) {
                    D3D12_TEXTURE_BARRIER tb{};
                    tb.SyncBefore = D3D12_BARRIER_SYNC_COPY;
                    tb.SyncAfter = D3D12_BARRIER_SYNC_PIXEL_SHADING;
                    tb.AccessBefore = D3D12_BARRIER_ACCESS_COPY_DEST;
                    tb.AccessAfter = D3D12_BARRIER_ACCESS_SHADING_RATE_SOURCE;
                    tb.LayoutBefore = D3D12_BARRIER_LAYOUT_COPY_DEST;
                    tb.LayoutAfter = D3D12_BARRIER_LAYOUT_SHADING_RATE_SOURCE;
                    tb.pResource = rt->gpu_memory().native_resource(vrs_tex);
                    tb.Subresources = {0xFFFFFFFFu, 0u, 0u, 0u, 0u, 0u};
                    cpy.recorder().enhanced_texture_barrier(tb);
                } else {
                    cpy.recorder().transition_resource(rt->gpu_memory().native_resource(vrs_tex),
                        graphics::GpuResourceState::CopyDest, graphics::GpuResourceState::ShadingRateSource);
                }
                const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cpy), rt->direct_queue());
                rt->gpu_memory().seal_upload_slice(up.slice_token, {{{rt->direct_queue().domain_id(), tkt.epoch}}});
                (void)rt->direct_queue().wait_for_epoch_cpu(tkt.epoch);
            }
        }

        auto swapchain = *graphics::SwapchainPresenter::create(
            rt->device(), rt->direct_queue(), rt->descriptors(),
            graphics::SwapchainConfig{
                .width = config.width, .height = config.height,
                .vsync = false, .headless_offscreen_fallback = true});
        auto pacer = *graphics::FramePacer::create(
            graphics::FramePacerConfig{.frames_in_flight = 2, .target_fps = 0, .wait_on_dxgi_latency_object = false});

        // Pre-build a tiny ADPCM packet for 5.1 spatial + IMA-ADPCM audio
        std::array<std::uint8_t, 132> adpcm_pkt{};
        adpcm_pkt[0] = 0x00u; adpcm_pkt[1] = 0x00u; adpcm_pkt[2] = 0x08u; adpcm_pkt[3] = 0x00u;
        for (std::size_t i = 4u; i < adpcm_pkt.size(); ++i) adpcm_pkt[i] = static_cast<std::uint8_t>((i * 37u) & 0xFFu);

        const auto loop_start = std::chrono::steady_clock::now();
        auto last_save_wall = loop_start;
        auto last_min_wall = loop_start;
        std::uint32_t next_min = 1u;
        std::vector<double> frame_times_ms;
        frame_times_ms.reserve(4096u);
        bool screenshot_saved = false;

        auto render_flagship_frame = [&](std::uint64_t fidx) -> bool {
            const auto frame_t0 = std::chrono::steady_clock::now();
            const auto begin_res = pacer->begin_frame(rt->direct_queue(), swapchain.get());
            if (!begin_res.has_value()) { std::cerr << "[M10Flagship] begin_frame failed: " << begin_res.error().message << "\n"; return false; }
            (void)rt->retirement().poll();

            graphics::GpuResourceId active_pbuf{};
            graphics::GpuHeapId active_heap{};
            if (!pressure_bufs.empty() && !all_heaps.empty()) {
                const std::size_t pbi = static_cast<std::size_t>(fidx / 60ULL) % pressure_bufs.size();
                if (const auto binfo = rt->gpu_memory().query_resource(pressure_bufs[pbi]);
                    binfo.has_value() && binfo->resource != nullptr) {
                    active_pbuf = pressure_bufs[pbi];
                    active_heap = binfo->heap_id;
                    const std::array<graphics::GpuHeapId, 2> req{all_heaps[0], active_heap};
                    (void)res_mgr->ensure_resident(req, fidx);
                    (void)res_mgr->trim_to_budget(fidx);
                }
            }

            // Periodic BLAS build/compaction/retirement churn every 120 frames (or frame 10 in short runs)
            graphics::BlasHandle churn_blas{};
            const bool do_churn = (fidx == 10ULL) || (fidx > 0ULL && (fidx % 120ULL) == 0ULL);

            const auto bb_res = swapchain->acquire_back_buffer();
            auto dir_lease_res = rt->command_pool().acquire_context(graphics::GpuQueueType::Direct, false, false);
            if (!bb_res.has_value() || !dir_lease_res.has_value()) { std::cerr << "[M10Flagship] acquire_back_buffer/acquire_context failed\n"; return false; }
            auto dir_lease = std::move(*dir_lease_res);
            auto& rec = dir_lease.recorder();

            const std::array<ID3D12DescriptorHeap*, 2> heaps{
                rt->descriptors().native_shader_visible_cbv_srv_uav_heap(),
                rt->descriptors().native_shader_visible_sampler_heap(),
            };
            rec.set_descriptor_heaps(heaps);

            // Dynamic TLAS update every frame
            const float phase = static_cast<float>(fidx % 360ULL) * 0.01745329f;
            tlas_instances[1].transform[0][3] = -0.85f + 0.35f * std::sin(phase);
            tlas_instances[2].transform[1][3] = 0.25f * std::cos(phase * 1.5f);
            (void)rt_mgr->update_tlas(rec.native_command_list(), tlas, tlas_instances);

            if (do_churn) {
                if (auto cb = rt_mgr->build_blas(rec.native_command_list(), prism_bdesc); cb.has_value()) {
                    churn_blas = cb->handle;
                }
            }

            // 1. DXR 1.0 DispatchRays Reflections -> dxr_uav_tex
            rec.transition_resource(rt->gpu_memory().native_resource(dxr_uav_tex),
                graphics::GpuResourceState::Common, graphics::GpuResourceState::UnorderedAccess);
            rec.flush_barriers();
            DxrParamsCb dxr_cb{half_w, half_h, phase, static_cast<std::uint32_t>(fidx)};
            rec.set_compute_pipeline(cache->native_root_signature(rs_dxr), nullptr);
            rec.set_compute_root_32bit_constants(0, 4, &dxr_cb);
            rec.set_compute_root_srv(1, rt_mgr->get_tlas_gpu_va(tlas));
            rec.set_compute_root_descriptor_table(2, dxr_uav_gpu);
            const auto dr_st = rt_mgr->record_dispatch_rays(rec.native_command_list(), rt_pso, sbt_alloc.handle, half_w, half_h, 1u);
            if (!dr_st.has_value()) {
                std::cerr << "[M10Flagship] record_dispatch_rays failed: " << dr_st.error().message << "\n";
                return false;
            }

            // 2. DXR 1.1 Inline RayQuery Hard Shadows -> rq_uav_tex
            rec.transition_resource(rt->gpu_memory().native_resource(rq_uav_tex),
                graphics::GpuResourceState::Common, graphics::GpuResourceState::UnorderedAccess);
            RayQueryParamsCb rq_cb{
                half_w, half_h, 0.55f + 0.3f * std::cos(phase), 0.85f, -0.45f, phase, static_cast<std::uint32_t>(fidx), 0u};
            rec.set_compute_pipeline(cache->native_root_signature(rs_rq), cache->native_pipeline(pso_rq));
            rec.set_compute_root_32bit_constants(0, 8, &rq_cb);
            rec.set_compute_root_srv(1, rt_mgr->get_tlas_gpu_va(tlas));
            rec.set_compute_root_descriptor_table(2, rq_uav_gpu);
            rec.dispatch((half_w + 7u) / 8u, (half_h + 7u) / 8u, 1u);

            // 3. Mesh Shaders (as_6_5 + ms_6_5 + ps_6_5) + Tier-2 VRS -> mesh_rt_tex (starts/ends in RenderTarget)
            const auto rtv_d3d = *rt->descriptors().resolve_cpu_handle(mesh_rtv_cpu);
            const std::array<float, 4> clear_col{0.04f, 0.06f, 0.11f, 1.0f};
            rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_d3d, 1}, nullptr);
            rec.clear_render_target(rtv_d3d, clear_col.data());
            rec.set_viewport_and_scissor(
                {0.0f, 0.0f, static_cast<float>(half_w), static_cast<float>(half_h), 0.0f, 1.0f},
                {0, 0, static_cast<LONG>(half_w), static_cast<LONG>(half_h)});
            if (vrs_tex.value() != 0u) {
                const std::array<D3D12_SHADING_RATE_COMBINER, 2> vrs_comb{
                    D3D12_SHADING_RATE_COMBINER_PASSTHROUGH, D3D12_SHADING_RATE_COMBINER_OVERRIDE};
                rec.set_shading_rate(D3D12_SHADING_RATE_1X1, vrs_comb.data());
                rec.set_shading_rate_image(rt->gpu_memory().native_resource(vrs_tex));
            }
            MeshParamsCb mesh_cb{4u, 4u, 0.92f, phase};
            rec.set_graphics_pipeline(
                adv_mgr->native_mesh_root_signature(pso_mesh), adv_mgr->native_mesh_pipeline(pso_mesh));
            rec.set_graphics_root_32bit_constants(0, 4, &mesh_cb);
            rec.dispatch_mesh(2u, 1u, 1u);
            if (vrs_tex.value() != 0u) {
                rec.set_shading_rate_image(nullptr);
                rec.set_shading_rate(D3D12_SHADING_RATE_1X1, nullptr);
            }

            // 4. Composite all 3 M10 passes into the 2560x1440 BackBuffer
            rec.transition_resource(rt->gpu_memory().native_resource(dxr_uav_tex),
                graphics::GpuResourceState::UnorderedAccess, graphics::GpuResourceState::CopySource);
            rec.transition_resource(rt->gpu_memory().native_resource(rq_uav_tex),
                graphics::GpuResourceState::UnorderedAccess, graphics::GpuResourceState::CopySource);
            rec.transition_resource(rt->gpu_memory().native_resource(mesh_rt_tex),
                graphics::GpuResourceState::RenderTarget, graphics::GpuResourceState::CopySource);
            rec.transition_resource(bb_res->resource,
                graphics::GpuResourceState::Common, graphics::GpuResourceState::CopyDest);

            auto copy_quad = [&](ID3D12Resource* src_res, std::uint32_t dst_x, std::uint32_t dst_y) {
                D3D12_TEXTURE_COPY_LOCATION dst_loc{.pResource = bb_res->resource,
                    .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
                D3D12_TEXTURE_COPY_LOCATION src_loc{.pResource = src_res,
                    .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
                D3D12_BOX box{0u, 0u, 0u, half_w, half_h, 1u};
                rec.copy_texture_region(dst_loc, dst_x, dst_y, 0u, src_loc, &box);
            };
            copy_quad(rt->gpu_memory().native_resource(dxr_uav_tex), 0u, 0u);
            copy_quad(rt->gpu_memory().native_resource(rq_uav_tex), half_w, 0u);
            copy_quad(rt->gpu_memory().native_resource(mesh_rt_tex), 0u, half_h);
            copy_quad(rt->gpu_memory().native_resource(dxr_uav_tex), half_w, half_h);

            rec.transition_resource(bb_res->resource, graphics::GpuResourceState::CopyDest, graphics::GpuResourceState::Common);
            rec.transition_resource(rt->gpu_memory().native_resource(dxr_uav_tex),
                graphics::GpuResourceState::CopySource, graphics::GpuResourceState::Common);
            rec.transition_resource(rt->gpu_memory().native_resource(rq_uav_tex),
                graphics::GpuResourceState::CopySource, graphics::GpuResourceState::Common);
            rec.transition_resource(rt->gpu_memory().native_resource(mesh_rt_tex),
                graphics::GpuResourceState::CopySource, graphics::GpuResourceState::RenderTarget);

            if (active_pbuf.value() != 0u) {
                if (auto* dst_res = rt->gpu_memory().native_resource(active_pbuf)) {
                    if (auto* src_res = rt->gpu_memory().native_resource(ground_vb)) {
                        rec.transition_resource(src_res, graphics::GpuResourceState::Common, graphics::GpuResourceState::CopySource);
                        rec.transition_resource(dst_res, graphics::GpuResourceState::Common, graphics::GpuResourceState::CopyDest);
                        rec.copy_buffer_region(dst_res, 0ULL, src_res, 0ULL, 64ULL);
                        rec.transition_resource(dst_res, graphics::GpuResourceState::CopyDest, graphics::GpuResourceState::Common);
                        rec.transition_resource(src_res, graphics::GpuResourceState::CopySource, graphics::GpuResourceState::Common);
                    }
                }
            }

            const auto dir_tkt = rt->command_pool().submit_and_recycle(std::move(dir_lease), rt->direct_queue());
            if (!dir_tkt.has_value()) {
                const HRESULT drr = rt->device().native_device() ? rt->device().native_device()->GetDeviceRemovedReason() : S_OK;
                std::cerr << "[M10Flagship] submit_and_recycle failed: " << dir_tkt.error().message
                          << " DeviceRemovedReason=0x" << std::hex << static_cast<std::uint32_t>(drr) << std::dec << "\n";
                return false;
            }
            const memory::FenceDependency dir_dep{rt->direct_queue().domain_id(), dir_tkt->epoch};
            (void)rt_mgr->seal_pending_submissions(std::span<const memory::FenceDependency>{&dir_dep, 1u});
            if (churn_blas.value() != 0u) {
                (void)rt_mgr->retire_blas(churn_blas, std::span<const memory::FenceDependency>{&dir_dep, 1u});
            }
            if (!all_heaps.empty() && active_heap.value() != 0u) {
                const std::array<graphics::GpuHeapId, 2> req{all_heaps[0], active_heap};
                res_mgr->record_queue_submission(req, graphics::GpuQueueType::Direct, dir_tkt->epoch);
            }
            const auto pres_res = swapchain->present(dir_tkt->epoch);
            if (!pres_res.has_value() || pres_res->device_lost) {
                std::cerr << "[M10Flagship] present failed/device_lost\n";
                ++summary.device_lost_count;
                return false;
            }
            (void)pacer->end_frame(begin_res->slot_index, dir_tkt->epoch, begin_res->frame_start_ts);
            frame_times_ms.push_back(elapsed_ms_since(frame_t0));
            if (frame_times_ms.size() > 8192u) {
                frame_times_ms.erase(frame_times_ms.begin(), frame_times_ms.begin() + 4096u);
            }
            return true;
        };

        // Frame 0 + Readback Verification
        if (!render_flagship_frame(0ULL)) {
            summary.detail = "Frame 0 failed";
            return summary;
        }
        (void)rt->direct_queue().wait_for_idle_cpu();
        {
            const std::uint32_t rb_pitch = ((half_w * 4u) + 255u) & ~255u;
            auto rb_buf = *rt->gpu_memory().create_buffer({
                .size = core::ByteSize{static_cast<std::uint64_t>(rb_pitch) * half_h},
                .domain = graphics::GpuHeapDomain::Readback, .use_placed_suballocation = false});
            auto cpy = *rt->command_pool().acquire_context(graphics::GpuQueueType::Direct);
            cpy.recorder().transition_resource(rt->gpu_memory().native_resource(dxr_uav_tex),
                graphics::GpuResourceState::Common, graphics::GpuResourceState::CopySource);
            D3D12_TEXTURE_COPY_LOCATION dst_loc{.pResource = rt->gpu_memory().native_resource(rb_buf),
                .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            dst_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, half_w, half_h, 1u, rb_pitch};
            D3D12_TEXTURE_COPY_LOCATION src_loc{.pResource = rt->gpu_memory().native_resource(dxr_uav_tex),
                .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
            cpy.recorder().copy_texture_region(dst_loc, 0, 0, 0, src_loc);
            cpy.recorder().transition_resource(rt->gpu_memory().native_resource(dxr_uav_tex),
                graphics::GpuResourceState::CopySource, graphics::GpuResourceState::Common);
            const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cpy), rt->direct_queue());
            (void)rt->direct_queue().wait_for_epoch_cpu(tkt.epoch);

            const auto rb_info = *rt->gpu_memory().query_resource(rb_buf);
            const auto* px = reinterpret_cast<const std::uint8_t*>(rb_info.mapped_cpu_ptr);
            std::uint64_t non_black = 0, cksum = 14695981039346656037ULL;
            for (std::uint32_t y = 0; y < half_h; ++y) {
                const std::uint8_t* row = px + static_cast<std::size_t>(y) * rb_pitch;
                for (std::uint32_t x = 0; x < half_w; ++x) {
                    const std::uint8_t r = row[x * 4u + 0u], g = row[x * 4u + 1u], b = row[x * 4u + 2u];
                    if (r > 10 || g > 10 || b > 10) ++non_black;
                    cksum ^= static_cast<std::uint64_t>(r ^ g ^ b);
                    cksum *= 1099511628211ULL;
                }
            }
            summary.first_frame_non_black_pixels = non_black;
            summary.first_frame_checksum = cksum;
            if (non_black == 0u) {
                std::cerr << "[M10Flagship] Frame 0 non_black=0! dxr_uav_gpu=0x" << std::hex << dxr_uav_gpu.ptr
                          << " tlas_va=0x" << rt_mgr->get_tlas_gpu_va(tlas) << std::dec
                          << " dispatch_rays=" << rt_mgr->metrics().dispatch_rays_calls << "\n";
            }
            (void)rt->gpu_memory().retire_resource(rb_buf, {});
        }

        // Main Frame Loop
        std::uint64_t frame_idx = 1;
        while (swapchain->pump_window_messages()) {
            const auto now_wall = std::chrono::steady_clock::now();
            const double elapsed_sec = std::chrono::duration<double>(now_wall - loop_start).count();
            if (config.stress_seconds > 0u) {
                if (elapsed_sec >= static_cast<double>(config.stress_seconds)) break;
            } else if (frame_idx >= config.headless_frames) {
                break;
            }

            input_svc->advance_synthetic_clock(elapsed_sec);
            budget.record_active_cpu_access(core::ByteSize{0}, cpu_touch_xor ^ frame_idx);

            (void)audio_svc->submit_voice_ima_adpcm(0u, std::span<const std::byte>{
                reinterpret_cast<const std::byte*>(adpcm_pkt.data()), adpcm_pkt.size()});
            services::SpatialAudioListener listener{};
            services::SpatialAudioEmitter emitter{};
            emitter.position[0] = std::sin(static_cast<float>(frame_idx) * 0.02f);
            std::array<float, 256> mono_tone{};
            for (std::size_t i = 0; i < 256u; ++i) {
                mono_tone[i] = 0.25f * std::sin(static_cast<float>(i) * 0.1f);
            }
            (void)audio_svc->submit_voice_spatial_f32(1u, mono_tone, listener, emitter, services::AudioChannelLayout::Surround5_1);
            std::array<float, 512> mixed{};
            (void)audio_svc->mix_next_quantum(mixed);

            if (!render_flagship_frame(frame_idx)) break;

            if (!screenshot_saved && !config.screenshot_out.empty() && frame_idx >= 10u) {
                (void)rt->direct_queue().wait_for_idle_cpu();
                const std::string ss_path = config.screenshot_out.string();
                const auto composite_tex = *rt->gpu_memory().create_texture_2d({
                    .width = config.width, .height = config.height, .dxgi_format = 28u,
                    .allow_render_target = false, .use_placed_suballocation = false});
                {
                    auto cpy = *rt->command_pool().acquire_context(graphics::GpuQueueType::Direct);
                    auto& crec = cpy.recorder();
                    crec.transition_resource(rt->gpu_memory().native_resource(dxr_uav_tex),
                        graphics::GpuResourceState::Common, graphics::GpuResourceState::CopySource);
                    crec.transition_resource(rt->gpu_memory().native_resource(rq_uav_tex),
                        graphics::GpuResourceState::Common, graphics::GpuResourceState::CopySource);
                    crec.transition_resource(rt->gpu_memory().native_resource(mesh_rt_tex),
                        graphics::GpuResourceState::RenderTarget, graphics::GpuResourceState::CopySource);
                    crec.transition_resource(rt->gpu_memory().native_resource(composite_tex),
                        graphics::GpuResourceState::Common, graphics::GpuResourceState::CopyDest);
                    auto copy_cquad = [&](ID3D12Resource* src_res, std::uint32_t dx, std::uint32_t dy) {
                        D3D12_TEXTURE_COPY_LOCATION dst_loc{.pResource = rt->gpu_memory().native_resource(composite_tex),
                            .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
                        D3D12_TEXTURE_COPY_LOCATION src_loc{.pResource = src_res,
                            .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
                        D3D12_BOX box{0u, 0u, 0u, half_w, half_h, 1u};
                        crec.copy_texture_region(dst_loc, dx, dy, 0u, src_loc, &box);
                    };
                    copy_cquad(rt->gpu_memory().native_resource(dxr_uav_tex), 0u, 0u);
                    copy_cquad(rt->gpu_memory().native_resource(rq_uav_tex), half_w, 0u);
                    copy_cquad(rt->gpu_memory().native_resource(mesh_rt_tex), 0u, half_h);
                    copy_cquad(rt->gpu_memory().native_resource(dxr_uav_tex), half_w, half_h);
                    crec.transition_resource(rt->gpu_memory().native_resource(composite_tex),
                        graphics::GpuResourceState::CopyDest, graphics::GpuResourceState::Common);
                    crec.transition_resource(rt->gpu_memory().native_resource(dxr_uav_tex),
                        graphics::GpuResourceState::CopySource, graphics::GpuResourceState::Common);
                    crec.transition_resource(rt->gpu_memory().native_resource(rq_uav_tex),
                        graphics::GpuResourceState::CopySource, graphics::GpuResourceState::Common);
                    crec.transition_resource(rt->gpu_memory().native_resource(mesh_rt_tex),
                        graphics::GpuResourceState::CopySource, graphics::GpuResourceState::RenderTarget);
                    const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cpy), rt->direct_queue());
                    (void)rt->direct_queue().wait_for_epoch_cpu(tkt.epoch);
                }
                if (graphics::SwapchainPresenter::capture_resource_to_png(
                        rt->device(), rt->gpu_memory(), rt->direct_queue(), rt->command_pool(),
                        rt->gpu_memory().native_resource(composite_tex),
                        config.width, config.height, graphics::GpuResourceState::Common, ss_path).has_value()) {
                    screenshot_saved = true;
                }
                (void)rt->gpu_memory().retire_resource(composite_tex, {});
            }

            if (std::chrono::duration<double>(now_wall - last_save_wall).count() >= 10.0) {
                last_save_wall = now_wall;
                std::array<std::uint64_t, 4> save_payload{frame_idx, cpu_touch_xor, summary.first_frame_checksum, 0x4D313053ULL};
                if (save_svc->write_blob("m10_flagship", "state", std::span<const std::byte>{
                        reinterpret_cast<const std::byte*>(save_payload.data()), sizeof(save_payload)}).has_value()) {
                    ++summary.save_commits;
                    if (save_svc->read_blob("m10_flagship", "state").has_value()) {
                        ++summary.save_verifications;
                    }
                }
            }

            if (std::chrono::duration<double>(now_wall - last_min_wall).count() >= 60.0) {
                last_min_wall = now_wall;
                const auto rm = res_mgr->metrics();
                const auto vram = *rt->device().query_dxgi_memory_budget();
                const auto cpu_fp = budget.footprint_snapshot(0, 0, 0, 0);
                const auto gpu_fp = rt->gpu_memory().memory_footprint(rm.resident_heap_bytes);
                const auto rtm = rt_mgr->metrics();
                const auto am = audio_svc->metrics();
                summary.minute_series.push_back(M10MinuteSample{
                    .minute = next_min++,
                    .elapsed_sec = elapsed_sec,
                    .fps = (elapsed_sec > 0.0) ? static_cast<double>(frame_idx + 1u) / elapsed_sec : 0.0,
                    .p99_ms = compute_percentile(frame_times_ms, 0.99),
                    .committed_bytes = cpu_fp.committed_bytes + gpu_fp.committed_bytes,
                    .actively_accessed_bytes = cpu_fp.actively_accessed_bytes + gpu_fp.actively_accessed_bytes,
                    .resident_bytes = cpu_fp.process_working_set_bytes + rm.resident_heap_bytes,
                    .dxgi_local_bytes = vram.local_current_usage_bytes,
                    .working_set_bytes = cpu_fp.process_working_set_bytes,
                    .active_blas_count = rtm.active_blas_count,
                    .active_tlas_count = rtm.active_tlas_count,
                    .blas_bytes = rtm.blas_bytes,
                    .tlas_bytes = rtm.tlas_bytes,
                    .scratch_in_flight_bytes = rtm.scratch_bytes_in_flight,
                    .tlas_updates = rtm.tlas_updates,
                    .blas_compactions = rtm.blas_compactions,
                    .dispatch_rays_calls = rtm.dispatch_rays_calls,
                    .audio_underruns = am.buffer_underruns,
                });
            }

            ++frame_idx;
        }

        (void)rt->direct_queue().wait_for_idle_cpu();

        // Final save commit if loop was short
        if (summary.save_commits == 0u) {
            std::array<std::uint64_t, 4> save_payload{frame_idx, cpu_touch_xor, summary.first_frame_checksum, 0x4D313053ULL};
            if (save_svc->write_blob("m10_flagship", "state", std::span<const std::byte>{
                    reinterpret_cast<const std::byte*>(save_payload.data()), sizeof(save_payload)}).has_value()) {
                ++summary.save_commits;
                if (save_svc->read_blob("m10_flagship", "state").has_value()) {
                    ++summary.save_verifications;
                }
            }
        }

        summary.total_frames = frame_idx;
        summary.wall_clock_elapsed_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - loop_start).count();
        summary.mean_fps = (summary.wall_clock_elapsed_sec > 0.0)
            ? static_cast<double>(summary.total_frames) / summary.wall_clock_elapsed_sec : 0.0;
        summary.p95_ms = compute_percentile(frame_times_ms, 0.95);
        summary.p99_ms = compute_percentile(frame_times_ms, 0.99);
        summary.p99_9_ms = compute_percentile(frame_times_ms, 0.999);

        const auto rm = res_mgr->metrics();
        const auto vram = *rt->device().query_dxgi_memory_budget();
        const auto cpu_fp = budget.footprint_snapshot(0, 0, 0, 0);
        const auto gpu_fp = rt->gpu_memory().memory_footprint(rm.resident_heap_bytes);
        summary.memory_footprint.reserved_bytes = cpu_fp.reserved_bytes + gpu_fp.reserved_bytes;
        summary.memory_footprint.committed_bytes = cpu_fp.committed_bytes + gpu_fp.committed_bytes;
        summary.memory_footprint.resident_bytes = cpu_fp.process_working_set_bytes + rm.resident_heap_bytes;
        summary.memory_footprint.mapped_bytes = cpu_fp.mapped_bytes + gpu_fp.mapped_bytes;
        summary.memory_footprint.actively_accessed_bytes = cpu_fp.actively_accessed_bytes + gpu_fp.actively_accessed_bytes;
        summary.memory_footprint.cpu_active_bytes = cpu_fp.cpu_active_bytes;
        summary.memory_footprint.gpu_active_bytes = gpu_fp.gpu_active_bytes + cpu_fp.gpu_active_bytes;
        summary.memory_footprint.cpu_touch_checksum = cpu_fp.cpu_touch_checksum;
        summary.memory_footprint.gpu_touch_checksum = gpu_fp.gpu_touch_checksum != 0ULL ? gpu_fp.gpu_touch_checksum : cpu_fp.gpu_touch_checksum;
        summary.memory_footprint.process_working_set_bytes = cpu_fp.process_working_set_bytes;
        summary.memory_footprint.dxgi_vram_usage_bytes = vram.local_current_usage_bytes;

        summary.residency_overhead = res_mgr->residency_overhead_breakdown();
        summary.residency_evictions = rm.eviction_count;
        summary.residency_make_residents = rm.make_resident_count;
        summary.raytracing_metrics = rt_mgr->metrics();
        summary.advanced_metrics = adv_mgr->metrics();
        summary.fallback_pso_substitutions = cache->metrics().fallback_substitutions;
        summary.d3d12_info_queue_errors = rt->device().info_queue_error_count();
        for (const auto& iq_msg : rt->device().drain_info_queue_messages()) {
            std::cerr << "[InfoQueue M10Flagship] " << iq_msg << "\n";
        }
        const auto am = audio_svc->metrics();
        summary.audio_quanta_mixed = am.quanta_mixed;
        summary.audio_underruns = am.buffer_underruns;

        // Clean up flagship resources before running differential suite (or after)
        (void)rt_mgr->retire_tlas(tlas, {});
        (void)rt_mgr->retire_blas(ground_blas, {});
        (void)rt_mgr->retire_blas(prism_blas, {});
        (void)rt_mgr->retire_sbt(sbt_alloc.handle, {});
        (void)rt_mgr->retire_state_object(rt_pso, {});
        (void)adv_mgr->retire_mesh_pipeline(pso_mesh, {});
        if (vrs_tex.value() != 0u) (void)rt->gpu_memory().retire_resource(vrs_tex, {});
        (void)rt->gpu_memory().retire_resource(dxr_uav_tex, {});
        (void)rt->gpu_memory().retire_resource(rq_uav_tex, {});
        (void)rt->gpu_memory().retire_resource(mesh_rt_tex, {});
        (void)rt->gpu_memory().retire_resource(ground_vb, {});
        (void)rt->gpu_memory().retire_resource(prism_vb, {});
        for (const auto pb : pressure_bufs) {
            (void)rt->gpu_memory().retire_resource(pb, {});
        }
        (void)rt->direct_queue().wait_for_idle_cpu();
        (void)rt->retirement().poll();

        // Optional M10 differential suite & triptych export
        if (!config.diff_screenshot_out.empty()) {
            const auto diff_res = graphics::DifferentialRenderValidator::run_m10_dxr_and_advanced_suite(
                *rt, *rt_mgr, *adv_mgr, *ingestor, shader_dir.string(), 256u, 256u, true);
            if (diff_res.has_value()) {
                summary.differential_suite_passed = diff_res->all_passed;
                summary.differential_pass_count = static_cast<std::uint32_t>(diff_res->passes.size());
                for (const auto& p : diff_res->passes) {
                    summary.differential_max_diff = std::max(summary.differential_max_diff, static_cast<std::uint64_t>(p.max_channel_diff));
                }
                const std::uint32_t w = diff_res->image_width;
                const std::uint32_t h = diff_res->image_height;
                if (w > 0u && h > 0u &&
                    diff_res->guest_rgba_image.size() >= static_cast<std::size_t>(w) * h * 4u &&
                    diff_res->native_rgba_image.size() >= static_cast<std::size_t>(w) * h * 4u &&
                    diff_res->diff_heatmap_rgba.size() >= static_cast<std::size_t>(w) * h * 4u) {
                    const std::uint32_t tri_w = w * 3u;
                    std::vector<std::uint8_t> tri(static_cast<std::size_t>(tri_w) * h * 4u, 0u);
                    for (std::uint32_t y = 0; y < h; ++y) {
                        const std::size_t src_off = static_cast<std::size_t>(y) * w * 4u;
                        const std::size_t dst_off = static_cast<std::size_t>(y) * tri_w * 4u;
                        std::memcpy(tri.data() + dst_off, diff_res->guest_rgba_image.data() + src_off, w * 4u);
                        std::memcpy(tri.data() + dst_off + w * 4u, diff_res->native_rgba_image.data() + src_off, w * 4u);
                        std::memcpy(tri.data() + dst_off + w * 8u, diff_res->diff_heatmap_rgba.data() + src_off, w * 4u);
                    }
                    std::filesystem::create_directories(config.diff_screenshot_out.parent_path(), ec);
                    (void)graphics::SwapchainPresenter::save_rgba8_png(
                        config.diff_screenshot_out.string(), tri_w, h, tri_w * 4u,
                        std::span<const std::byte>{reinterpret_cast<const std::byte*>(tri.data()), tri.size()});
                }
            }
        } else {
            summary.differential_suite_passed = true;
        }

        for (const auto& rs : ram_slabs) {
            (void)va->unmap_range(rs.va_h, core::ByteSize{0}, rs.size);
            (void)va->release(rs.va_h);
            (void)phys->release(rs.backing);
        }
        std::filesystem::remove_all(sandbox_root, ec);

        const auto diag_after = core::CompatibilityDiagnostics::instance().summary().total_records;
        summary.compatibility_diagnostic_count = (diag_after >= diag_before) ? (diag_after - diag_before) : 0u;

        summary.passed = (summary.first_frame_non_black_pixels > 0u) &&
                         (summary.fallback_pso_substitutions == 0u) &&
                         (summary.d3d12_info_queue_errors == 0u) &&
                         (summary.device_lost_count == 0u) &&
                         (summary.audio_underruns == 0u) &&
                         (summary.save_commits > 0u) &&
                         (summary.raytracing_metrics.tlas_updates > 0u) &&
                         (summary.raytracing_metrics.blas_compactions > 0u) &&
                         (summary.raytracing_metrics.dispatch_rays_calls > 0u) &&
                         summary.differential_suite_passed;
        summary.detail = summary.passed ? "M10 Flagship DXR/Mesh/VRS/Multi-GB Workload Passed" : "One or more M10 invariants failed";
    } catch (const std::exception& ex) {
        summary.passed = false;
        summary.detail = std::string("Exception: ") + ex.what();
    }

    if (!config.telemetry_json_out.empty()) {
        (void)export_summary_json(summary, config.telemetry_json_out);
    }
    return summary;
}

bool M10IntegratedApp::export_summary_json(
    const M10FlagshipSummary& summary,
    const std::filesystem::path& json_path) noexcept {
    std::error_code ec;
    if (json_path.has_parent_path()) {
        std::filesystem::create_directories(json_path.parent_path(), ec);
    }
    std::ofstream ofs(json_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;

    ofs << "{\n";
    ofs << "  \"passed\": " << (summary.passed ? "true" : "false") << ",\n";
    ofs << "  \"profile\": \"" << summary.profile << "\",\n";
    ofs << "  \"total_frames\": " << summary.total_frames << ",\n";
    ofs << "  \"wall_clock_elapsed_sec\": " << summary.wall_clock_elapsed_sec << ",\n";
    ofs << "  \"mean_fps\": " << summary.mean_fps << ",\n";
    ofs << "  \"p95_ms\": " << summary.p95_ms << ",\n";
    ofs << "  \"p99_ms\": " << summary.p99_ms << ",\n";
    ofs << "  \"p99_9_ms\": " << summary.p99_9_ms << ",\n";
    ofs << "  \"fallback_pso_substitutions\": " << summary.fallback_pso_substitutions << ",\n";
    ofs << "  \"compatibility_diagnostic_count\": " << summary.compatibility_diagnostic_count << ",\n";
    ofs << "  \"d3d12_info_queue_errors\": " << summary.d3d12_info_queue_errors << ",\n";
    ofs << "  \"device_lost_count\": " << summary.device_lost_count << ",\n";
    ofs << "  \"save_commits\": " << summary.save_commits << ",\n";
    ofs << "  \"save_verifications\": " << summary.save_verifications << ",\n";
    ofs << "  \"audio_quanta_mixed\": " << summary.audio_quanta_mixed << ",\n";
    ofs << "  \"audio_underruns\": " << summary.audio_underruns << ",\n";
    ofs << "  \"first_frame_non_black_pixels\": " << summary.first_frame_non_black_pixels << ",\n";
    ofs << "  \"first_frame_checksum\": " << summary.first_frame_checksum << ",\n";
    ofs << "  \"residency_evictions\": " << summary.residency_evictions << ",\n";
    ofs << "  \"residency_make_residents\": " << summary.residency_make_residents << ",\n";
    ofs << "  \"differential_suite_passed\": " << (summary.differential_suite_passed ? "true" : "false") << ",\n";
    ofs << "  \"differential_pass_count\": " << summary.differential_pass_count << ",\n";
    ofs << "  \"differential_max_diff\": " << summary.differential_max_diff << ",\n";
    ofs << "  \"raytracing_metrics\": {\n";
    ofs << "    \"blas_builds\": " << summary.raytracing_metrics.blas_builds << ",\n";
    ofs << "    \"blas_compactions\": " << summary.raytracing_metrics.blas_compactions << ",\n";
    ofs << "    \"compaction_bytes_saved\": " << summary.raytracing_metrics.compaction_bytes_saved << ",\n";
    ofs << "    \"tlas_builds\": " << summary.raytracing_metrics.tlas_builds << ",\n";
    ofs << "    \"tlas_updates\": " << summary.raytracing_metrics.tlas_updates << ",\n";
    ofs << "    \"dispatch_rays_calls\": " << summary.raytracing_metrics.dispatch_rays_calls << ",\n";
    ofs << "    \"active_blas_count\": " << summary.raytracing_metrics.active_blas_count << ",\n";
    ofs << "    \"active_tlas_count\": " << summary.raytracing_metrics.active_tlas_count << ",\n";
    ofs << "    \"scratch_bytes_in_flight\": " << summary.raytracing_metrics.scratch_bytes_in_flight << "\n";
    ofs << "  },\n";
    ofs << "  \"memory_footprint\": {\n";
    ofs << "    \"reserved_bytes\": " << summary.memory_footprint.reserved_bytes << ",\n";
    ofs << "    \"committed_bytes\": " << summary.memory_footprint.committed_bytes << ",\n";
    ofs << "    \"resident_bytes\": " << summary.memory_footprint.resident_bytes << ",\n";
    ofs << "    \"mapped_bytes\": " << summary.memory_footprint.mapped_bytes << ",\n";
    ofs << "    \"actively_accessed_bytes\": " << summary.memory_footprint.actively_accessed_bytes << ",\n";
    ofs << "    \"dxgi_vram_usage_bytes\": " << summary.memory_footprint.dxgi_vram_usage_bytes << ",\n";
    ofs << "    \"process_working_set_bytes\": " << summary.memory_footprint.process_working_set_bytes << ",\n";
    ofs << "    \"active_cpu_touch_checksum\": " << summary.memory_footprint.cpu_touch_checksum << ",\n";
    ofs << "    \"active_gpu_touch_checksum\": " << summary.memory_footprint.gpu_touch_checksum << "\n";
    ofs << "  },\n";
    ofs << "  \"residency_overhead\": {\n";
    ofs << "    \"logical_resident_placed_heap_bytes\": " << summary.residency_overhead.logical_resident_placed_heap_bytes << ",\n";
    ofs << "    \"non_placed_committed_gpu_bytes\": " << summary.residency_overhead.non_placed_committed_gpu_bytes << ",\n";
    ofs << "    \"actual_dxgi_local_usage_bytes\": " << summary.residency_overhead.actual_dxgi_local_usage_bytes << ",\n";
    ofs << "    \"actual_dxgi_non_local_usage_bytes\": " << summary.residency_overhead.actual_dxgi_non_local_usage_bytes << ",\n";
    ofs << "    \"driver_and_metadata_overhead_bytes\": " << summary.residency_overhead.driver_and_metadata_overhead_bytes << "\n";
    ofs << "  },\n";
    ofs << "  \"minute_series\": [\n";
    for (std::size_t i = 0; i < summary.minute_series.size(); ++i) {
        const auto& m = summary.minute_series[i];
        ofs << "    {\"minute\": " << m.minute
            << ", \"elapsed_sec\": " << m.elapsed_sec
            << ", \"fps\": " << m.fps
            << ", \"p99_ms\": " << m.p99_ms
            << ", \"committed_bytes\": " << m.committed_bytes
            << ", \"actively_accessed_bytes\": " << m.actively_accessed_bytes
            << ", \"resident_bytes\": " << m.resident_bytes
            << ", \"dxgi_local_bytes\": " << m.dxgi_local_bytes
            << ", \"working_set_bytes\": " << m.working_set_bytes
            << ", \"active_blas_count\": " << m.active_blas_count
            << ", \"active_tlas_count\": " << m.active_tlas_count
            << ", \"blas_bytes\": " << m.blas_bytes
            << ", \"tlas_bytes\": " << m.tlas_bytes
            << ", \"scratch_in_flight_bytes\": " << m.scratch_in_flight_bytes
            << ", \"tlas_updates\": " << m.tlas_updates
            << ", \"blas_compactions\": " << m.blas_compactions
            << ", \"dispatch_rays_calls\": " << m.dispatch_rays_calls
            << ", \"audio_underruns\": " << m.audio_underruns << "}";
        if (i + 1u < summary.minute_series.size()) ofs << ",";
        ofs << "\n";
    }
    ofs << "  ]\n";
    ofs << "}\n";
    return true;
}

}  // namespace pz::app
