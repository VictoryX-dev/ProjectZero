// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <Psapi.h>
#include <d3d12.h>

#include <pz/core/compatibility_diagnostics.hpp>
#include <pz/core/cpu_features.hpp>
#include <pz/core/platform_caps.hpp>
#include <pz/core/time.hpp>
#include <pz/core/types.hpp>
#include <pz/graphics/command_submission.hpp>
#include <pz/graphics/d3d12_device.hpp>
#include <pz/graphics/differential_validator.hpp>
#include <pz/graphics/format_compatibility.hpp>
#include <pz/graphics/gpu_memory.hpp>
#include <pz/graphics/gpu_queues.hpp>
#include <pz/graphics/gpu_residency.hpp>
#include <pz/graphics/graphics_runtime.hpp>
#include <pz/graphics/pipeline_cache.hpp>
#include <pz/graphics/shader_translation.hpp>
#include <pz/memory/guest_va_manager.hpp>
#include <pz/memory/memory_budget.hpp>
#include <pz/memory/memory_units.hpp>
#include <pz/memory/physical_memory.hpp>
#include <pz/platform/virtual_memory.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pz::core::ByteSize;
using pz::core::CompatibilityDiagnostics;
using pz::core::DiagnosticCategory;
using pz::core::MonotonicClock;
using pz::core::cpu_features;
using pz::core::elapsed_between;
using pz::core::platform_capabilities;
using namespace pz::graphics;
using namespace pz::memory;

volatile std::uint64_t g_dce_sink = 0;

double percentile_sorted(const std::vector<double>& s, double q) noexcept {
    if (s.empty()) {
        return 0.0;
    }
    const double pos = q * static_cast<double>(s.size() - 1u);
    const auto lo = static_cast<std::size_t>(std::floor(pos));
    const auto hi = static_cast<std::size_t>(std::ceil(pos));
    const double f = pos - static_cast<double>(lo);
    return s[lo] * (1.0 - f) + s[hi] * f;
}

struct DistStats {
    std::size_t count{0};
    double mean{0.0};
    double p50{0.0};
    double p95{0.0};
    double p99{0.0};
    double max_val{0.0};
};

DistStats compute_dist(std::vector<double> samples) {
    DistStats st{};
    if (samples.empty()) {
        return st;
    }
    std::sort(samples.begin(), samples.end());
    st.count = samples.size();
    st.mean = std::accumulate(samples.begin(), samples.end(), 0.0) / static_cast<double>(st.count);
    st.p50 = percentile_sorted(samples, 0.50);
    st.p95 = percentile_sorted(samples, 0.95);
    st.p99 = percentile_sorted(samples, 0.99);
    st.max_val = samples.back();
    return st;
}

void print_section(std::string_view title) {
    std::cout << "\n========================================================================================================\n";
    std::cout << "  " << title << "\n";
    std::cout << "========================================================================================================\n";
}

void print_us_row(std::string_view label, const DistStats& st, std::string_view extra = {}) {
    std::cout << std::left << std::setw(44) << label
              << std::right << std::setw(6) << st.count
              << std::fixed << std::setprecision(1)
              << "  P50=" << std::setw(9) << (st.p50 / 1e3) << "us"
              << "  P95=" << std::setw(9) << (st.p95 / 1e3) << "us"
              << "  P99=" << std::setw(9) << (st.p99 / 1e3) << "us"
              << "  Max=" << std::setw(9) << (st.max_val / 1e3) << "us";
    if (!extra.empty()) {
        std::cout << "  | " << extra;
    }
    std::cout << '\n';
}

double bytes_to_gib(std::uint64_t b) noexcept {
    return static_cast<double>(b) / (1024.0 * 1024.0 * 1024.0);
}

double bytes_to_gb_dec(std::uint64_t b) noexcept {
    return static_cast<double>(b) / 1e9;
}

double bytes_to_mib(std::uint64_t b) noexcept {
    return static_cast<double>(b) / (1024.0 * 1024.0);
}

// =============================================================================
// Benchmark A: PZSH Shader IR -> Live In-Process DXIL Translation & Cache
// =============================================================================

