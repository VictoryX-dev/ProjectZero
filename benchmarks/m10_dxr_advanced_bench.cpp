// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d12.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "pz/core/time.hpp"
#include "pz/graphics/advanced_graphics.hpp"
#include "pz/graphics/differential_validator.hpp"
#include "pz/graphics/dxil_ingestion.hpp"
#include "pz/graphics/gpu_residency.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/raytracing.hpp"
#include "pz/graphics/shader_translation.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"

using namespace pz;
using namespace pz::core;
using namespace pz::graphics;
using namespace pz::memory;

namespace {

std::string cpu_brand_string() {
    int info[4]{};
    char brand[64]{};
    __cpuid(info, 0x80000000);
    if (static_cast<unsigned int>(info[0]) >= 0x80000004u) {
        __cpuid(reinterpret_cast<int*>(brand), 0x80000002);
        __cpuid(reinterpret_cast<int*>(brand + 16), 0x80000003);
        __cpuid(reinterpret_cast<int*>(brand + 32), 0x80000004);
    }
    std::string s(brand);
    while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

double bytes_to_mib(std::uint64_t b) noexcept { return static_cast<double>(b) / (1024.0 * 1024.0); }
double bytes_to_gib(std::uint64_t b) noexcept { return static_cast<double>(b) / (1024.0 * 1024.0 * 1024.0); }
double bytes_to_gb_dec(std::uint64_t b) noexcept { return static_cast<double>(b) / 1'000'000'000.0; }

struct DistStats {
    double mean_ns{0.0};
    double p50_ns{0.0};
    double p95_ns{0.0};
    double p99_ns{0.0};
};

DistStats compute_dist(std::vector<std::uint64_t> s) {
    DistStats d{};
    if (s.empty()) return d;
    std::sort(s.begin(), s.end());
    double sum = 0.0;
    for (auto v : s) sum += static_cast<double>(v);
    d.mean_ns = sum / static_cast<double>(s.size());
    auto pct = [&](double p) {
        return static_cast<double>(s[static_cast<std::size_t>(p * static_cast<double>(s.size() - 1u))]);
    };
    d.p50_ns = pct(0.50);
    d.p95_ns = pct(0.95);
    d.p99_ns = pct(0.99);
    return d;
}

std::uint32_t f_bits(float v) noexcept {
    std::uint32_t u = 0;
    std::memcpy(&u, &v, 4);
    return u;
}

constexpr std::string_view kVrsHeavyHlsl = R"(
cbuffer HeavyParams : register(b0) {
    uint g_width;
    uint g_height;
    float g_phase;
    uint g_iters;
};
struct VsOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VsOut vs_main(uint vid : SV_VertexID) {
    VsOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.5f, 1.0f);
    o.uv = uv;
    return o;
}
float4 ps_main(VsOut i) : SV_Target0 {
    float2 p = i.uv * 6.0f - 3.0f;
    float3 acc = float3(0.0f, 0.0f, 0.0f);
    [loop]
    for (uint k = 0u; k < g_iters; ++k) {
        float fk = float(k) * 0.13f + g_phase;
        float s = sin(p.x * 3.1f + fk) * cos(p.y * 2.7f - fk);
        float c = cos(length(p) * 4.5f - fk);
        acc += float3(s * s, c * c, abs(s * c));
        p = float2(p.x * 0.99f - p.y * 0.03f, p.x * 0.03f + p.y * 0.99f);
    }
    return float4(saturate(acc / float(max(g_iters, 1u))), 1.0f);
}
)";

constexpr std::string_view kActiveSweepCsHlsl = R"(
cbuffer SweepParams : register(b0) {
    uint g_slab_index;
    uint g_page_count;
    uint g_pass_seed;
    uint g_checksum_slot;
};
RWByteAddressBuffer g_slab_buf     : register(u0);
RWByteAddressBuffer g_checksum_out : register(u1);
groupshared uint s_group_acc;
[numthreads(64, 1, 1)]
void cs_main(uint3 gtid : SV_GroupThreadID, uint3 dtid : SV_DispatchThreadID) {
    if (gtid.x == 0u) s_group_acc = 0u;
    GroupMemoryBarrierWithGroupSync();
    uint page_idx = dtid.x;
    uint local_hash = 0u;
    if (page_idx < g_page_count) {
        uint off = page_idx * 4096u;
        uint pat = ((g_slab_index + 1u) * 2654435761u) ^ ((page_idx + 1u) * 2246822519u) ^ g_pass_seed;
        g_slab_buf.Store(off, pat);
        uint v = g_slab_buf.Load(off);
        local_hash = (v + 0x9E3779B9u) | 1u;
    }
    if (local_hash != 0u) InterlockedAdd(s_group_acc, local_hash);
    GroupMemoryBarrierWithGroupSync();
    if (gtid.x == 0u && s_group_acc != 0u) {
        uint dummy = 0u;
        g_checksum_out.InterlockedAdd(g_checksum_slot * 4u, s_group_acc, dummy);
    }
}
)";

