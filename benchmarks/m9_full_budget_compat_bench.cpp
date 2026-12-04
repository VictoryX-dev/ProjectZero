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
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <sstream>
#include <string>
#include <vector>

#include "pz/core/time.hpp"
#include "pz/graphics/differential_validator.hpp"
#include "pz/graphics/dxil_ingestion.hpp"
#include "pz/graphics/gpu_residency.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/shader_translation.hpp"
#include "pz/graphics/tiled_textures.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"

using namespace pz;
using namespace pz::core;
using namespace pz::graphics;
using namespace pz::memory;

namespace {

constexpr std::string_view kActiveVramSweepCsHlsl = R"(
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
    if (gtid.x == 0u) {
        s_group_acc = 0u;
    }
    GroupMemoryBarrierWithGroupSync();
    uint page_idx = dtid.x;
    uint local_hash = 0u;
    if (page_idx < g_page_count) {
        uint byte_offset = page_idx * 4096u;
        uint pattern = ((g_slab_index + 1u) * 2654435761u) ^
                       ((page_idx + 1u) * 2246822519u) ^
                       (g_pass_seed * 3266489917u) ^ 0xA55A1357u;
        g_slab_buf.Store(byte_offset, pattern);
        g_slab_buf.Store(byte_offset + 2048u, pattern ^ 0x5A5A5A5Au);
        uint v0 = g_slab_buf.Load(byte_offset);
        uint v1 = g_slab_buf.Load(byte_offset + 2048u);
        local_hash = ((v0 ^ (v1 >> 1u)) + 0x9E3779B9u) | 1u;
    }
    if (local_hash != 0u) {
        InterlockedAdd(s_group_acc, local_hash);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gtid.x == 0u && s_group_acc != 0u) {
        uint dummy = 0u;
        g_checksum_out.InterlockedAdd(g_checksum_slot * 4u, s_group_acc, dummy);
    }
}
)";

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

double bytes_to_gib(std::uint64_t b) noexcept {
    return static_cast<double>(b) / (1024.0 * 1024.0 * 1024.0);
}

double bytes_to_gb_decimal(std::uint64_t b) noexcept {
    return static_cast<double>(b) / 1'000'000'000.0;
}

double bytes_to_mib(std::uint64_t b) noexcept {
    return static_cast<double>(b) / (1024.0 * 1024.0);
}

struct LatencyStats {
    double mean_ns{0.0};
    double p50_ns{0.0};
    double p95_ns{0.0};
    double p99_ns{0.0};
    double max_ns{0.0};
};

LatencyStats compute_stats(std::vector<std::uint64_t> samples) {
    LatencyStats st{};
    if (samples.empty()) return st;
    std::sort(samples.begin(), samples.end());
    double sum = 0.0;
    for (auto v : samples) sum += static_cast<double>(v);
    st.mean_ns = sum / static_cast<double>(samples.size());
    auto pct = [&](double p) {
        const auto idx = static_cast<std::size_t>(p * static_cast<double>(samples.size() - 1u));
        return static_cast<double>(samples[idx]);
    };
    st.p50_ns = pct(0.50);
    st.p95_ns = pct(0.95);
    st.p99_ns = pct(0.99);
    st.max_ns = static_cast<double>(samples.back());
    return st;
}

struct FullBudgetSweepResult {
    std::string profile_name{};
    std::uint64_t title_cap_bytes{0};
    std::uint64_t soft_vram_cap_bytes{0};
    std::uint32_t vram_slab_count{0};
    std::uint32_t ram_chunk_count{0};
    MemoryFootprintSnapshot peak_footprint{};
    ResidencyOverheadBreakdown peak_residency_overhead{};
    GpuResidencyMetrics residency_metrics{};
    GpuHeapFragmentationStats frag_stats{};
    double gpu_sweep_ms{0.0};
    double cpu_sweep_ms{0.0};
    double total_sweep_ms{0.0};
    std::uint64_t post_teardown_committed_bytes{0};
    bool passed{false};
};