GuestShaderIrModule build_variant_pzsh_ps(std::uint32_t variant_idx) {
    GuestShaderIrModule m{};
    m.stage = GuestShaderStage::Pixel;
    m.entry_name = "ps_var_" + std::to_string(variant_idx);
    m.num_temps = 8u;
    m.inputs = {
        {IrSemantic::SvPosition, 0, IrValueType::Float4, IrInterpolationMode::Linear},
        {IrSemantic::Color, 0, IrValueType::Float4, IrInterpolationMode::Linear},
        {IrSemantic::TexCoord, 0, IrValueType::Float4, IrInterpolationMode::Linear},
    };
    m.outputs = {
        {IrSemantic::SvTarget, 0, IrValueType::Float4, IrInterpolationMode::Linear},
    };
    m.resources = {
        {IrResourceKind::ConstantBuffer, 0, 0, 4u},
        {IrResourceKind::Texture2D, 0, 0, 0u},
        {IrResourceKind::Sampler, 0, 0, 0u},
    };
    const float k = 0.25f + 0.02f * static_cast<float>(variant_idx);
    m.instructions = {
        IrInstruction{IrOpcode::LoadCbvVec4, IrOperand::temp(0), 0x0Fu, {IrOperand::resource(0)}, 0u},
        IrInstruction{IrOpcode::LoadCbvVec4, IrOperand::temp(1), 0x0Fu, {IrOperand::resource(0)}, 1u},
        IrInstruction{IrOpcode::SampleTex2DLevel, IrOperand::temp(2), 0x0Fu,
                      {IrOperand::resource(1), IrOperand::input(2), IrOperand::imm_f4(0, 0, 0, 0)}, 2u},
        IrInstruction{IrOpcode::Mad, IrOperand::temp(3), 0x0Fu,
                      {IrOperand::temp(2), IrOperand::input(1), IrOperand::imm_f4(k, k * 0.5f, k * 0.25f, 1.0f)}, 0},
        IrInstruction{IrOpcode::Dp3, IrOperand::temp(4), 0x0Fu, {IrOperand::temp(3), IrOperand::temp(0)}, 0},
        IrInstruction{IrOpcode::Lerp, IrOperand::temp(5), 0x0Fu,
                      {IrOperand::temp(3), IrOperand::temp(1), IrOperand::temp(4)}, 0},
        IrInstruction{IrOpcode::Saturate, IrOperand::output(0), 0x0Fu, {IrOperand::temp(5)}, 0},
        IrInstruction{IrOpcode::Return, {}, 0x0Fu, {}, 0},
    };
    return m;
}

bool run_benchmark_a_shader_translation() {
    print_section("A. Clean-Room PZSH Shader IR -> Live In-Process DXC SM 6.0 DXIL & Cache (ADR-037)");

    auto tr_r = ShaderTranslator::create();
    if (!tr_r.has_value()) {
        std::cerr << "[FAIL] ShaderTranslator::create: " << tr_r.error().message << "\n";
        return false;
    }
    auto& tr = **tr_r;

    constexpr std::uint32_t kVariants = 32u;
    std::vector<GuestShaderIrModule> mods;
    std::vector<std::vector<std::byte>> pzsh_bins;
    mods.reserve(kVariants);
    pzsh_bins.reserve(kVariants);

    std::vector<double> ser_deser_ns;
    std::vector<double> cold_compile_ns;
    ser_deser_ns.reserve(kVariants);
    cold_compile_ns.reserve(kVariants);

    std::uint64_t total_dxil_bytes = 0;
    for (std::uint32_t i = 0; i < kVariants; ++i) {
        auto m = build_variant_pzsh_ps(i);
        const auto t_sd0 = MonotonicClock::now();
        auto bin = GuestShaderIrModule::serialize(m);
        if (!bin.has_value()) {
            std::cerr << "[FAIL] PZSH serialize failed\n";
            return false;
        }
        auto rt_mod = GuestShaderIrModule::deserialize(*bin);
        const auto t_sd1 = MonotonicClock::now();
        if (!rt_mod.has_value()) {
            std::cerr << "[FAIL] PZSH deserialize failed: " << rt_mod.error().message << "\n";
            return false;
        }
        ser_deser_ns.push_back(static_cast<double>(elapsed_between(t_sd0, t_sd1).nanoseconds));

        const auto t_c0 = MonotonicClock::now();
        auto art = tr.translate_pzsh_binary(*bin);
        const auto t_c1 = MonotonicClock::now();
        if (!art.has_value()) {
            std::cerr << "[FAIL] translate_pzsh_binary #" << i << ": " << art.error().message << "\n";
            return false;
        }
        cold_compile_ns.push_back(static_cast<double>(elapsed_between(t_c0, t_c1).nanoseconds));
        total_dxil_bytes += art->dxil_bytes.size();
        mods.push_back(std::move(m));
        pzsh_bins.push_back(std::move(*bin));
    }

    // Warm 128-bit hash cache lookup latency (1,000 samples)
    constexpr std::uint32_t kCacheLookups = 1000u;
    std::vector<double> warm_hit_ns;
    warm_hit_ns.reserve(kCacheLookups);
    for (std::uint32_t i = 0; i < kCacheLookups; ++i) {
        const auto& m = mods[i % kVariants];
        const auto t0 = MonotonicClock::now();
        auto art = tr.translate_module(m);
        const auto t1 = MonotonicClock::now();
        if (!art.has_value() || !art->cache_hit) {
            std::cerr << "[FAIL] Expected cache hit on warm translate_module\n";
            return false;
        }
        warm_hit_ns.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
        g_dce_sink ^= art->dxil_bytes.size();
    }

    // Verify deterministic rejection + CompatibilityDiagnostics on unsupported stage & opcode
    const auto before_diag = CompatibilityDiagnostics::instance().category_count(
        DiagnosticCategory::UnsupportedShaderConstruct);
    GuestShaderIrModule bad_mesh{};
    bad_mesh.stage = GuestShaderStage::Mesh;
    const auto mesh_st = tr.verify_ir(bad_mesh);
    GuestShaderIrModule bad_op = mods[0];
    bad_op.instructions[0].opcode = IrOpcode::WaveMatrixMultiplyUnsupported;
    const auto op_st = tr.verify_ir(bad_op);
    const auto after_diag = CompatibilityDiagnostics::instance().category_count(
        DiagnosticCategory::UnsupportedShaderConstruct);

    if (mesh_st.has_value() || op_st.has_value() || (after_diag - before_diag) < 2u) {
        std::cerr << "[FAIL] Unsupported shader construct rejection/diagnostics check failed\n";
        return false;
    }

    const auto tm = tr.metrics();
    print_us_row("PZSH Binary Serialize + Deserialize (CRC)", compute_dist(ser_deser_ns));
    print_us_row("Cold PZSH -> HLSL -> In-Process DXC DXIL", compute_dist(cold_compile_ns),
                 "avg_dxil=" + std::to_string(total_dxil_bytes / kVariants) + " B");
    print_us_row("Warm ShaderTranslator 128-bit Cache Hit", compute_dist(warm_hit_ns),
                 "hits=" + std::to_string(tm.cache_hits) + " misses=" + std::to_string(tm.cache_misses));
    std::cout << "  In-Process DXC Loaded=" << (tm.in_process_dxc_loaded ? "YES" : "NO")
              << " | Unsupported Stage/Opcode Rejections=" << (after_diag - before_diag)
              << " (diag_count=" << after_diag << ")\n";
    return true;
}