bool run_full_budget_parity_check(
    const char* name,
    const MemoryBudgetConfig& cfg,
    std::uint32_t vram_slabs,
    std::uint32_t ram_chunks,
    std::uint64_t soft_vram_cap,
    std::uint32_t batch_slabs,
    ShaderTranslator& translator) {
    constexpr std::uint64_t kSlab = 64ULL * 1024ULL * 1024ULL;
    constexpr std::uint32_t kPages = static_cast<std::uint32_t>(kSlab / 4096ULL);

    auto cs_r = translator.compile_hlsl_in_process(kActiveSweepCsHlsl, GuestShaderStage::Compute, "cs_main", 0u);
    if (!cs_r) return false;

    MemoryBudgetTracker budget(cfg);
    {
        GraphicsRuntimeConfig rcfg{};
        rcfg.memory.default_placed_heap_size_bytes = kSlab;
        rcfg.memory.upload_ring_capacity_bytes = 8ULL * 1024ULL * 1024ULL;
        rcfg.memory.max_placed_heaps = 256u;
        rcfg.budget = cfg;
        auto rt_r = GraphicsRuntime::create(rcfg, nullptr, nullptr, &budget);
        if (!rt_r) return false;
        GraphicsRuntime& rt = **rt_r;

        auto res_r = GpuResidencyManager::create(
            rt.device(), rt.gpu_memory(), rt.timelines(),
            GpuResidencyConfig{.soft_residency_budget_bytes = soft_vram_cap});
        auto pc_r = PipelineCache::create(rt.device(), rt.retirement(), 1);
        if (!res_r || !pc_r) return false;
        GpuResidencyManager& residency = **res_r;
        PipelineCache& pso_cache = **pc_r;

        RootSignatureDesc rsd{};
        rsd.allow_input_assembler = false;
        rsd.params = {
            RootParamDesc{RootParamKind::Constants32Bit, 0u, 0u, 4u, ShaderVisibility::All},
            RootParamDesc{RootParamKind::DescriptorTableUav, 0u, 0u, 2u, ShaderVisibility::All},
        };
        auto rs_h = pso_cache.create_root_signature(rsd);
        if (!rs_h) return false;
        auto pso_h = pso_cache.get_or_create_compute(ComputePipelineDesc{PipelineKind::Compute, *rs_h, *cs_r, "M10_SweepCS"});
        if (!pso_h) return false;

        auto chk_gpu = rt.gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{65536}, .domain = GpuHeapDomain::DefaultDeviceLocal, .allow_uav = true, .use_placed_suballocation = false});
        auto chk_rb = rt.gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{65536}, .domain = GpuHeapDomain::Readback, .use_placed_suballocation = false});
        if (!chk_gpu || !chk_rb) return false;
        auto chk_uav_cpu = rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        if (!chk_uav_cpu) return false;
        if (!rt.descriptors().create_byte_address_buffer_uav(*chk_uav_cpu, rt.gpu_memory().native_resource(*chk_gpu), 0u, 16384u)) return false;

        struct Slab { GpuResourceId r; GpuHeapId h; CpuDescriptorHandle c; GpuDescriptorTableHandle g; };
        std::vector<Slab> slabs;
        slabs.reserve(vram_slabs);
        for (std::uint32_t i = 0; i < vram_slabs; ++i) {
            auto b = rt.gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{kSlab}, .domain = GpuHeapDomain::DefaultDeviceLocal, .allow_uav = true, .use_placed_suballocation = true});
            if (!b) return false;
            auto info = rt.gpu_memory().query_resource(*b);
            if (!info || !residency.register_heap(info->heap_id, kSlab, ResidencyPriority::Normal)) return false;
            auto cu = rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
            if (!cu || !rt.descriptors().create_byte_address_buffer_uav(*cu, info->resource, 0u, static_cast<std::uint32_t>(kSlab / 4u))) return false;
            auto gp = rt.descriptors().allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, 2u);
            if (!gp) return false;
            (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, *gp, 0u, *cu);
            (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, *gp, 1u, *chk_uav_cpu);
            slabs.push_back({*b, info->heap_id, *cu, *gp});
            if (((i + 1u) % 8u) == 0u) (void)residency.trim_to_budget(1u + i);
        }
        (void)residency.trim_to_budget(1000u);

        PhysicalMemoryManager phys_mgr(budget);
        auto va_r = GuestVaManager::create(
            GuestVaConfig{.aperture_size = binary_gib(16), .rebased_guest_base = GuestVirtAddr{binary_gib(4).value()}, .mode = AddressingMode::ApertureRebased, .partition_count = 16u},
            budget, phys_mgr);
        if (!va_r) return false;
        GuestVaManager& guest_va = **va_r;

        struct Ram { VaHandle vh; PhysicalAllocationId pid; std::uint64_t* ptr; };
        std::vector<Ram> rams;
        rams.reserve(ram_chunks);
        for (std::uint32_t i = 0; i < ram_chunks; ++i) {
            auto vh = guest_va.reserve(VaReserveParams{.size = ByteSize{kSlab}});
            auto pid = phys_mgr.allocate(PhysicalBackingDesc{.size = ByteSize{kSlab}, .max_access = platform::vm::PageAccess::ReadWrite, .domain = BackingDomain::HostRamSection, .charge_title_budget = true});
            if (!vh || !pid || !guest_va.map_physical(*vh, ByteSize{0}, ByteSize{kSlab}, *pid, ByteSize{0}, platform::vm::PageAccess::ReadWrite)) return false;
            budget.record_mapped_bytes(ByteSize{kSlab});
            const auto seg = guest_va.query_allocation(*vh);
            rams.push_back({*vh, *pid, reinterpret_cast<std::uint64_t*>(static_cast<std::uintptr_t>(seg->host_base.value()))});
        }

        budget.reset_active_access_window();
        std::uint64_t fidx = 2000u;
        for (std::uint32_t base = 0; base < vram_slabs; base += batch_slabs) {
            const std::uint32_t end = (std::min)(vram_slabs, base + batch_slabs);
            std::vector<GpuHeapId> bh;
            for (std::uint32_t i = base; i < end; ++i) bh.push_back(slabs[i].h);
            ++fidx;
            if (!residency.ensure_resident(bh, fidx)) return false;
            auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct);
            if (!lease) return false;
            ID3D12DescriptorHeap* hs[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
            lease->recorder().set_descriptor_heaps(hs);
            lease->recorder().set_compute_pipeline(pso_cache.native_root_signature(*rs_h), pso_cache.native_pipeline(*pso_h));
            for (std::uint32_t i = base; i < end; ++i) {
                const std::array<std::uint32_t, 4> p = {i, kPages, 0x1010u, i};
                lease->recorder().set_compute_root_32bit_constants(0u, 4u, p.data(), 0u);
                lease->recorder().set_compute_root_descriptor_table(1u, D3D12_GPU_DESCRIPTOR_HANDLE{slabs[i].g.gpu_handle_ptr});
                lease->recorder().dispatch(kPages / 64u, 1u, 1u);
            }
            auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
            if (!tk) return false;
            residency.record_queue_submission(bh, GpuQueueType::Direct, tk->epoch);
            if (!rt.direct_queue().wait_for_epoch_cpu(tk->epoch)) return false;
        }
        {
            auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct);
            lease->recorder().transition_resource(rt.gpu_memory().native_resource(*chk_gpu), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            lease->recorder().copy_buffer_region(rt.gpu_memory().native_resource(*chk_rb), 0, rt.gpu_memory().native_resource(*chk_gpu), 0, 65536);
            auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
            if (!tk || !rt.direct_queue().wait_for_epoch_cpu(tk->epoch)) return false;
        }
        const auto rb_info = *rt.gpu_memory().query_resource(*chk_rb);
        const auto* gw = reinterpret_cast<const std::uint32_t*>(rb_info.mapped_cpu_ptr);
        std::uint64_t gchk = 14695981039346656037ULL;
        std::uint32_t nz = 0;
        for (std::uint32_t i = 0; i < vram_slabs; ++i) {
            if (gw[i] != 0u) ++nz;
            gchk = (gchk ^ gw[i]) * 1099511628211ULL;
        }
        budget.record_active_gpu_access(ByteSize{static_cast<std::uint64_t>(nz) * kSlab}, gchk);

        std::uint64_t cchk = 14695981039346656037ULL;
        for (std::uint32_t c = 0; c < ram_chunks; ++c) {
            auto* p = reinterpret_cast<volatile std::uint64_t*>(rams[c].ptr);
            for (std::uint64_t pg = 0; pg < kPages; ++pg) {
                const std::uint64_t idx = pg * (4096ULL / 8ULL);
                const std::uint64_t v = ((static_cast<std::uint64_t>(c) + 1ULL) * 0x9E3779B97F4A7C15ULL) ^ (pg + 1ULL);
                p[idx] = v;
                cchk = (cchk ^ p[idx]) * 1099511628211ULL;
            }
        }
        budget.record_active_cpu_access(ByteSize{static_cast<std::uint64_t>(ram_chunks) * kSlab}, cchk);

        const auto oh = residency.residency_overhead_breakdown();
        const auto fp = budget.footprint_snapshot(oh.logical_resident_placed_heap_bytes, oh.actual_dxgi_local_usage_bytes, 0ULL, rt.gpu_memory().metrics().persistent_heap_reserved_bytes);
        const double pct = (static_cast<double>(fp.committed_bytes) / static_cast<double>(cfg.title_accessible_budget.value())) * 100.0;
        std::cout << "  " << name << ": committed=" << bytes_to_gib(fp.committed_bytes) << " GiB ("
                  << bytes_to_gb_dec(fp.committed_bytes) << " GB = " << pct << "% cap) | active="
                  << bytes_to_gib(fp.actively_accessed_bytes) << " GiB (GPU=" << bytes_to_gib(fp.gpu_active_bytes)
                  << " GiB, CPU=" << bytes_to_gib(fp.cpu_active_bytes) << " GiB) | logical_res="
                  << bytes_to_mib(oh.logical_resident_placed_heap_bytes) << " MiB vs dxgi_local="
                  << bytes_to_mib(oh.actual_dxgi_local_usage_bytes) << " MiB (driver_ovh="
                  << bytes_to_mib(oh.driver_and_metadata_overhead_bytes) << " MiB)";

        for (const auto& r : rams) {
            (void)guest_va.unmap_range(r.vh, ByteSize{0}, ByteSize{kSlab});
            budget.release_mapped_bytes(ByteSize{kSlab});
            (void)guest_va.release(r.vh);
            (void)phys_mgr.release(r.pid);
        }
        (void)rt.wait_for_gpu_idle();
        for (const auto& s : slabs) {
            residency.unregister_heap(s.h);
            (void)rt.descriptors().retire_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, s.g, {});
            (void)rt.descriptors().free_cpu_descriptor(s.c);
            (void)rt.gpu_memory().retire_resource(s.r, {});
        }
        (void)rt.descriptors().free_cpu_descriptor(*chk_uav_cpu);
        (void)rt.gpu_memory().retire_resource(*chk_gpu, {});
        (void)rt.gpu_memory().retire_resource(*chk_rb, {});
        (void)rt.poll_and_reclaim();
        pso_cache.shutdown();
        (void)rt.shutdown();

        if (nz != vram_slabs || gchk == 0 || cchk == 0) {
            std::cout << " [FAIL]\n";
            return false;
        }
    }
    const auto post = budget.snapshot().committed_physical_backing_bytes;
    std::cout << " | post_teardown=" << post << " B [" << (post == 0 ? "PASS" : "FAIL") << "]\n";
    return post == 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string external_shader_dir;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--shader-dir" && i + 1 < argc) {
            external_shader_dir = argv[++i];
        }
    }
    if (external_shader_dir.empty()) {
#ifdef PZ_EXTERNAL_ASSETS_DIR
        const auto d = std::filesystem::path(PZ_EXTERNAL_ASSETS_DIR) / "shaders";
        if (std::filesystem::exists(d / "m10_dxr_reflections_lib.dxil")) {
            external_shader_dir = d.string();
        }
#endif
    }

    std::cout << std::fixed << std::setprecision(3);
    std::cout << "=============================================================================\n";
    std::cout << "Project Zero — Milestone 10 DXR 1.0/1.1, Mesh, VRS, Enhanced Barriers & Mem\n";
    std::cout << "=============================================================================\n";

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    LARGE_INTEGER qpc{};
    QueryPerformanceFrequency(&qpc);
    std::cout << "CPU: " << cpu_brand_string() << " (" << si.dwNumberOfProcessors << " logical threads)\n";
    std::cout << "Host Physical RAM: " << bytes_to_gib(ms.ullTotalPhys) << " GiB | QPC: " << qpc.QuadPart << " Hz\n";
    std::cout << "External Shader Dir: " << (external_shader_dir.empty() ? "<in-process DXC>" : external_shader_dir) << "\n\n";

    auto translator_r = ShaderTranslator::create();
    if (!translator_r) return 1;
    ShaderTranslator& translator = **translator_r;

    {
        GraphicsRuntimeConfig rcfg{};
        rcfg.device.enable_debug_layer = false;
        rcfg.device.enable_gpu_based_validation = false;
        auto rt_r = GraphicsRuntime::create(rcfg);
        if (!rt_r) return 1;
        GraphicsRuntime& rt = **rt_r;

        auto pc_r = PipelineCache::create(rt.device(), rt.retirement(), 1);
        auto rtm_r = RaytracingManager::create(rt.device(), rt.gpu_memory(), rt.retirement(), rt.timelines());
        auto adv_r = AdvancedGraphicsManager::create(rt.device(), **pc_r, rt.gpu_memory(), rt.retirement());
        auto ing_r = ExternalDxilIngestor::create_with_options(&rt.device(), DxilIngestorOptions{.allow_m10_raytracing_and_mesh = true});
        if (!pc_r || !rtm_r || !adv_r || !ing_r) return 1;

        PipelineCache& pso_cache = **pc_r;
        RaytracingManager& rt_mgr = **rtm_r;
        AdvancedGraphicsManager& adv_mgr = **adv_r;
        ExternalDxilIngestor& ingestor = **ing_r;

        const auto& cap = rt.device().capabilities();
        const auto& ac = adv_mgr.capabilities();
        std::cout << "GPU Adapter: " << cap.adapter_name
                  << " (VID=0x" << std::hex << cap.vendor_id << ", DID=0x" << cap.device_id << std::dec << ")\n";
        std::cout << "VRAM: " << bytes_to_mib(cap.dedicated_vram_bytes) << " MiB | FL=0x" << std::hex << cap.max_feature_level
                  << " | SM=0x" << cap.max_shader_model << std::dec
                  << " | DXR_Tier=" << cap.raytracing_tier
                  << " | Mesh_Tier=" << ac.mesh_shader_tier
                  << " | VRS_Tier=" << ac.variable_shading_rate_tier << " (tile=" << ac.shading_rate_image_tile_size << ")"
                  << " | SamplerFeedback_Tier=" << ac.sampler_feedback_tier
                  << " | Tiled_Tier=" << cap.tiled_resources_tier
                  << " | EnhancedBarriers=" << (ac.enhanced_barriers_supported ? "yes" : "no") << "\n\n";

        // --- Bench 1: 20,000-Triangle BLAS Build, Dynamic Update & Two-Phase Compaction ---
        constexpr std::uint32_t kGridN = 100u;  // 100x100 quads = 20,000 triangles!
        std::vector<float> verts;
        std::vector<std::uint32_t> idxs;
        verts.reserve((kGridN + 1u) * (kGridN + 1u) * 3u);
        for (std::uint32_t y = 0; y <= kGridN; ++y) {
            for (std::uint32_t x = 0; x <= kGridN; ++x) {
                const float fx = (static_cast<float>(x) / kGridN) * 2.0f - 1.0f;
                const float fy = (static_cast<float>(y) / kGridN) * 2.0f - 1.0f;
                const float fz = 0.25f * std::sin(fx * 4.0f) * std::cos(fy * 4.0f);
                verts.push_back(fx);
                verts.push_back(fz);
                verts.push_back(fy);
            }
        }
        idxs.reserve(kGridN * kGridN * 6u);
        for (std::uint32_t y = 0; y < kGridN; ++y) {
            for (std::uint32_t x = 0; x < kGridN; ++x) {
                const std::uint32_t i0 = y * (kGridN + 1u) + x;
                const std::uint32_t i1 = i0 + 1u;
                const std::uint32_t i2 = i0 + (kGridN + 1u);
                const std::uint32_t i3 = i2 + 1u;
                idxs.insert(idxs.end(), {i0, i2, i1, i1, i2, i3});
            }
        }
        auto vb_id = *rt.gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{verts.size() * 4u}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false});
        auto ib_id = *rt.gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{idxs.size() * 4u}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false});
        const auto vb_i = *rt.gpu_memory().query_resource(vb_id);
        const auto ib_i = *rt.gpu_memory().query_resource(ib_id);
        std::memcpy(vb_i.mapped_cpu_ptr, verts.data(), verts.size() * 4u);
        std::memcpy(ib_i.mapped_cpu_ptr, idxs.data(), idxs.size() * 4u);

        BlasBuildDesc bdesc{};
        bdesc.geometries.push_back(BlasTriangleGeometryDesc{
            .vertex_buffer_gpu_va = vb_i.gpu_va,
            .vertex_count = static_cast<std::uint32_t>(verts.size() / 3u),
            .vertex_stride_bytes = 12u,
            .vertex_dxgi_format = 6u,
            .index_buffer_gpu_va = ib_i.gpu_va,
            .index_count = static_cast<std::uint32_t>(idxs.size()),
            .index_dxgi_format = 42u,
            .opaque = true,
        });
        bdesc.allow_update = true;
        bdesc.allow_compaction = true;
        bdesc.prefer_fast_trace = true;
        bdesc.debug_name = "M10_Bench_20kTriBLAS";

        BlasHandle hero_blas{};
        std::uint64_t uncompacted_bytes = 0, scratch_bytes = 0;
        std::uint64_t blas_build_ns = 0;
        CompactionQueryHandle comp_q{};
        {
            const auto t0 = MonotonicClock::now();
            auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
            auto bres = *rt_mgr.build_blas(lease.native_command_list(), bdesc);
            hero_blas = bres.handle;
            uncompacted_bytes = bres.result_bytes;
            scratch_bytes = bres.scratch_bytes;
            comp_q = *rt_mgr.record_blas_compaction_query(lease.native_command_list(), hero_blas);
            auto tk = *rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue());
            const FenceDependency dep{rt.direct_queue().domain_id(), tk.epoch};
            (void)rt_mgr.seal_compaction_query(comp_q, dep);
            (void)rt_mgr.seal_pending_submissions(std::span(&dep, 1));
            (void)rt.direct_queue().wait_for_epoch_cpu(tk.epoch);
            blas_build_ns = elapsed_between(t0, MonotonicClock::now()).nanoseconds;
            (void)rt.poll_and_reclaim();
        }

        // Dynamic BLAS update benchmark (10 iterations)
        std::vector<std::uint64_t> blas_upd_ns;
        for (int i = 0; i < 10; ++i) {
            const auto t0 = MonotonicClock::now();
            auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
            auto tok = rt_mgr.update_blas(lease.native_command_list(), hero_blas, bdesc.geometries);
            if (!tok) return 1;
            auto tk = *rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue());
            const FenceDependency dep{rt.direct_queue().domain_id(), tk.epoch};
            (void)rt_mgr.seal_pending_submissions(std::span(&dep, 1));
            (void)rt.direct_queue().wait_for_epoch_cpu(tk.epoch);
            blas_upd_ns.push_back(elapsed_between(t0, MonotonicClock::now()).nanoseconds);
            (void)rt.poll_and_reclaim();
        }

        // Two-Phase Fence-Gated BLAS Compaction
        CompactionResult comp_res{};
        std::uint64_t compact_ns = 0;
        {
            const auto t0 = MonotonicClock::now();
            auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
            comp_res = *rt_mgr.compact_blas_after_fence(lease.native_command_list(), comp_q);
            hero_blas = comp_res.compacted_blas;
            auto tk = *rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue());
            const FenceDependency dep{rt.direct_queue().domain_id(), tk.epoch};
            (void)rt_mgr.seal_pending_submissions(std::span(&dep, 1));
            (void)rt.direct_queue().wait_for_epoch_cpu(tk.epoch);
            compact_ns = elapsed_between(t0, MonotonicClock::now()).nanoseconds;
            (void)rt.poll_and_reclaim();
        }
        const auto bu_st = compute_dist(blas_upd_ns);
        const double save_pct = (uncompacted_bytes > 0)
                                    ? (100.0 * static_cast<double>(comp_res.bytes_saved) / static_cast<double>(uncompacted_bytes))
                                    : 0.0;
        std::cout << "[Bench 1] 20,000-Triangle BLAS Build, Dynamic Update & Compaction:\n";
        std::cout << "  Initial Build (CPU+GPU sync): " << (blas_build_ns / 1e6) << " ms | Uncompacted="
                  << (uncompacted_bytes / 1024.0) << " KiB | Scratch=" << (scratch_bytes / 1024.0) << " KiB\n";
        std::cout << "  Dynamic Update (10 runs):     mean=" << (bu_st.mean_ns / 1e6) << " ms, p50="
                  << (bu_st.p50_ns / 1e6) << " ms, p95=" << (bu_st.p95_ns / 1e6) << " ms\n";
        std::cout << "  Two-Phase Compaction:         " << (compact_ns / 1e6) << " ms | Compacted="
                  << (comp_res.compacted_bytes / 1024.0) << " KiB | Saved="
                  << (comp_res.bytes_saved / 1024.0) << " KiB (" << save_pct << "% reduction)\n\n";

        // --- Bench 2: 1,024-Instance Dynamic TLAS Build & Update ---
        constexpr std::uint32_t kInstCount = 1024u;
        std::vector<TlasInstanceDesc> insts(kInstCount);
        for (std::uint32_t i = 0; i < kInstCount; ++i) {
            insts[i].transform[0][0] = 0.08f;
            insts[i].transform[1][1] = 0.08f;
            insts[i].transform[2][2] = 0.08f;
            insts[i].transform[0][3] = (static_cast<float>(i % 32u) - 16.0f) * 0.25f;
            insts[i].transform[1][3] = -0.35f;
            insts[i].transform[2][3] = (static_cast<float>(i / 32u)) * 0.25f + 0.5f;
            insts[i].instance_id = (i % 3u) + 1u;
            insts[i].instance_mask = 0xFFu;
            insts[i].blas = hero_blas;
        }
        TlasHandle tlas_1k{};
        std::uint64_t tlas_bytes = 0, tlas_build_ns = 0;
        {
            const auto t0 = MonotonicClock::now();
            auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
            auto tres = *rt_mgr.build_tlas(lease.native_command_list(), TlasBuildDesc{insts, kInstCount, true, true, false, "M10_Bench_1024TLAS"});
            tlas_1k = tres.handle;
            tlas_bytes = tres.result_bytes;
            auto tk = *rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue());
            const FenceDependency dep{rt.direct_queue().domain_id(), tk.epoch};
            (void)rt_mgr.seal_pending_submissions(std::span(&dep, 1));
            (void)rt.direct_queue().wait_for_epoch_cpu(tk.epoch);
            tlas_build_ns = elapsed_between(t0, MonotonicClock::now()).nanoseconds;
            (void)rt.poll_and_reclaim();
        }
        std::vector<std::uint64_t> tlas_upd_ns;
        for (int f = 0; f < 20; ++f) {
            for (std::uint32_t i = 0; i < kInstCount; ++i) {
                insts[i].transform[1][3] = -0.35f + 0.05f * std::sin(static_cast<float>(f) * 0.2f + static_cast<float>(i) * 0.01f);
            }
            const auto t0 = MonotonicClock::now();
            auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
            if (!rt_mgr.update_tlas(lease.native_command_list(), tlas_1k, insts)) return 1;
            auto tk = *rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue());
            const FenceDependency dep{rt.direct_queue().domain_id(), tk.epoch};
            (void)rt_mgr.seal_pending_submissions(std::span(&dep, 1));
            (void)rt.direct_queue().wait_for_epoch_cpu(tk.epoch);
            tlas_upd_ns.push_back(elapsed_between(t0, MonotonicClock::now()).nanoseconds);
            (void)rt.poll_and_reclaim();
        }
        const auto tu_st = compute_dist(tlas_upd_ns);
        std::cout << "[Bench 2] 1,024-Instance Dynamic TLAS Build & Update:\n";
        std::cout << "  Build (1,024 instances):  " << (tlas_build_ns / 1e6) << " ms | TLAS=" << (tlas_bytes / 1024.0) << " KiB\n";
        std::cout << "  Update (20 frames):       mean=" << (tu_st.mean_ns / 1e6) << " ms, p50="
                  << (tu_st.p50_ns / 1e6) << " ms, p95=" << (tu_st.p95_ns / 1e6) << " ms\n\n";

        // --- Bench 3: DXR 1.0 DispatchRays vs DXR 1.1 Inline RayQuery (1024x1024) ---
        if (!external_shader_dir.empty()) {
            const std::filesystem::path sdir(external_shader_dir);
            auto dxr_art = ingestor.ingest_dxil_file((sdir / "m10_dxr_reflections_lib.dxil").string());
            auto rq_art = ingestor.ingest_dxil_file((sdir / "m10_rayquery_shadows_cs.dxil").string());
            if (dxr_art && rq_art) {
                constexpr std::uint32_t kRtDim = 1024u;
                auto uav_tex = *rt.gpu_memory().create_texture_2d(GpuTexture2DDesc{.width = kRtDim, .height = kRtDim, .dxgi_format = 28u, .allow_uav = true});
                auto uav_cpu = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
                D3D12_UNORDERED_ACCESS_VIEW_DESC uavd{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_UAV_DIMENSION_TEXTURE2D, {}};
                (void)rt.descriptors().create_buffer_uav(uav_cpu, rt.gpu_memory().native_resource(uav_tex), uavd);
                auto uav_gpu = *rt.descriptors().allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, 1u);
                (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, uav_gpu, 0u, uav_cpu);
                {
                    auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
                    lease.recorder().transition_resource(rt.gpu_memory().native_resource(uav_tex), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    auto tk = *rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue());
                    (void)rt.direct_queue().wait_for_epoch_cpu(tk.epoch);
                }

                RootSignatureDesc rsd{};
                rsd.allow_input_assembler = false;
                rsd.params = {
                    RootParamDesc{RootParamKind::Constants32Bit, 0u, 0u, 8u, ShaderVisibility::All},
                    RootParamDesc{RootParamKind::Srv, 0u, 0u, 1u, ShaderVisibility::All},
                    RootParamDesc{RootParamKind::DescriptorTableUav, 0u, 0u, 1u, ShaderVisibility::All},
                };
                auto rs_h = *pso_cache.create_root_signature(rsd);
                ID3D12RootSignature* rs = pso_cache.native_root_signature(rs_h);

                RtStateObjectDesc rtd{};
                rtd.dxil_library_bytes = dxr_art->dxil_bytes;
                rtd.export_names = {L"RayGen", L"ClosestHit", L"Miss"};
                rtd.hit_groups = {RtHitGroupDesc{.name = L"HitGroup0", .closest_hit_export = L"ClosestHit"}};
                rtd.global_root_signature = rs;
                rtd.max_payload_bytes = 16u;
                rtd.max_attribute_bytes = 8u;
                rtd.max_recursion_depth = 2u;
                auto rtpso = *rt_mgr.create_state_object(rtd);
                auto sbt = *rt_mgr.build_shader_binding_table(SbtBuildDesc{
                    .pipeline = rtpso, .raygen_record = {L"RayGen", {}},
                    .miss_records = {{L"Miss", {}}}, .hit_group_records = {{L"HitGroup0", {}}},
                });
                auto rq_pso = *pso_cache.get_or_create_compute(ComputePipelineDesc{PipelineKind::Compute, rs_h, rq_art->dxil_bytes, "M10_Bench_RQ"});

                const std::uint64_t tlas_va = rt_mgr.get_tlas_gpu_va(tlas_1k);
                const std::array<std::uint32_t, 8> params = {kRtDim, kRtDim, f_bits(0.5f), f_bits(0.75f), f_bits(-0.35f), f_bits(0.0f), 0u, 0u};

                std::vector<std::uint64_t> dr_ns, rq_ns;
                for (int i = 0; i < 20; ++i) {
                    const auto t0 = MonotonicClock::now();
                    auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
                    ID3D12DescriptorHeap* hs[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
                    lease.recorder().set_descriptor_heaps(hs);
                    lease.recorder().set_compute_pipeline(rs, nullptr);
                    lease.recorder().set_compute_root_32bit_constants(0, 8, params.data(), 0);
                    lease.recorder().set_compute_root_srv(1, tlas_va);
                    lease.recorder().set_compute_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{uav_gpu.gpu_handle_ptr});
                    (void)rt_mgr.record_dispatch_rays(lease.native_command_list(), rtpso, sbt.handle, kRtDim, kRtDim, 1u);
                    auto tk = *rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue());
                    (void)rt.direct_queue().wait_for_epoch_cpu(tk.epoch);
                    dr_ns.push_back(elapsed_between(t0, MonotonicClock::now()).nanoseconds);
                }
                for (int i = 0; i < 20; ++i) {
                    const auto t0 = MonotonicClock::now();
                    auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
                    ID3D12DescriptorHeap* hs[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
                    lease.recorder().set_descriptor_heaps(hs);
                    lease.recorder().set_compute_pipeline(rs, pso_cache.native_pipeline(rq_pso));
                    lease.recorder().set_compute_root_32bit_constants(0, 8, params.data(), 0);
                    lease.recorder().set_compute_root_srv(1, tlas_va);
                    lease.recorder().set_compute_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{uav_gpu.gpu_handle_ptr});
                    lease.recorder().dispatch(kRtDim / 8u, kRtDim / 8u, 1u);
                    auto tk = *rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue());
                    (void)rt.direct_queue().wait_for_epoch_cpu(tk.epoch);
                    rq_ns.push_back(elapsed_between(t0, MonotonicClock::now()).nanoseconds);
                }
                const auto dr_st = compute_dist(dr_ns);
                const auto rq_st = compute_dist(rq_ns);
                const double mrays_dr = (static_cast<double>(kRtDim * kRtDim) / (dr_st.mean_ns / 1e9)) / 1e6;
                const double mrays_rq = (static_cast<double>(kRtDim * kRtDim) / (rq_st.mean_ns / 1e9)) / 1e6;
                std::cout << "[Bench 3] DXR 1.0 DispatchRays vs DXR 1.1 Inline RayQuery (1024x1024, 1,024-inst TLAS):\n";
                std::cout << "  DXR 1.0 DispatchRays (20 runs):  mean=" << (dr_st.mean_ns / 1e6) << " ms, p50="
                          << (dr_st.p50_ns / 1e6) << " ms, p95=" << (dr_st.p95_ns / 1e6) << " ms (" << mrays_dr << " MPrimaryRays/s)\n";
                std::cout << "  DXR 1.1 RayQuery CS (20 runs):   mean=" << (rq_st.mean_ns / 1e6) << " ms, p50="
                          << (rq_st.p50_ns / 1e6) << " ms, p95=" << (rq_st.p95_ns / 1e6) << " ms (" << mrays_rq << " MPrimaryRays/s)\n\n";

                (void)rt_mgr.retire_sbt(sbt.handle);
                (void)rt_mgr.retire_state_object(rtpso);
                (void)rt.descriptors().retire_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, uav_gpu, {});
                (void)rt.descriptors().free_cpu_descriptor(uav_cpu);
                (void)rt.gpu_memory().retire_resource(uav_tex);
            }
        }

        // --- Bench 4: Mesh Shaders, VRS 1x1 vs 2x2 Speedup, Legacy vs Enhanced Barrier CPU Overhead ---
        {
            constexpr std::uint32_t kW = 2560u, kH = 1440u;
            auto rt1440 = *rt.gpu_memory().create_texture_2d(GpuTexture2DDesc{.width = kW, .height = kH, .dxgi_format = 28u, .allow_render_target = true});
            auto rtv_cpu = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Rtv);
            (void)rt.descriptors().create_rtv(rtv_cpu, rt.gpu_memory().native_resource(rt1440), nullptr);
            const auto rtv_d3d = *rt.descriptors().resolve_cpu_handle(rtv_cpu);
            // Note: rt1440 (allow_render_target=true) starts in D3D12_RESOURCE_STATE_RENDER_TARGET.

            // 4a. Mesh Shaders (DispatchMesh(16,1,1) -> 512 candidate meshlets @ 1440p)
            if (!external_shader_dir.empty()) {
                const std::filesystem::path sdir(external_shader_dir);
                auto as_a = ingestor.ingest_dxil_file((sdir / "m10_meshlet_cull_as.dxil").string());
                auto ms_a = ingestor.ingest_dxil_file((sdir / "m10_meshlet_cull_ms.dxil").string());
                auto ps_a = ingestor.ingest_dxil_file((sdir / "m10_meshlet_cull_ps.dxil").string());
                if (as_a && ms_a && ps_a) {
                    RootSignatureDesc mrsd{};
                    mrsd.allow_input_assembler = false;
                    mrsd.params = {RootParamDesc{RootParamKind::Constants32Bit, 0u, 0u, 4u, ShaderVisibility::All}};
                    auto mrs_h = *pso_cache.create_root_signature(mrsd);
                    auto mpso_h = *adv_mgr.create_mesh_pipeline(MeshPipelineDesc{
                        .root_signature = mrs_h, .as_dxil = as_a->dxil_bytes, .ms_dxil = ms_a->dxil_bytes,
                        .ps_dxil = ps_a->dxil_bytes, .num_render_targets = 1u, .cull_mode = 1u, .debug_name = "M10_Bench_Mesh",
                    });
                    const D3D12_VIEWPORT vp{0, 0, static_cast<float>(kW), static_cast<float>(kH), 0, 1};
                    const D3D12_RECT sc{0, 0, static_cast<LONG>(kW), static_cast<LONG>(kH)};
                    const std::array<std::uint32_t, 4> mc = {24u, 22u, f_bits(0.95f), f_bits(0.25f)};
                    std::vector<std::uint64_t> mesh_ns;
                    for (int i = 0; i < 30; ++i) {
                        const auto t0 = MonotonicClock::now();
                        auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
                        const D3D12_CPU_DESCRIPTOR_HANDLE rts[1] = {rtv_d3d};
                        lease.recorder().set_render_targets(rts, nullptr);
                        lease.recorder().set_viewport_and_scissor(vp, sc);
                        lease.recorder().set_graphics_pipeline(pso_cache.native_root_signature(mrs_h), adv_mgr.native_mesh_pipeline(mpso_h));
                        lease.recorder().set_graphics_root_32bit_constants(0, 4, mc.data(), 0);
                        lease.recorder().dispatch_mesh(16u, 1u, 1u);
                        auto tk = *rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue());
                        (void)rt.direct_queue().wait_for_epoch_cpu(tk.epoch);
                        mesh_ns.push_back(elapsed_between(t0, MonotonicClock::now()).nanoseconds);
                    }
                    const auto m_st = compute_dist(mesh_ns);
                    std::cout << "[Bench 4a] Mesh Shader DispatchMesh (528 meshlets @ 2560x1440, 30 runs):\n";
                    std::cout << "  mean=" << (m_st.mean_ns / 1e6) << " ms, p50=" << (m_st.p50_ns / 1e6)
                              << " ms, p95=" << (m_st.p95_ns / 1e6) << " ms\n";
                    (void)adv_mgr.retire_mesh_pipeline(mpso_h);
                }
            }

            // 4b. VRS 1x1 vs 2x2 Speedup (2560x1440 heavy fragment shader, 8 draws/frame x 20 frames)
            auto hv_vs = *translator.compile_hlsl_in_process(kVrsHeavyHlsl, GuestShaderStage::Vertex, "vs_main", 0u);
            auto hv_ps = *translator.compile_hlsl_in_process(kVrsHeavyHlsl, GuestShaderStage::Pixel, "ps_main", 0u);
            RootSignatureDesc vrsd{};
            vrsd.allow_input_assembler = false;
            vrsd.params = {RootParamDesc{RootParamKind::Constants32Bit, 0u, 0u, 4u, ShaderVisibility::All}};
            auto vrs_rs_h = *pso_cache.create_root_signature(vrsd);
            GraphicsPipelineDesc vgpd{};
            vgpd.root_signature = vrs_rs_h;
            vgpd.vs_dxil = hv_vs;
            vgpd.ps_dxil = hv_ps;
            vgpd.cull_mode = 1u;
            auto vrs_pso_h = *pso_cache.get_or_create_graphics(vgpd);

            auto bench_vrs = [&](D3D12_SHADING_RATE rate) {
                const D3D12_VIEWPORT vp{0, 0, static_cast<float>(kW), static_cast<float>(kH), 0, 1};
                const D3D12_RECT sc{0, 0, static_cast<LONG>(kW), static_cast<LONG>(kH)};
                const std::array<std::uint32_t, 4> pc = {kW, kH, f_bits(0.5f), 96u};
                std::vector<std::uint64_t> samples;
                for (int f = 0; f < 20; ++f) {
                    const auto t0 = MonotonicClock::now();
                    auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
                    const D3D12_CPU_DESCRIPTOR_HANDLE rts[1] = {rtv_d3d};
                    lease.recorder().set_render_targets(rts, nullptr);
                    lease.recorder().set_viewport_and_scissor(vp, sc);
                    lease.recorder().set_shading_rate(rate, nullptr);
                    lease.recorder().set_graphics_pipeline(pso_cache.native_root_signature(vrs_rs_h), pso_cache.native_pipeline(vrs_pso_h));
                    lease.recorder().set_graphics_root_32bit_constants(0, 4, pc.data(), 0);
                    for (int d = 0; d < 8; ++d) lease.recorder().draw_instanced(3, 1, 0, 0);
                    lease.recorder().set_shading_rate(D3D12_SHADING_RATE_1X1, nullptr);
                    auto tk = *rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue());
                    (void)rt.direct_queue().wait_for_epoch_cpu(tk.epoch);
                    samples.push_back(elapsed_between(t0, MonotonicClock::now()).nanoseconds);
                }
                return compute_dist(samples);
            };
            const auto vrs1_st = bench_vrs(D3D12_SHADING_RATE_1X1);
            const auto vrs2_st = bench_vrs(D3D12_SHADING_RATE_2X2);
            std::cout << "[Bench 4b] VRS 1x1 vs 2x2 Fragment Throughput (2560x1440 x 8 draws x 96 iters, 20 runs):\n";
            std::cout << "  VRS 1x1: mean=" << (vrs1_st.mean_ns / 1e6) << " ms (p50=" << (vrs1_st.p50_ns / 1e6) << " ms)\n";
            std::cout << "  VRS 2x2: mean=" << (vrs2_st.mean_ns / 1e6) << " ms (p50=" << (vrs2_st.p50_ns / 1e6)
                      << " ms) | Speedup=" << (vrs1_st.mean_ns / vrs2_st.mean_ns) << "x\n";

            // 4c. Legacy vs Enhanced Barrier CPU Recording Overhead (500 barriers x 40 runs, unsubmitted record cost)
            auto dummy_eb = *rt.gpu_memory().create_texture_2d(GpuTexture2DDesc{.width = 64, .height = 64, .dxgi_format = 28u, .allow_uav = true});
            ID3D12Resource* dres = rt.gpu_memory().native_resource(dummy_eb);
            std::vector<std::uint64_t> leg_ns, enh_ns;
            for (int r = 0; r < 40; ++r) {
                auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
                const auto t0 = MonotonicClock::now();
                for (int k = 0; k < 500; ++k) {
                    lease.recorder().transition_resource(dres, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    lease.recorder().flush_barriers();
                    lease.recorder().transition_resource(dres, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
                    lease.recorder().flush_barriers();
                }
                leg_ns.push_back(elapsed_between(t0, MonotonicClock::now()).nanoseconds / 1000ULL);
                (void)lease.recorder().close();
            }
            for (int r = 0; r < 40; ++r) {
                auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
                D3D12_TEXTURE_BARRIER b0{};
                b0.SyncBefore = D3D12_BARRIER_SYNC_NONE; b0.SyncAfter = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
                b0.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS; b0.AccessAfter = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
                b0.LayoutBefore = D3D12_BARRIER_LAYOUT_COMMON; b0.LayoutAfter = D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS;
                b0.pResource = dres; b0.Subresources = {0xFFFFFFFFu, 0, 0, 0, 0, 0};
                D3D12_TEXTURE_BARRIER b1 = b0;
                std::swap(b1.SyncBefore, b1.SyncAfter);
                std::swap(b1.AccessBefore, b1.AccessAfter);
                std::swap(b1.LayoutBefore, b1.LayoutAfter);
                const auto t0 = MonotonicClock::now();
                for (int k = 0; k < 500; ++k) {
                    lease.recorder().enhanced_texture_barrier(b0);
                    lease.recorder().enhanced_texture_barrier(b1);
                }
                enh_ns.push_back(elapsed_between(t0, MonotonicClock::now()).nanoseconds / 1000ULL);
                (void)lease.recorder().close();
            }
            const auto l_st = compute_dist(leg_ns);
            const auto e_st = compute_dist(enh_ns);
            std::cout << "[Bench 4c] Legacy vs Enhanced Barrier CPU Recording Overhead (1,000 barriers x 40 runs):\n";
            std::cout << "  Legacy ResourceBarrier:   mean=" << l_st.mean_ns << " ns/barrier (p50=" << l_st.p50_ns << " ns)\n";
            std::cout << "  Enhanced CL7::Barrier:    mean=" << e_st.mean_ns << " ns/barrier (p50=" << e_st.p50_ns << " ns)\n\n";

            (void)rt.descriptors().free_cpu_descriptor(rtv_cpu);
            (void)rt.gpu_memory().retire_resource(rt1440);
            (void)rt.gpu_memory().retire_resource(dummy_eb);
        }

        // --- Bench 5: M10 Differential DXR / RayQuery / Mesh / VRS+EnhancedBarriers Parity ---
        {
            const auto t0 = MonotonicClock::now();
            auto diff_r = DifferentialRenderValidator::run_m10_dxr_and_advanced_suite(
                rt, rt_mgr, adv_mgr, ingestor, external_shader_dir, 256u, 256u, true);
            const double ms_el = static_cast<double>(elapsed_between(t0, MonotonicClock::now()).nanoseconds) / 1e6;
            if (!diff_r.has_value()) {
                std::cerr << "FATAL: M10 differential suite failed: " << diff_r.error().message << "\n";
                return 1;
            }
            std::cout << "[Bench 5] M10 Differential Validation (DXR 1.0/1.1 + Mesh + VRS/EB, StrictExactOnly):\n";
            std::cout << "  Elapsed: " << ms_el << " ms | All Passed: " << (diff_r->all_passed ? "YES" : "NO")
                      << " | Fallbacks: " << diff_r->total_fallback_substitutions << "\n";
            for (const auto& p : diff_r->passes) {
                std::cout << "    - " << std::left << std::setw(46) << p.pass_name << std::right
                          << " max_diff=" << p.max_channel_diff
                          << " mean_abs=" << p.mean_abs_diff
                          << " over_1ulp=" << p.mismatched_pixels_over_1_ulp
                          << " [" << (p.passed ? "PASS" : "FAIL") << "]\n";
            }
            std::cout << "\n";
            if (!diff_r->all_passed) return 1;
        }

        (void)rt.wait_for_gpu_idle();
        (void)rt_mgr.retire_tlas(tlas_1k);
        (void)rt_mgr.retire_blas(hero_blas);
        (void)rt.gpu_memory().retire_resource(vb_id);
        (void)rt.gpu_memory().retire_resource(ib_id);
        (void)rt.poll_and_reclaim();
        adv_mgr.shutdown();
        rt_mgr.shutdown();
        pso_cache.shutdown();
        (void)rt.shutdown();
    }

    // --- Bench 6: Full-Budget Series S & Series X Active Memory Parity ---
    std::cout << "[Bench 6] Full-Budget Active Working-Set Parity (Series S 7.6 GB & Series X 13.5 GB):\n";
    const bool s_ok = run_full_budget_parity_check(
        "Series S", MemoryBudgetConfig::series_s_pressure_profile(),
        72u, 40u, 3ULL * 1024ULL * 1024ULL * 1024ULL, 40u, translator);
    const bool x_ok = run_full_budget_parity_check(
        "Series X", MemoryBudgetConfig::series_x_pressure_profile(),
        128u, 68u, 5ULL * 1024ULL * 1024ULL * 1024ULL, 64u, translator);
    return (s_ok && x_ok) ? 0 : 1;
}