bool run_full_budget_active_sweep(
    const std::string& profile_name,
    const MemoryBudgetConfig& budget_cfg,
    std::uint32_t vram_slab_count,
    std::uint32_t ram_chunk_count,
    std::uint64_t soft_vram_cap_bytes,
    std::uint32_t gpu_batch_slabs,
    ShaderTranslator& translator,
    FullBudgetSweepResult& out) {
    out = FullBudgetSweepResult{};
    out.profile_name = profile_name;
    out.title_cap_bytes = budget_cfg.title_accessible_budget.value();
    out.soft_vram_cap_bytes = soft_vram_cap_bytes;
    out.vram_slab_count = vram_slab_count;
    out.ram_chunk_count = ram_chunk_count;

    constexpr std::uint64_t kSlabBytes = 64ULL * 1024ULL * 1024ULL;
    constexpr std::uint32_t kPagesPerSlab = static_cast<std::uint32_t>(kSlabBytes / 4096ULL);  // 16384

    auto cs_dxil_r = translator.compile_hlsl_in_process(
        kActiveVramSweepCsHlsl, GuestShaderStage::Compute, "cs_main", 0u);
    if (!cs_dxil_r.has_value()) {
        std::cerr << "[" << profile_name << "] failed to compile active sweep CS: "
                  << cs_dxil_r.error().message << "\n";
        return false;
    }

    MemoryBudgetTracker budget(budget_cfg);
    {
        GraphicsRuntimeConfig rcfg{};
        rcfg.device.enable_debug_layer = false;
        rcfg.device.enable_gpu_based_validation = false;
        rcfg.memory.default_placed_heap_size_bytes = kSlabBytes;
        rcfg.memory.upload_ring_capacity_bytes = 8ULL * 1024ULL * 1024ULL;
        rcfg.memory.max_placed_heaps = 256u;
        rcfg.budget = budget_cfg;

        auto rt_r = GraphicsRuntime::create(rcfg, nullptr, nullptr, &budget);
        if (!rt_r.has_value()) {
            std::cerr << "[" << profile_name << "] GraphicsRuntime::create failed: "
                      << rt_r.error().message << "\n";
            return false;
        }
        GraphicsRuntime& rt = **rt_r;

        auto res_r = GpuResidencyManager::create(
            rt.device(),
            rt.gpu_memory(),
            rt.timelines(),
            GpuResidencyConfig{.soft_residency_budget_bytes = soft_vram_cap_bytes});
        if (!res_r.has_value()) {
            std::cerr << "[" << profile_name << "] GpuResidencyManager::create failed\n";
            return false;
        }
        GpuResidencyManager& residency = **res_r;

        auto pso_cache_r = PipelineCache::create(rt.device(), rt.retirement(), 1);
        if (!pso_cache_r.has_value()) {
            std::cerr << "[" << profile_name << "] PipelineCache::create failed\n";
            return false;
        }
        PipelineCache& pso_cache = **pso_cache_r;

        RootSignatureDesc rs_desc{};
        rs_desc.allow_input_assembler = false;
        rs_desc.params = {
            RootParamDesc{RootParamKind::Constants32Bit, 0u, 0u, 4u, ShaderVisibility::All},
            RootParamDesc{RootParamKind::DescriptorTableUav, 0u, 0u, 2u, ShaderVisibility::All},
        };
        auto rs_r = pso_cache.create_root_signature(rs_desc);
        if (!rs_r.has_value()) return false;
        ComputePipelineDesc cp{};
        cp.root_signature = *rs_r;
        cp.cs_dxil = *cs_dxil_r;
        cp.debug_name = "M9_ActiveVramSweepCS";
        auto pso_r = pso_cache.get_or_create_compute(cp);
        if (!pso_r.has_value()) return false;

        // Checksum GPU buffer + Readback buffer (one uint32 slot per VRAM slab)
        const std::uint64_t chk_bytes = 65536ULL;
        auto chk_gpu_r = rt.gpu_memory().create_buffer(GpuBufferDesc{
            .size = ByteSize{chk_bytes},
            .domain = GpuHeapDomain::DefaultDeviceLocal,
            .allow_uav = true,
            .use_placed_suballocation = false,
            .debug_name = "M9_SweepChecksumGpu",
        });
        auto chk_zero_r = rt.gpu_memory().create_buffer(GpuBufferDesc{
            .size = ByteSize{chk_bytes},
            .domain = GpuHeapDomain::Upload,
            .use_placed_suballocation = false,
        });
        auto chk_rb_r = rt.gpu_memory().create_buffer(GpuBufferDesc{
            .size = ByteSize{chk_bytes},
            .domain = GpuHeapDomain::Readback,
            .use_placed_suballocation = false,
        });
        if (!chk_gpu_r || !chk_zero_r || !chk_rb_r) return false;

        auto chk_zero_info = rt.gpu_memory().query_resource(*chk_zero_r);
        auto chk_rb_info = rt.gpu_memory().query_resource(*chk_rb_r);
        if (!chk_zero_info || !chk_rb_info) return false;
        std::memset(chk_zero_info->mapped_cpu_ptr, 0, chk_bytes);

        // Zero-initialize checksum GPU buffer
        {
            auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct);
            if (!lease) return false;
            lease->recorder().transition_resource(
                rt.gpu_memory().native_resource(*chk_gpu_r),
                D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_COPY_DEST);
            lease->recorder().copy_buffer_region(
                rt.gpu_memory().native_resource(*chk_gpu_r), 0,
                rt.gpu_memory().native_resource(*chk_zero_r), 0, chk_bytes);
            lease->recorder().transition_resource(
                rt.gpu_memory().native_resource(*chk_gpu_r),
                D3D12_RESOURCE_STATE_COPY_DEST,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
            if (!tk) return false;
            (void)rt.direct_queue().wait_for_epoch_cpu(tk->epoch);
        }

        auto chk_uav_cpu_r = rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        if (!chk_uav_cpu_r) return false;
        if (!rt.descriptors().create_byte_address_buffer_uav(
                *chk_uav_cpu_r,
                rt.gpu_memory().native_resource(*chk_gpu_r),
                0u,
                static_cast<std::uint32_t>(chk_bytes / 4ULL))) {
            return false;
        }

        // 1. Allocate all N x 64 MiB placed VRAM slabs (keeping VRAM trimmed under cap during allocation!)
        struct SlabRecord {
            GpuResourceId res_id{};
            GpuHeapId heap_id{};
            CpuDescriptorHandle uav_cpu{};
            GpuDescriptorTableHandle uav_pair_gpu{};
        };
        std::vector<SlabRecord> slabs;
        slabs.reserve(vram_slab_count);

        for (std::uint32_t i = 0; i < vram_slab_count; ++i) {
            auto buf_r = rt.gpu_memory().create_buffer(GpuBufferDesc{
                .size = ByteSize{kSlabBytes},
                .domain = GpuHeapDomain::DefaultDeviceLocal,
                .allow_uav = true,
                .use_placed_suballocation = true,
                .debug_name = "M9_VramSlab",
            });
            if (!buf_r.has_value()) {
                std::cerr << "[" << profile_name << "] create_buffer slab " << i
                          << " failed: " << buf_r.error().message << "\n";
                return false;
            }
            auto info_r = rt.gpu_memory().query_resource(*buf_r);
            if (!info_r) return false;

            if (!residency.register_heap(info_r->heap_id, kSlabBytes, ResidencyPriority::Normal)) {
                return false;
            }
            auto uav_cpu = rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
            if (!uav_cpu) return false;
            if (!rt.descriptors().create_byte_address_buffer_uav(
                    *uav_cpu, info_r->resource, 0u, static_cast<std::uint32_t>(kSlabBytes / 4ULL))) {
                return false;
            }
            auto gpu_pair = rt.descriptors().allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, 2u);
            if (!gpu_pair) return false;
            if (!rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, *gpu_pair, 0u, *uav_cpu)) return false;
            if (!rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, *gpu_pair, 1u, *chk_uav_cpu_r)) return false;

            slabs.push_back(SlabRecord{*buf_r, info_r->heap_id, *uav_cpu, *gpu_pair});

            // Keep live resident VRAM bounded while allocating up to 8 GiB of slabs!
            if (((i + 1u) % 8u) == 0u) {
                (void)residency.trim_to_budget(1u + i);
            }
        }
        (void)residency.trim_to_budget(1000u);

        // 2. Allocate & Commit all M x 64 MiB Guest RAM chunks via PhysicalMemoryManager + GuestVaManager
        PhysicalMemoryManager phys_mgr(budget);
        auto va_r = GuestVaManager::create(
            GuestVaConfig{
                .aperture_size = binary_gib(16),
                .rebased_guest_base = pz::core::GuestVirtAddr{binary_gib(4).value()},
                .mode = AddressingMode::ApertureRebased,
                .partition_count = 16u,
            },
            budget,
            phys_mgr);
        if (!va_r.has_value()) {
            std::cerr << "[" << profile_name << "] GuestVaManager::create failed: "
                      << va_r.error().message << "\n";
            return false;
        }
        GuestVaManager& guest_va = **va_r;

        struct RamChunk {
            VaHandle va_handle{};
            PhysicalAllocationId phys_id{};
            std::uint64_t* host_ptr{nullptr};
        };
        std::vector<RamChunk> ram_chunks;
        ram_chunks.reserve(ram_chunk_count);
        for (std::uint32_t i = 0; i < ram_chunk_count; ++i) {
            auto vh = guest_va.reserve(VaReserveParams{.size = ByteSize{kSlabBytes}});
            auto pid = phys_mgr.allocate(PhysicalBackingDesc{
                .size = ByteSize{kSlabBytes},
                .max_access = pz::platform::vm::PageAccess::ReadWrite,
                .domain = BackingDomain::HostRamSection,
                .charge_title_budget = true,
            });
            if (!vh.has_value() || !pid.has_value()) {
                std::cerr << "[" << profile_name << "] reserve/allocate RAM chunk " << i << " failed\n";
                return false;
            }
            if (auto mp = guest_va.map_physical(
                    *vh, ByteSize{0}, ByteSize{kSlabBytes}, *pid, ByteSize{0},
                    pz::platform::vm::PageAccess::ReadWrite);
                !mp.has_value()) {
                std::cerr << "[" << profile_name << "] map_physical RAM chunk " << i
                          << " failed: " << mp.error().message << "\n";
                return false;
            }
            budget.record_mapped_bytes(ByteSize{kSlabBytes});
            const auto seg = guest_va.query_allocation(*vh);
            if (!seg.has_value()) return false;
            auto* ptr = reinterpret_cast<std::uint64_t*>(static_cast<std::uintptr_t>(seg->host_base.value()));
            ram_chunks.push_back(RamChunk{*vh, *pid, ptr});
        }
        // Also reserve 1.0 GiB (16 x 64 MiB) of unmapped Guest VA so Reserved > Committed cleanly
        std::vector<VaHandle> unmapped_va_handles;
        for (std::uint32_t u = 0; u < 16u; ++u) {
            if (auto uh = guest_va.reserve(VaReserveParams{.size = ByteSize{kSlabBytes}}); uh.has_value()) {
                unmapped_va_handles.push_back(*uh);
            }
        }

        // 3. ACTIVE FULL-BUDGET SWEEP (ALL VRAM SLABS ON GPU + ALL RAM CHUNKS ON CPU!)
        budget.reset_active_access_window();
        const auto sweep_t0 = MonotonicClock::now();

        // 3a. GPU Active Sweep across ALL `vram_slab_count` slabs in residency-bounded batches
        const auto gpu_t0 = MonotonicClock::now();
        std::uint64_t frame_idx = 2000u;
        for (std::uint32_t base = 0; base < vram_slab_count; base += gpu_batch_slabs) {
            const std::uint32_t end = (std::min)(vram_slab_count, base + gpu_batch_slabs);
            std::vector<GpuHeapId> batch_heaps;
            batch_heaps.reserve(end - base);
            for (std::uint32_t i = base; i < end; ++i) {
                batch_heaps.push_back(slabs[i].heap_id);
            }

            ++frame_idx;
            if (auto er = residency.ensure_resident(batch_heaps, frame_idx); !er.has_value()) {
                std::cerr << "[" << profile_name << "] ensure_resident failed at batch " << base
                          << ": " << er.error().message << "\n";
                return false;
            }

            auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct);
            if (!lease) return false;
            ID3D12DescriptorHeap* heaps[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
            lease->recorder().set_descriptor_heaps(heaps);
            lease->recorder().set_compute_pipeline(
                pso_cache.native_root_signature(*rs_r),
                pso_cache.native_pipeline(*pso_r));

            for (std::uint32_t i = base; i < end; ++i) {
                const std::array<std::uint32_t, 4> params = {i, kPagesPerSlab, 0x900Du, i};
                lease->recorder().set_compute_root_32bit_constants(0u, 4u, params.data(), 0u);
                lease->recorder().set_compute_root_descriptor_table(
                    1u, D3D12_GPU_DESCRIPTOR_HANDLE{slabs[i].uav_pair_gpu.gpu_handle_ptr});
                lease->recorder().dispatch(kPagesPerSlab / 64u, 1u, 1u);
            }
            lease->recorder().uav_barrier(rt.gpu_memory().native_resource(*chk_gpu_r));

            auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
            if (!tk) return false;
            residency.record_queue_submission(batch_heaps, GpuQueueType::Direct, tk->epoch);
            if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk->epoch); !w.has_value()) return false;
            (void)rt.poll_and_reclaim();
        }

        // Copy per-slab GPU checksums to Readback and verify EVERY slab produced a non-zero checksum!
        {
            auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct);
            if (!lease) return false;
            lease->recorder().transition_resource(
                rt.gpu_memory().native_resource(*chk_gpu_r),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COPY_SOURCE);
            lease->recorder().copy_buffer_region(
                rt.gpu_memory().native_resource(*chk_rb_r), 0,
                rt.gpu_memory().native_resource(*chk_gpu_r), 0, chk_bytes);
            auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
            if (!tk) return false;
            if (auto w = rt.direct_queue().wait_for_epoch_cpu(tk->epoch); !w.has_value()) return false;
        }

        const auto* gpu_chk_words = reinterpret_cast<const std::uint32_t*>(chk_rb_info->mapped_cpu_ptr);
        std::uint64_t gpu_fnv_checksum = 14695981039346656037ULL;
        std::uint32_t nonzero_gpu_slabs = 0;
        for (std::uint32_t i = 0; i < vram_slab_count; ++i) {
            if (gpu_chk_words[i] != 0u) {
                ++nonzero_gpu_slabs;
            }
            gpu_fnv_checksum ^= static_cast<std::uint64_t>(gpu_chk_words[i]);
            gpu_fnv_checksum *= 1099511628211ULL;
        }
        const double gpu_ms =
            static_cast<double>(elapsed_between(gpu_t0, MonotonicClock::now()).nanoseconds) / 1e6;
        budget.record_active_gpu_access(
            ByteSize{static_cast<std::uint64_t>(nonzero_gpu_slabs) * kSlabBytes},
            gpu_fnv_checksum);

        // 3b. CPU Active Sweep across ALL `ram_chunk_count` Guest RAM chunks (every 4 KiB page)
        const auto cpu_t0 = MonotonicClock::now();
        std::uint64_t cpu_fnv_checksum = 14695981039346656037ULL;
        for (std::uint32_t c = 0; c < ram_chunk_count; ++c) {
            auto* base_u64 = reinterpret_cast<volatile std::uint64_t*>(ram_chunks[c].host_ptr);
            for (std::uint64_t p = 0; p < kPagesPerSlab; ++p) {
                const std::uint64_t idx = p * (4096ULL / sizeof(std::uint64_t));
                const std::uint64_t val =
                    ((static_cast<std::uint64_t>(c) + 1ULL) * 0x9E3779B97F4A7C15ULL) ^
                    ((p + 1ULL) * 0xBF58476D1CE4E5B9ULL);
                base_u64[idx] = val;
                const std::uint64_t rd = base_u64[idx];
                cpu_fnv_checksum ^= rd;
                cpu_fnv_checksum *= 1099511628211ULL;
            }
        }
        const double cpu_ms =
            static_cast<double>(elapsed_between(cpu_t0, MonotonicClock::now()).nanoseconds) / 1e6;
        budget.record_active_cpu_access(
            ByteSize{static_cast<std::uint64_t>(ram_chunk_count) * kSlabBytes},
            cpu_fnv_checksum);

        const double total_ms =
            static_cast<double>(elapsed_between(sweep_t0, MonotonicClock::now()).nanoseconds) / 1e6;

        // Capture peak metrics, 5-category MemoryFootprintSnapshot & ResidencyOverheadBreakdown!
        const auto rm = residency.metrics();
        const auto oh = residency.residency_overhead_breakdown();
        const auto frag = rt.gpu_memory().fragmentation_stats();
        const auto gm = rt.gpu_memory().metrics();
        const auto fp = budget.footprint_snapshot(
            rm.resident_heap_bytes,
            oh.actual_dxgi_local_usage_bytes,
            0ULL,
            gm.persistent_heap_reserved_bytes);

        out.peak_footprint = fp;
        out.peak_residency_overhead = oh;
        out.residency_metrics = rm;
        out.frag_stats = frag;
        out.gpu_sweep_ms = gpu_ms;
        out.cpu_sweep_ms = cpu_ms;
        out.total_sweep_ms = total_ms;

        // Clean Teardown (verify 0 B leak!)
        for (const auto& uh : unmapped_va_handles) {
            (void)guest_va.release(uh);
        }
        for (const auto& rc : ram_chunks) {
            (void)guest_va.unmap_range(rc.va_handle, ByteSize{0}, ByteSize{kSlabBytes});
            budget.release_mapped_bytes(ByteSize{kSlabBytes});
            (void)guest_va.release(rc.va_handle);
            (void)phys_mgr.release(rc.phys_id);
        }
        (void)rt.wait_for_gpu_idle();
        for (const auto& s : slabs) {
            residency.unregister_heap(s.heap_id);
            (void)rt.descriptors().retire_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, s.uav_pair_gpu, {});
            (void)rt.descriptors().free_cpu_descriptor(s.uav_cpu);
            (void)rt.gpu_memory().retire_resource(s.res_id, {});
        }
        (void)rt.descriptors().free_cpu_descriptor(*chk_uav_cpu_r);
        (void)rt.gpu_memory().retire_resource(*chk_gpu_r, {});
        (void)rt.gpu_memory().retire_resource(*chk_zero_r, {});
        (void)rt.gpu_memory().retire_resource(*chk_rb_r, {});
        (void)rt.poll_and_reclaim();
        pso_cache.shutdown();
        (void)rt.shutdown();

        out.passed = (nonzero_gpu_slabs == vram_slab_count) &&
                     (fp.gpu_touch_checksum != 0ULL) &&
                     (fp.cpu_touch_checksum != 0ULL) &&
                     (rm.eviction_count > 0ULL) &&
                     (rm.make_resident_count > 0ULL) &&
                     (rm.resident_heap_bytes <= soft_vram_cap_bytes);
    }

    const auto post_snap = budget.snapshot();
    out.post_teardown_committed_bytes = post_snap.committed_physical_backing_bytes;
    out.passed = out.passed && (out.post_teardown_committed_bytes == 0ULL);
    return out.passed;
}

}  // namespace