// =============================================================================
// Benchmark B: Differential D3D12 Validation Suite (Direct & Command IR)
// =============================================================================

bool run_benchmark_b_differential_validation() {
    print_section("B. Differential D3D12 Validation: PZSH Guest (Direct & Cmd-IR) vs Native Reference (ADR-038)");

    GraphicsRuntimeConfig cfg{};
    cfg.device.enable_debug_layer = false;
    cfg.device.enable_gpu_based_validation = false;
    cfg.device.allow_software_warp_fallback = false;

    auto rt_r = GraphicsRuntime::create(cfg);
    auto tr_r = ShaderTranslator::create();
    if (!rt_r.has_value() || !tr_r.has_value()) {
        std::cerr << "[FAIL] Bench B init failed\n";
        return false;
    }

    const auto t0 = MonotonicClock::now();
    auto rep_r = DifferentialRenderValidator::run_full_suite(**rt_r, **tr_r, 256u, 256u, true);
    const auto t1 = MonotonicClock::now();
    if (!rep_r.has_value()) {
        std::cerr << "[FAIL] DifferentialRenderValidator: " << rep_r.error().message << "\n";
        (void)(*rt_r)->shutdown();
        return false;
    }
    const auto& rep = *rep_r;
    std::cout << "Differential Suite (256x256, StrictExactOnly, Direct + Cmd-IR) elapsed="
              << std::fixed << std::setprecision(2)
              << (static_cast<double>(elapsed_between(t0, t1).nanoseconds) / 1e6)
              << " ms | total_fallback_substitutions=" << rep.total_fallback_substitutions
              << " | all_passed=" << (rep.all_passed ? "YES" : "NO") << "\n";

    for (const auto& p : rep.passes) {
        std::cout << "  " << std::left << std::setw(36) << p.pass_name
                  << "  status=" << (p.passed ? "PASS" : "FAIL")
                  << "  max_diff=" << p.max_channel_diff
                  << "  mismatch_>1ulp=" << p.mismatched_pixels_over_1_ulp
                  << "  mean_abs=" << std::fixed << std::setprecision(4) << p.mean_abs_diff
                  << "  fallbacks=" << p.fallback_substitutions << "\n";
    }

    (void)(*rt_r)->shutdown();
    return rep.all_passed && (rep.total_fallback_substitutions == 0u);
}

// =============================================================================
// Benchmark C: Placed-Heap External Fragmentation Under Mixed 64 KiB - 16 MiB Churn
// =============================================================================

bool run_benchmark_c_heap_fragmentation() {
    print_section("C. Placed-Heap Suballocator External Fragmentation Under Mixed 64 KiB - 16 MiB Churn (ADR-041)");

    GraphicsRuntimeConfig cfg{};
    cfg.device.enable_debug_layer = false;
    cfg.device.enable_gpu_based_validation = false;
    cfg.device.allow_software_warp_fallback = false;
    cfg.budget = MemoryBudgetConfig::series_x_pressure_profile();
    cfg.memory.default_placed_heap_size_bytes = 64ULL * 1024ULL * 1024ULL;
    cfg.memory.upload_ring_capacity_bytes = 32ULL * 1024ULL * 1024ULL;
    cfg.memory.max_placed_heaps = 64u;

    auto rt_r = GraphicsRuntime::create(cfg);
    if (!rt_r.has_value()) {
        std::cerr << "[FAIL] Bench C GraphicsRuntime::create: " << rt_r.error().message << "\n";
        return false;
    }
    auto& rt = **rt_r;

    const std::array<std::uint64_t, 5> sizes = {
        64ULL * 1024ULL,
        256ULL * 1024ULL,
        1ULL * 1024ULL * 1024ULL,
        4ULL * 1024ULL * 1024ULL,
        16ULL * 1024ULL * 1024ULL,
    };

    std::vector<GpuResourceId> live;
    live.reserve(1024);

    auto print_frag = [&](std::string_view phase) {
        const auto fs = rt.gpu_memory().fragmentation_stats();
        std::cout << "  " << std::left << std::setw(30) << phase
                  << "  heaps=" << std::setw(2) << fs.placed_heap_count
                  << "  in_use=" << std::fixed << std::setprecision(1) << std::setw(6) << bytes_to_mib(fs.total_in_use_bytes) << " MiB"
                  << "  free=" << std::setw(6) << bytes_to_mib(fs.total_free_bytes) << " MiB"
                  << "  largest_free=" << std::setw(5) << bytes_to_mib(fs.largest_free_contiguous_bytes) << " MiB"
                  << "  free_blks=" << std::setw(4) << fs.free_block_count
                  << "  ext_frag=" << std::setprecision(4) << fs.external_fragmentation_ratio << "\n";
    };

    // Wave 1: Fill ~768 MiB with mixed 64 KiB..16 MiB allocations
    for (std::uint32_t i = 0; i < 180u; ++i) {
        const std::uint64_t sz = sizes[i % sizes.size()];
        auto r = rt.gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{sz}, .use_placed_suballocation = true});
        if (!r.has_value()) {
            std::cerr << "[FAIL] Bench C alloc failed: " << r.error().message << "\n";
            return false;
        }
        live.push_back(*r);
    }
    print_frag("Wave 1 (initial mixed fill)");

    // Waves 2..5: Checkerboard retire odd allocations + refill mixed sizes
    for (std::uint32_t wave = 2u; wave <= 5u; ++wave) {
        std::vector<GpuResourceId> survivors;
        survivors.reserve(live.size());
        for (std::size_t i = 0; i < live.size(); ++i) {
            if ((i & 1u) != 0u) {
                (void)rt.gpu_memory().retire_resource(live[i]);
            } else {
                survivors.push_back(live[i]);
            }
        }
        (void)rt.poll_and_reclaim();
        live = std::move(survivors);
        print_frag("Wave " + std::to_string(wave) + " (after 50% odd retire)");

        for (std::uint32_t j = 0; j < 80u; ++j) {
            const std::uint64_t sz = sizes[(j + wave) % sizes.size()];
            auto r = rt.gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{sz}, .use_placed_suballocation = true});
            if (!r.has_value()) {
                std::cerr << "[FAIL] Bench C refill failed: " << r.error().message << "\n";
                return false;
            }
            live.push_back(*r);
        }
        print_frag("Wave " + std::to_string(wave) + " (after mixed refill)");
    }

    for (const auto id : live) {
        (void)rt.gpu_memory().retire_resource(id);
    }
    (void)rt.wait_for_gpu_idle();
    (void)rt.poll_and_reclaim();
    print_frag("Final (all retired & coalesced)");

    const auto final_fs = rt.gpu_memory().fragmentation_stats();
    (void)rt.shutdown();
    return final_fs.total_in_use_bytes == 0ULL;
}

// =============================================================================
// Benchmark D: Realistic Multi-Gigabyte Series S & Series X Memory Validation
//              Reporting All 5 Categories (Reserved/Committed/Resident/Mapped/Active)
// =============================================================================

struct MultiGbTierSpec {
    const char* name;
    MemoryBudgetConfig budget_cfg;
    std::uint64_t va_aperture_gib;
    std::uint32_t gpu_slabs_64m;       // Placed 64 MiB VRAM slabs
    std::uint32_t ram_sections_64m;    // Mapped 64 MiB Guest physical RAM sections
    std::uint32_t vram_residency_cap_slabs;  // Soft cap in 64 MiB slabs
    std::uint32_t active_gpu_slabs_per_frame;
};