int main(int argc, char** argv) {
    std::string external_shader_dir;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--shader-dir" && i + 1 < argc) {
            external_shader_dir = argv[++i];
        }
    }
    if (external_shader_dir.empty()) {
#ifdef PZ_EXTERNAL_ASSETS_DIR
        const auto compiled_dir = std::filesystem::path(PZ_EXTERNAL_ASSETS_DIR) / "shaders";
        if (std::filesystem::exists(compiled_dir / "m9_external_bindless_sm66_ps.dxil")) {
            external_shader_dir = compiled_dir.string();
        }
#endif
    }
    if (external_shader_dir.empty()) {
        const auto exe_dir = std::filesystem::path(argv[0]).parent_path();
        const std::array<std::filesystem::path, 3> candidates = {
            exe_dir / "external_assets" / "shaders",
            exe_dir.parent_path() / "external_assets" / "shaders",
            std::filesystem::current_path() / "external_assets" / "shaders",
        };
        for (const auto& c : candidates) {
            if (std::filesystem::exists(c / "m9_external_bindless_sm66_ps.dxil")) {
                external_shader_dir = c.string();
                break;
            }
        }
    }

    std::cout << std::fixed << std::setprecision(3);
    std::cout << "=============================================================================\n";
    std::cout << "Project Zero — Milestone 9 Compatibility, Bindless, Tiled & Full-Budget Bench\n";
    std::cout << "=============================================================================\n";

    // Hardware summary
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    LARGE_INTEGER qpc_freq{};
    QueryPerformanceFrequency(&qpc_freq);

    std::cout << "CPU: " << cpu_brand_string() << " (" << si.dwNumberOfProcessors << " logical threads)\n";
    std::cout << "Host Physical RAM: " << bytes_to_gib(ms.ullTotalPhys) << " GiB\n";
    std::cout << "QPC Frequency: " << qpc_freq.QuadPart << " Hz\n";
    std::cout << "External Shader Dir: "
              << (external_shader_dir.empty() ? "<in-process SM 6.6 fallback>" : external_shader_dir)
              << "\n\n";

    auto translator_r = ShaderTranslator::create();
    if (!translator_r.has_value()) {
        std::cerr << "FATAL: ShaderTranslator::create failed: " << translator_r.error().message << "\n";
        return 1;
    }
    ShaderTranslator& translator = **translator_r;

    // -------------------------------------------------------------------------
    // Benchmark 1, 2 & 3 on Live D3D12 Runtime (Release, DebugLayer=OFF, GBV=OFF)
    // -------------------------------------------------------------------------
    {
        GraphicsRuntimeConfig rcfg{};
        rcfg.device.enable_debug_layer = false;
        rcfg.device.enable_gpu_based_validation = false;
        auto rt_r = GraphicsRuntime::create(rcfg);
        if (!rt_r.has_value()) {
            std::cerr << "FATAL: GraphicsRuntime::create failed: " << rt_r.error().message << "\n";
            return 1;
        }
        GraphicsRuntime& rt = **rt_r;
        const auto& cap = rt.device().capabilities();
        const auto tier = TiledTextureManager::probe_tiled_resources_tier(rt.device());
        const auto dxgi_b = rt.device().query_dxgi_memory_budget();

        std::cout << "GPU Adapter: " << cap.adapter_name
                  << " (VID=0x" << std::hex << cap.vendor_id << ", DID=0x" << cap.device_id << std::dec << ")\n";
        std::cout << "Dedicated VRAM: " << bytes_to_mib(cap.dedicated_vram_bytes) << " MiB";
        if (dxgi_b.has_value()) {
            std::cout << " | Live DXGI Local Budget: " << bytes_to_mib(dxgi_b->local_budget_bytes) << " MiB";
        }
        std::cout << "\nFeature Level: 0x" << std::hex << cap.max_feature_level
                  << " | Max SM: 0x" << cap.max_shader_model << std::dec
                  << " | TiledResourcesTier: " << static_cast<int>(tier)
                  << " | GPU_UPLOAD: " << (cap.gpu_upload_heap_supported ? "yes" : "no")
                  << " | EnhancedBarriers: " << (cap.enhanced_barriers_supported ? "yes" : "no") << "\n\n";

        auto ingestor_r = ExternalDxilIngestor::create(&rt.device());
        auto tiled_r = TiledTextureManager::create(rt.device(), rt.gpu_memory(), rt.retirement());
        if (!ingestor_r || !tiled_r) {
            std::cerr << "FATAL: failed to create ExternalDxilIngestor or TiledTextureManager\n";
            return 1;
        }
        ExternalDxilIngestor& ingestor = **ingestor_r;
        TiledTextureManager& tiled_mgr = **tiled_r;

        // --- Benchmark 1: External DXIL IDxcValidator + Reflection + Cache Hit ---
        std::vector<std::byte> ps_full_bytes;
        std::vector<std::byte> ps_strip_bytes;
        if (!external_shader_dir.empty()) {
            auto load_file = [](const std::filesystem::path& p) -> std::vector<std::byte> {
                std::ifstream f(p, std::ios::binary | std::ios::ate);
                if (!f) return {};
                const auto sz = f.tellg();
                std::vector<std::byte> out(static_cast<std::size_t>(sz));
                f.seekg(0);
                f.read(reinterpret_cast<char*>(out.data()), sz);
                return out;
            };
            const std::filesystem::path dir(external_shader_dir);
            ps_full_bytes = load_file(dir / "m9_external_bindless_sm66_ps.dxil");
            ps_strip_bytes = load_file(dir / "m9_external_bindless_sm66_ps_stripped.dxil");
        }
        if (ps_full_bytes.empty()) {
            auto c = translator.compile_hlsl_in_process(
                "cbuffer P:register(b0){uint i;uint s;}; float4 main(float2 uv:TEXCOORD0):SV_Target0{"
                "Texture2D<float4> t=ResourceDescriptorHeap[i]; SamplerState smp=SamplerDescriptorHeap[s];"
                "return t.SampleLevel(smp,uv,0.0f);}",
                GuestShaderStage::Pixel, "main", 6u);
            if (!c) return 1;
            ps_full_bytes = std::move(*c);
        }

        std::vector<std::uint64_t> cold_full_ns;
        std::vector<std::uint64_t> cold_strip_ns;
        for (int i = 0; i < 20; ++i) {
            ingestor.clear_cache();
            const auto t0 = MonotonicClock::now();
            auto r = ingestor.ingest_dxil_bytes(ps_full_bytes, "bench_ps_full");
            const auto dt = elapsed_between(t0, MonotonicClock::now()).nanoseconds;
            if (!r) {
                std::cerr << "DXIL full ingestion failed: " << r.error().message << "\n";
                return 1;
            }
            cold_full_ns.push_back(dt);
        }
        if (!ps_strip_bytes.empty()) {
            for (int i = 0; i < 20; ++i) {
                ingestor.clear_cache();
                const auto t0 = MonotonicClock::now();
                auto r = ingestor.ingest_dxil_bytes(ps_strip_bytes, "bench_ps_stripped");
                const auto dt = elapsed_between(t0, MonotonicClock::now()).nanoseconds;
                if (!r || !r->metadata.reflection_stripped || !r->metadata.uses_resource_descriptor_heap) {
                    std::cerr << "DXIL stripped ingestion failed!\n";
                    return 1;
                }
                cold_strip_ns.push_back(dt);
            }
        }
        // Warm cache hits
        ingestor.clear_cache();
        (void)ingestor.ingest_dxil_bytes(ps_full_bytes, "bench_ps_warm");
        std::vector<std::uint64_t> warm_hit_ns;
        warm_hit_ns.reserve(5000);
        for (int i = 0; i < 5000; ++i) {
            const auto t0 = MonotonicClock::now();
            auto r = ingestor.ingest_dxil_bytes(ps_full_bytes, "bench_ps_warm");
            const auto dt = elapsed_between(t0, MonotonicClock::now()).nanoseconds;
            if (!r || !r->cache_hit) return 1;
            warm_hit_ns.push_back(dt);
        }

        const auto cf_st = compute_stats(cold_full_ns);
        const auto wh_st = compute_stats(warm_hit_ns);
        std::cout << "[Bench 1] External SM 6.6 DXIL Ingestion (IDxcValidator + Reflection):\n";
        std::cout << "  Cold Full-Reflect (20 runs, " << ps_full_bytes.size() << " B): "
                  << "mean=" << (cf_st.mean_ns / 1000.0) << " us, p50=" << (cf_st.p50_ns / 1000.0)
                  << " us, p95=" << (cf_st.p95_ns / 1000.0) << " us\n";
        if (!cold_strip_ns.empty()) {
            const auto cs_st = compute_stats(cold_strip_ns);
            std::cout << "  Cold -Qstrip_reflect (20 runs, " << ps_strip_bytes.size() << " B): "
                      << "mean=" << (cs_st.mean_ns / 1000.0) << " us, p50=" << (cs_st.p50_ns / 1000.0)
                      << " us, p95=" << (cs_st.p95_ns / 1000.0) << " us\n";
        }
        std::cout << "  Warm Lock-Level-0.46 Cache Hit (5000 runs): "
                  << "mean=" << wh_st.mean_ns << " ns, p50=" << wh_st.p50_ns
                  << " ns, p95=" << wh_st.p95_ns << " ns\n\n";

        // --- Benchmark 2: Standard 64 KiB Morton Detiling & Packed 16-bit Conversion ---
        {
            constexpr std::uint32_t kDim = 1024u;
            std::vector<std::byte> rgba_lin(kDim * kDim * 4u, std::byte{0x5Au});
            auto rgba_mort = encode_linear_to_morton_64kb(GuestTextureFormat::RGBA8_UNORM, kDim, kDim, rgba_lin, kDim * 4u);
            if (!rgba_mort) return 1;

            std::vector<std::uint64_t> detile_rgba_ns;
            for (int i = 0; i < 20; ++i) {
                std::uint32_t pitch = 0;
                const auto t0 = MonotonicClock::now();
                auto r = detile_morton_64kb_to_d3d12_linear(GuestTextureFormat::RGBA8_UNORM, kDim, kDim, *rgba_mort, pitch);
                const auto dt = elapsed_between(t0, MonotonicClock::now()).nanoseconds;
                if (!r || pitch != 4096u) return 1;
                detile_rgba_ns.push_back(dt);
            }
            const auto dr_st = compute_stats(detile_rgba_ns);
            const double rgba_mibs = (4.0 / (dr_st.mean_ns / 1e9));

            std::vector<std::byte> bc7_lin((kDim / 4u) * (kDim / 4u) * 16u, std::byte{0x40u});
            auto bc7_mort = encode_linear_to_morton_64kb(GuestTextureFormat::BC7_UNORM, kDim, kDim, bc7_lin, (kDim / 4u) * 16u);
            if (!bc7_mort) return 1;
            std::vector<std::uint64_t> detile_bc7_ns;
            for (int i = 0; i < 20; ++i) {
                std::uint32_t pitch = 0;
                const auto t0 = MonotonicClock::now();
                auto r = detile_morton_64kb_to_d3d12_linear(GuestTextureFormat::BC7_UNORM, kDim, kDim, *bc7_mort, pitch);
                const auto dt = elapsed_between(t0, MonotonicClock::now()).nanoseconds;
                if (!r) return 1;
                detile_bc7_ns.push_back(dt);
            }
            const auto db_st = compute_stats(detile_bc7_ns);
            const double bc7_mibs = (1.0 / (db_st.mean_ns / 1e9));

            std::vector<std::byte> p565(kDim * kDim * 2u, std::byte{0x3Cu});
            std::vector<std::uint64_t> conv_565_ns;
            for (int i = 0; i < 20; ++i) {
                const auto t0 = MonotonicClock::now();
                auto r = convert_packed_format_to_rgba8(GuestTextureFormat::B5G6R5_UNORM, kDim, kDim, p565);
                const auto dt = elapsed_between(t0, MonotonicClock::now()).nanoseconds;
                if (!r) return 1;
                conv_565_ns.push_back(dt);
            }
            const auto c5_st = compute_stats(conv_565_ns);
            const double c5_mibs = (4.0 / (c5_st.mean_ns / 1e9));

            std::cout << "[Bench 2] Standard 64 KiB Morton Detiling & Packed 16-bit Conversion (1024x1024):\n";
            std::cout << "  Morton RGBA8 Detile (4.00 MiB): mean=" << (dr_st.mean_ns / 1e6)
                      << " ms, p95=" << (dr_st.p95_ns / 1e6) << " ms (" << rgba_mibs << " MiB/s)\n";
            std::cout << "  Morton BC7 Detile   (1.00 MiB): mean=" << (db_st.mean_ns / 1e6)
                      << " ms, p95=" << (db_st.p95_ns / 1e6) << " ms (" << bc7_mibs << " MiB/s)\n";
            std::cout << "  B5G6R5 -> RGBA8     (4.00 MiB out): mean=" << (c5_st.mean_ns / 1e6)
                      << " ms, p95=" << (c5_st.p95_ns / 1e6) << " ms (" << c5_mibs << " MiB/s)\n\n";
        }

        // --- Benchmark 3: M9 Bindless + Tiled + Aliasing Differential Parity ---
        {
            const auto t0 = MonotonicClock::now();
            auto diff_r = DifferentialRenderValidator::run_m9_bindless_and_tiled_suite(
                rt, ingestor, tiled_mgr, external_shader_dir, 256u, 256u, true);
            const double diff_ms =
                static_cast<double>(elapsed_between(t0, MonotonicClock::now()).nanoseconds) / 1e6;
            if (!diff_r.has_value()) {
                std::cerr << "FATAL: M9 differential suite failed: " << diff_r.error().message << "\n";
                return 1;
            }
            std::cout << "[Bench 3] M9 Differential Validation (SM 6.6 Bindless + Tiled + Aliasing, StrictExactOnly):\n";
            std::cout << "  Suite Elapsed: " << diff_ms << " ms | All Passed: "
                      << (diff_r->all_passed ? "YES" : "NO")
                      << " | Total Fallbacks: " << diff_r->total_fallback_substitutions << "\n";
            for (const auto& p : diff_r->passes) {
                std::cout << "    - " << std::left << std::setw(42) << p.pass_name << std::right
                          << " max_diff=" << p.max_channel_diff
                          << " mean_abs=" << p.mean_abs_diff
                          << " over_1ulp=" << p.mismatched_pixels_over_1_ulp
                          << " fallbacks=" << p.fallback_substitutions
                          << " [" << (p.passed ? "PASS" : "FAIL") << "]\n";
            }
            std::cout << "\n";
            if (!diff_r->all_passed) {
                return 1;
            }
        }

        tiled_mgr.shutdown();
        (void)rt.shutdown();
    }

    // -------------------------------------------------------------------------
    // Benchmark 4: Series S Full-Budget Active Working-Set Sweep (7.00 GiB / 7.6 GB)
    // -------------------------------------------------------------------------
    FullBudgetSweepResult series_s{};
    const bool s_ok = run_full_budget_active_sweep(
        "Series S Full-Budget (7.00 GiB = 7.52 GB / 7.6 GB Cap)",
        MemoryBudgetConfig::series_s_pressure_profile(),
        72u,                              // 72 x 64 MiB = 4.50 GiB VRAM placed slabs
        40u,                              // 40 x 64 MiB = 2.50 GiB Guest RAM -> 7.00 GiB total!
        3ULL * 1024ULL * 1024ULL * 1024ULL,  // 3.00 GiB VRAM residency cap
        40u,                              // 40 slabs/batch (2.50 GiB < 3.00 GiB cap)
        translator,
        series_s);

    auto print_sweep = [](const char* tag, const FullBudgetSweepResult& r) {
        const auto& fp = r.peak_footprint;
        const auto& oh = r.peak_residency_overhead;
        const auto& rm = r.residency_metrics;
        const double pct_cap =
            (static_cast<double>(fp.committed_bytes) / static_cast<double>(r.title_cap_bytes)) * 100.0;
        std::cout << tag << " " << r.profile_name << " [" << (r.passed ? "PASS" : "FAIL") << "]:\n";
        std::cout << "  Title Cap: " << bytes_to_gb_decimal(r.title_cap_bytes) << " GB ("
                  << bytes_to_gib(r.title_cap_bytes) << " GiB) | Soft VRAM Residency Cap: "
                  << bytes_to_gib(r.soft_vram_cap_bytes) << " GiB\n";
        std::cout << "  [5-Category Memory Footprint]:\n";
        std::cout << "    1. Reserved:          " << bytes_to_gib(fp.reserved_bytes) << " GiB\n";
        std::cout << "    2. Committed:         " << bytes_to_gib(fp.committed_bytes) << " GiB ("
                  << bytes_to_gb_decimal(fp.committed_bytes) << " GB = " << pct_cap << "% of cap)\n";
        std::cout << "    3. Resident (Logical):" << bytes_to_gib(fp.resident_bytes) << " GiB\n";
        std::cout << "    4. Mapped:            " << bytes_to_gib(fp.mapped_bytes) << " GiB\n";
        std::cout << "    5. Actively Accessed: " << bytes_to_gib(fp.actively_accessed_bytes) << " GiB"
                  << " (GPU=" << bytes_to_gib(fp.gpu_active_bytes) << " GiB, CPU="
                  << bytes_to_gib(fp.cpu_active_bytes) << " GiB)\n";
        std::cout << "    Checksums:            GPU=0x" << std::hex << fp.gpu_touch_checksum
                  << " | CPU=0x" << fp.cpu_touch_checksum << std::dec << "\n";
        std::cout << "    Host OS Counters:     WorkingSet=" << bytes_to_gib(fp.process_working_set_bytes)
                  << " GiB | PrivateCommit=" << bytes_to_gib(fp.process_private_bytes) << " GiB\n";
        std::cout << "  [ResidencyOverheadBreakdown (ADR-047)]:\n";
        std::cout << "    Logical Resident Placed Heaps: " << bytes_to_mib(oh.logical_resident_placed_heap_bytes) << " MiB\n";
        std::cout << "    Non-Placed Committed GPU:      " << bytes_to_mib(oh.non_placed_committed_gpu_bytes) << " MiB\n";
        std::cout << "    Actual DXGI Local Usage:       " << bytes_to_mib(oh.actual_dxgi_local_usage_bytes) << " MiB\n";
        std::cout << "    Actual DXGI Non-Local Usage:   " << bytes_to_mib(oh.actual_dxgi_non_local_usage_bytes) << " MiB\n";
        std::cout << "    Driver & Metadata Overhead:    " << bytes_to_mib(oh.driver_and_metadata_overhead_bytes) << " MiB\n";
        std::cout << "  [Residency Paging & Sweep Performance]:\n";
        std::cout << "    MakeResident ops=" << rm.make_resident_count << " ("
                  << (static_cast<double>(rm.make_resident_time_ns) / 1e6) << " ms total) | "
                  << "Evict ops=" << rm.eviction_count << " ("
                  << (static_cast<double>(rm.evict_time_ns) / 1e6) << " ms total)\n";
        std::cout << "    Active Sweep Elapsed: GPU=" << r.gpu_sweep_ms << " ms | CPU="
                  << r.cpu_sweep_ms << " ms | Total=" << r.total_sweep_ms << " ms\n";
        std::cout << "    Heap External Frag Ratio: " << r.frag_stats.external_fragmentation_ratio
                  << " | Post-Teardown Residual Committed: " << r.post_teardown_committed_bytes << " B\n\n";
    };

    print_sweep("[Bench 4]", series_s);

    // -------------------------------------------------------------------------
    // Benchmark 5: Series X Full-Budget Active Working-Set Sweep (12.25 GiB / 13.5 GB)
    // -------------------------------------------------------------------------
    FullBudgetSweepResult series_x{};
    const bool x_ok = run_full_budget_active_sweep(
        "Series X Full-Budget (12.25 GiB = 13.15 GB / 13.5 GB Cap)",
        MemoryBudgetConfig::series_x_pressure_profile(),
        128u,                             // 128 x 64 MiB = 8.00 GiB VRAM placed slabs
        68u,                              // 68 x 64 MiB = 4.25 GiB Guest RAM -> 12.25 GiB total!
        5ULL * 1024ULL * 1024ULL * 1024ULL,  // 5.00 GiB VRAM residency cap
        64u,                              // 64 slabs/batch (4.00 GiB < 5.00 GiB cap)
        translator,
        series_x);

    print_sweep("[Bench 5]", series_x);

    return (s_ok && x_ok) ? 0 : 1;
}