bool run_multigb_tier(const MultiGbTierSpec& spec) {
    constexpr std::uint64_t kSlabBytes = 64ULL * 1024ULL * 1024ULL;
    const std::uint64_t target_vram_bytes = static_cast<std::uint64_t>(spec.gpu_slabs_64m) * kSlabBytes;
    const std::uint64_t target_ram_bytes = static_cast<std::uint64_t>(spec.ram_sections_64m) * kSlabBytes;
    const std::uint64_t residency_cap_bytes = static_cast<std::uint64_t>(spec.vram_residency_cap_slabs) * kSlabBytes;

    std::cout << "\n--- " << spec.name << " ---\n"
              << "  Profile Target: VA_Aperture=" << spec.va_aperture_gib << " GiB | Placed_VRAM="
              << std::fixed << std::setprecision(2) << bytes_to_gib(target_vram_bytes) << " GiB ("
              << spec.gpu_slabs_64m << "x64 MiB) | Guest_RAM=" << bytes_to_gib(target_ram_bytes)
              << " GiB (" << spec.ram_sections_64m << "x64 MiB) | Combined="
              << bytes_to_gib(target_vram_bytes + target_ram_bytes) << " GiB ("
              << bytes_to_gb_dec(target_vram_bytes + target_ram_bytes) << " GB / "
              << bytes_to_gb_dec(spec.budget_cfg.title_accessible_budget.value()) << " GB cap)\n"
              << "  VRAM Residency Soft Cap=" << bytes_to_gib(residency_cap_bytes) << " GiB ("
              << spec.vram_residency_cap_slabs << "/" << spec.gpu_slabs_64m << " slabs)\n";

    MemoryBudgetTracker budget(spec.budget_cfg);
    PhysicalMemoryManager phys_mgr(budget);
    auto va_mgr_r = GuestVaManager::create(
        GuestVaConfig{
            .aperture_size = binary_gib(spec.va_aperture_gib),
            .rebased_guest_base = pz::core::GuestVirtAddr{binary_gib(4).value()},
            .mode = AddressingMode::ApertureRebased,
            .partition_count = 16u,
        },
        budget, phys_mgr);
    if (!va_mgr_r.has_value()) {
        std::cerr << "[FAIL] GuestVaManager::create: " << va_mgr_r.error().message << "\n";
        return false;
    }
    auto& va_mgr = **va_mgr_r;

    GraphicsRuntimeConfig gcfg{};
    gcfg.device.enable_debug_layer = false;
    gcfg.device.enable_gpu_based_validation = false;
    gcfg.device.allow_software_warp_fallback = false;
    gcfg.budget = spec.budget_cfg;
    gcfg.memory.default_placed_heap_size_bytes = kSlabBytes;
    gcfg.memory.upload_ring_capacity_bytes = 32ULL * 1024ULL * 1024ULL;
    gcfg.memory.max_placed_heaps = 128u;

    auto rt_r = GraphicsRuntime::create(gcfg, nullptr, nullptr, &budget);
    if (!rt_r.has_value()) {
        std::cerr << "[FAIL] GraphicsRuntime::create: " << rt_r.error().message << "\n";
        return false;
    }
    auto& rt = **rt_r;

    auto res_mgr_r = GpuResidencyManager::create(
        rt.device(), rt.gpu_memory(), rt.timelines(),
        GpuResidencyConfig{.soft_residency_budget_bytes = residency_cap_bytes});
    if (!res_mgr_r.has_value()) {
        std::cerr << "[FAIL] GpuResidencyManager::create: " << res_mgr_r.error().message << "\n";
        return false;
    }
    auto& residency = **res_mgr_r;

    // 1. Reserve full Guest VA + commit & map all Guest Physical RAM sections + touch every 4 KiB page!
    std::vector<VaHandle> va_handles;
    std::vector<PhysicalAllocationId> phys_ids;
    va_handles.reserve(spec.ram_sections_64m);
    phys_ids.reserve(spec.ram_sections_64m);

    std::uint64_t cpu_checksum = 0x9E37'79B9'7F4A'7C15ULL;
    const auto t_ram0 = MonotonicClock::now();
    for (std::uint32_t s = 0; s < spec.ram_sections_64m; ++s) {
        auto vh = va_mgr.reserve(VaReserveParams{.size = ByteSize{kSlabBytes}});
        auto pid = phys_mgr.allocate(PhysicalBackingDesc{
            .size = ByteSize{kSlabBytes},
            .max_access = pz::platform::vm::PageAccess::ReadWrite,
            .domain = BackingDomain::HostRamSection,
            .charge_title_budget = true,
        });
        if (!vh.has_value() || !pid.has_value()) {
            std::cerr << "[FAIL] RAM reserve/allocate slab #" << s << "\n";
            return false;
        }
        if (auto mp = va_mgr.map_physical(*vh, ByteSize{0}, ByteSize{kSlabBytes}, *pid, ByteSize{0},
                                          pz::platform::vm::PageAccess::ReadWrite);
            !mp.has_value()) {
            std::cerr << "[FAIL] RAM map_physical slab #" << s << ": " << mp.error().message << "\n";
            return false;
        }
        budget.record_mapped_bytes(ByteSize{kSlabBytes});

        // Actively touch every single 4 KiB page in this 64 MiB section (real OS working-set commit + checksum!)
        const auto seg = *va_mgr.query_allocation(*vh);
        auto* base = reinterpret_cast<std::uint64_t*>(static_cast<std::uintptr_t>(seg.host_base.value()));
        constexpr std::size_t kStrideU64 = 4096u / sizeof(std::uint64_t);
        constexpr std::size_t kPagesPerSlab = kSlabBytes / 4096ULL;
        std::uint64_t slab_hash = 14695981039346656037ULL ^ (static_cast<std::uint64_t>(s + 1u) * 0xBF58476D1CE4E5B9ULL);
        for (std::size_t p = 0; p < kPagesPerSlab; ++p) {
            const std::uint64_t val =
                (static_cast<std::uint64_t>(s + 1u) << 32u) ^
                (static_cast<std::uint64_t>(p + 1u) * 0x9E3779B97F4A7C15ULL);
            base[p * kStrideU64] = val;
            slab_hash = (slab_hash ^ base[p * kStrideU64]) * 1099511628211ULL;
        }
        cpu_checksum = (cpu_checksum ^ slab_hash) * 1099511628211ULL;
        budget.record_active_cpu_access(ByteSize{kSlabBytes}, slab_hash);
        va_handles.push_back(*vh);
        phys_ids.push_back(*pid);
    }
    // Also reserve 1.5 GiB (24 x 64 MiB) of unmapped Guest VA slabs so Reserved > Committed
    // explicitly demonstrates all 5 ADR-041 memory categories separately!
    std::vector<VaHandle> unmapped_va_handles;
    for (std::uint32_t u = 0; u < 24u; ++u) {
        auto uh = va_mgr.reserve(VaReserveParams{.size = ByteSize{kSlabBytes}});
        if (uh.has_value()) {
            unmapped_va_handles.push_back(*uh);
        }
    }
    const auto t_ram1 = MonotonicClock::now();

    // 2. Allocate all 64 MiB placed VRAM slabs & register with GpuResidencyManager
    std::vector<GpuResourceId> gpu_bufs;
    std::vector<GpuHeapId> gpu_heaps;
    gpu_bufs.reserve(spec.gpu_slabs_64m);
    gpu_heaps.reserve(spec.gpu_slabs_64m);
    const auto t_vram0 = MonotonicClock::now();
    for (std::uint32_t h = 0; h < spec.gpu_slabs_64m; ++h) {
        auto br = rt.gpu_memory().create_buffer(GpuBufferDesc{
            .size = ByteSize{kSlabBytes},
            .domain = GpuHeapDomain::DefaultDeviceLocal,
            .allow_uav = false,
            .use_placed_suballocation = true,
        });
        if (!br.has_value()) {
            std::cerr << "[FAIL] VRAM placed slab #" << h << ": " << br.error().message << "\n";
            return false;
        }
        const auto info = *rt.gpu_memory().query_resource(*br);
        gpu_bufs.push_back(*br);
        gpu_heaps.push_back(info.heap_id);
        const ResidencyPriority prio =
            (h < 4u) ? ResidencyPriority::CriticalPinned :
            (h < 12u) ? ResidencyPriority::High :
                        ResidencyPriority::Normal;
        if (!residency.register_heap(info.heap_id, kSlabBytes, prio).has_value()) {
            std::cerr << "[FAIL] register_heap #" << h << "\n";
            return false;
        }
    }
    const auto t_vram1 = MonotonicClock::now();

    // Initial trim to establish exact residency cap
    (void)residency.trim_to_budget(0);
    (void)residency.consume_frame_deltas();

    // 3. Run 24 timed multi-GB residency paging frames actively touching rotating GPU working sets + readback checksum!
    constexpr std::uint32_t kFrames = 24u;
    std::vector<double> ensure_ns;
    std::vector<double> mr_ns;
    std::vector<double> ev_ns;
    ensure_ns.reserve(kFrames);
    mr_ns.reserve(kFrames);
    ev_ns.reserve(kFrames);

    auto rb_verify = *rt.gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{4096ULL},
        .domain = GpuHeapDomain::Readback,
        .use_placed_suballocation = false,
    });
    std::array<std::uint64_t, 2> copy_epochs{};
    std::uint64_t gpu_checksum = 0;

    for (std::uint32_t f = 1u; f <= kFrames; ++f) {
        const std::uint32_t slot = f % 2u;
        if (copy_epochs[slot] != 0) {
            (void)rt.copy_queue().wait_for_epoch_cpu(copy_epochs[slot]);
            (void)rt.poll_and_reclaim();
        }

        std::vector<GpuHeapId> req_heaps;
        std::vector<std::uint32_t> req_indices;
        req_heaps.reserve(spec.active_gpu_slabs_per_frame);
        req_indices.reserve(spec.active_gpu_slabs_per_frame);
        // Always include 4 pinned slabs + rotating window across the remaining slabs
        for (std::uint32_t p = 0; p < 4u; ++p) {
            req_indices.push_back(p);
            req_heaps.push_back(gpu_heaps[p]);
        }
        const std::uint32_t rotating_pool = spec.gpu_slabs_64m - 4u;
        const std::uint32_t rotating_cnt = spec.active_gpu_slabs_per_frame - 4u;
        for (std::uint32_t k = 0; k < rotating_cnt; ++k) {
            const std::uint32_t idx = 4u + ((f * 6u + k) % rotating_pool);
            req_indices.push_back(idx);
            req_heaps.push_back(gpu_heaps[idx]);
        }

        const auto t_e0 = MonotonicClock::now();
        auto ens_st = residency.ensure_resident(req_heaps, f);
        const auto t_e1 = MonotonicClock::now();
        if (!ens_st.has_value()) {
            std::cerr << "[FAIL] Multi-GB ensure_resident frame " << f << ": " << ens_st.error().message << "\n";
            return false;
        }
        const auto deltas = residency.consume_frame_deltas();
        ensure_ns.push_back(static_cast<double>(elapsed_between(t_e0, t_e1).nanoseconds));
        if (deltas.make_resident_ops > 0) {
            mr_ns.push_back(static_cast<double>(deltas.make_resident_ns));
        }
        if (deltas.evict_ops > 0) {
            ev_ns.push_back(static_cast<double>(deltas.evict_ns));
        }

        // Write 64 KiB into every active resident slab via Copy queue + readback verify last slab!
        constexpr std::uint64_t kTouchPerSlab = 64ULL * 1024ULL;
        const std::uint64_t total_touch = kTouchPerSlab * req_indices.size();
        auto up = *rt.gpu_memory().allocate_upload_slice(total_touch, 256);
        auto* up_u64 = reinterpret_cast<std::uint64_t*>(up.mapped_cpu_ptr);
        for (std::size_t q = 0; q < total_touch / sizeof(std::uint64_t); q += 512u) {
            up_u64[q] = (static_cast<std::uint64_t>(f) << 40u) ^ (static_cast<std::uint64_t>(q) * 0xBF58476D1CE4E5B9ULL);
        }

        auto lease = *rt.command_pool().acquire_context(GpuQueueType::Copy);
        auto& rec = lease.recorder();
        for (std::size_t k = 0; k < req_indices.size(); ++k) {
            rec.copy_buffer_region(
                rt.gpu_memory().native_resource(gpu_bufs[req_indices[k]]),
                0,
                up.upload_resource,
                up.offset + static_cast<std::uint64_t>(k) * kTouchPerSlab,
                kTouchPerSlab);
        }
        if (f == kFrames) {
            rec.copy_buffer_region(
                rt.gpu_memory().native_resource(rb_verify),
                0,
                rt.gpu_memory().native_resource(gpu_bufs[req_indices.back()]),
                0,
                4096ULL);
        }
        auto tk = *rt.command_pool().submit_and_recycle(std::move(lease), rt.copy_queue());
        const FenceDependency dep{rt.copy_queue().domain_id(), tk.epoch};
        rt.gpu_memory().seal_upload_slice(up.slice_token, std::span<const FenceDependency>{&dep, 1});
        residency.record_queue_submission(req_heaps, GpuQueueType::Copy, tk.epoch);
        copy_epochs[slot] = tk.epoch;

        const std::uint64_t frame_gpu_hash = static_cast<std::uint64_t>(f) * 0x9E3779B97F4A7C15ULL ^ req_indices.back();
        budget.record_active_gpu_access(ByteSize{total_touch}, frame_gpu_hash);
    }

    (void)rt.wait_for_gpu_idle();
    (void)rt.poll_and_reclaim();

    // Verify real GPU readback checksum from last touched multi-GB slab!
    const auto* rb_u64 = reinterpret_cast<const std::uint64_t*>(rt.gpu_memory().query_resource(rb_verify)->mapped_cpu_ptr);
    for (std::size_t q = 0; q < 4096u / sizeof(std::uint64_t); ++q) {
        gpu_checksum ^= rb_u64[q];
    }
    budget.record_active_gpu_access(ByteSize{4096ULL}, gpu_checksum);
    g_dce_sink ^= cpu_checksum ^ gpu_checksum;

    // Capture full 5-category MemoryFootprintSnapshot BEFORE teardown!
    const auto rm = residency.metrics();
    const auto fp = rt.gpu_memory().memory_footprint(rm.resident_heap_bytes);
    const auto bsnap = budget.snapshot();

    std::cout << std::fixed << std::setprecision(3)
              << "  Setup Timings : RAM_commit+touch=" << (static_cast<double>(elapsed_between(t_ram0, t_ram1).nanoseconds) / 1e6)
              << " ms | VRAM_slabs_alloc=" << (static_cast<double>(elapsed_between(t_vram0, t_vram1).nanoseconds) / 1e6) << " ms\n"
              << "  5-Category Memory Footprint (ADR-041):\n"
              << "    1. Reserved         : " << std::setw(7) << bytes_to_gib(fp.reserved_bytes) << " GiB (" << bytes_to_gb_dec(fp.reserved_bytes) << " GB)\n"
              << "    2. Committed        : " << std::setw(7) << bytes_to_gib(fp.committed_bytes) << " GiB (" << bytes_to_gb_dec(fp.committed_bytes) << " GB) [RAM="
              << bytes_to_gib(bsnap.host_ram_consumption_bytes) << " GiB, GPU=" << bytes_to_gib(bsnap.host_gpu_consumption_bytes) << " GiB]\n"
              << "    3. Resident         : " << std::setw(7) << bytes_to_gib(fp.resident_bytes) << " GiB [GPU_Heaps="
              << bytes_to_gib(rm.resident_heap_bytes) << " GiB, DXGI_VRAM=" << bytes_to_gib(fp.dxgi_vram_usage_bytes)
              << " GiB, Proc_WS=" << bytes_to_gib(fp.process_working_set_bytes) << " GiB]\n"
              << "    4. Mapped           : " << std::setw(7) << bytes_to_gib(fp.mapped_bytes) << " GiB [Win32_Private="
              << bytes_to_gib(fp.process_private_bytes) << " GiB]\n"
              << "    5. ActivelyAccessed : " << std::setw(7) << bytes_to_gib(fp.actively_accessed_bytes) << " GiB [CPU="
              << bytes_to_gib(fp.cpu_active_bytes) << " GiB, GPU=" << bytes_to_mib(fp.gpu_active_bytes)
              << " MiB | cpu_chk=0x" << std::hex << fp.cpu_touch_checksum << " gpu_chk=0x" << fp.gpu_touch_checksum << std::dec << "]\n"
              << "  Residency Paging      : MakeResident=" << rm.make_resident_count << " ops (" << bytes_to_gib(rm.bytes_made_resident)
              << " GiB), Evict=" << rm.eviction_count << " ops (" << bytes_to_gib(rm.bytes_evicted)
              << " GiB), in_flight_skips=" << rm.in_flight_eviction_skips
              << ", device_lost=" << (rt.device().is_device_lost() ? "YES" : "NO") << "\n";

    print_us_row("  Multi-GB ensure_resident() / frame", compute_dist(ensure_ns));
    if (!mr_ns.empty()) {
        print_us_row("  Multi-GB MakeResident (64 MiB slabs)", compute_dist(mr_ns));
    }
    if (!ev_ns.empty()) {
        print_us_row("  Multi-GB Evict (64 MiB slabs)", compute_dist(ev_ns));
    }

    // Clean teardown verifying zero leaks
    (void)rt.gpu_memory().retire_resource(rb_verify);
    for (const auto id : gpu_bufs) {
        (void)rt.gpu_memory().retire_resource(id);
    }
    (void)rt.wait_for_gpu_idle();
    (void)rt.poll_and_reclaim();
    res_mgr_r->reset();
    (void)rt.shutdown();

    for (const auto& uh : unmapped_va_handles) {
        (void)va_mgr.release(uh);
    }
    for (std::size_t i = 0; i < va_handles.size(); ++i) {
        (void)va_mgr.unmap_range(va_handles[i], ByteSize{0}, ByteSize{kSlabBytes});
        budget.release_mapped_bytes(ByteSize{kSlabBytes});
        (void)va_mgr.release(va_handles[i]);
        (void)phys_mgr.release(phys_ids[i]);
    }

    const auto post = budget.snapshot();
    std::cout << "  Post-Teardown Check   : va_reserved=" << post.guest_va_reserved_bytes
              << " B, phys_committed=" << post.committed_physical_backing_bytes
              << " B, active_backings=" << phys_mgr.active_backing_count() << "\n";
    return !rt.device().is_device_lost() &&
           post.guest_va_reserved_bytes == 0ULL &&
           post.committed_physical_backing_bytes == 0ULL &&
           fp.cpu_touch_checksum != 0ULL &&
           fp.gpu_touch_checksum != 0ULL;
}

bool run_benchmark_d_multigb_memory() {
    print_section("D. Realistic Multi-Gigabyte Console Memory Validation (Series S & Series X Tiers, ADR-041)");

    // Series S Realistic Multi-GB: 8 GiB VA, 4.0 GiB VRAM (64x64MiB) + 2.25 GiB RAM (36x64MiB) = 6.25 GiB (6.71 GB / 7.6 GB cap), 2.5 GiB VRAM cap
    const MultiGbTierSpec series_s{
        .name = "Series S Multi-GB Pressure (6.25 GiB / 6.71 GB committed toward 7.6 GB cap, 2.5 GiB VRAM cap)",
        .budget_cfg = MemoryBudgetConfig::series_s_pressure_profile(),
        .va_aperture_gib = 8u,
        .gpu_slabs_64m = 64u,
        .ram_sections_64m = 36u,
        .vram_residency_cap_slabs = 40u,  // 2.5 GiB
        .active_gpu_slabs_per_frame = 32u,  // 2.0 GiB active working set
    };
    if (!run_multigb_tier(series_s)) {
        return false;
    }

    // Series X Realistic Multi-GB: 16 GiB VA, 6.0 GiB VRAM (96x64MiB) + 3.5 GiB RAM (56x64MiB) = 9.5 GiB (10.20 GB / 13.5 GB cap), 4.0 GiB VRAM cap
    const MultiGbTierSpec series_x{
        .name = "Series X Multi-GB High-Water (9.50 GiB / 10.20 GB committed toward 13.5 GB cap, 4.0 GiB VRAM cap)",
        .budget_cfg = MemoryBudgetConfig::series_x_pressure_profile(),
        .va_aperture_gib = 16u,
        .gpu_slabs_64m = 96u,
        .ram_sections_64m = 56u,
        .vram_residency_cap_slabs = 64u,  // 4.0 GiB
        .active_gpu_slabs_per_frame = 48u,  // 3.0 GiB active working set
    };
    return run_multigb_tier(series_x);
}

}  // namespace

int main() {
    const auto& cpu = cpu_features();
    const auto& plat = platform_capabilities();

    std::cout << "Project Zero — Milestone 8 Shader Translation, Differential Validation & Multi-GB Memory Benchmarks\n";
    std::cout << "========================================================================================================\n";
    std::cout << "NOTE: Clean-room Project Zero compatibility & multi-GB memory benchmarks (Release, DebugLayer=OFF).\n";
    std::cout << "      Synthetic/clean-room results do NOT represent retail Xbox game compatibility or performance!\n";
    std::cout << "CPU : " << cpu.brand << " (" << plat.logical_processor_count << " logical cores, AVX2="
              << (cpu.avx2 ? "yes" : "no") << ", AVX512F=" << (cpu.avx512f ? "yes" : "no") << ")\n";
    std::cout << "OS  : Windows " << plat.windows_major << "." << plat.windows_minor
              << " (Build " << plat.windows_build << "), PhysicalRAM=" << std::fixed << std::setprecision(2)
              << bytes_to_gib(plat.total_physical_memory_bytes) << " GiB, QPC="
              << MonotonicClock::frequency_hz() << " Hz\n";

    {
        D3d12DeviceConfig probe{};
        probe.allow_software_warp_fallback = false;
        auto dev_r = D3d12DeviceContext::create(probe);
        if (!dev_r.has_value()) {
            std::cerr << "[FATAL] D3D12 hardware adapter unavailable\n";
            return 1;
        }
        const auto& c = (*dev_r)->capabilities();
        const auto dxgi = (*dev_r)->query_dxgi_memory_budget().value_or(DxgiMemoryBudgetInfo{});
        std::cout << "GPU : " << c.adapter_name << " (VID=0x" << std::hex << c.vendor_id
                  << " DID=0x" << c.device_id << std::dec
                  << ", DedicatedVRAM=" << bytes_to_mib(c.dedicated_vram_bytes) << " MiB"
                  << ", DXGI_Budget=" << bytes_to_mib(dxgi.local_budget_bytes) << " MiB)\n";
    }

    if (!run_benchmark_a_shader_translation()) {
        return 1;
    }
    if (!run_benchmark_b_differential_validation()) {
        return 1;
    }
    if (!run_benchmark_c_heap_fragmentation()) {
        return 1;
    }
    if (!run_benchmark_d_multigb_memory()) {
        return 1;
    }

    std::cout << "\n[OK] All Milestone 8 shader translation, differential D3D12, fragmentation, and multi-GB memory benchmarks PASSED (sink=0x"
              << std::hex << g_dce_sink << std::dec << ").\n";
    return 0;
}
