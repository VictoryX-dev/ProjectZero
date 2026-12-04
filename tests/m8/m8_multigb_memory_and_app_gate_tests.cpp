// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <vector>

#include "pz/app/guest_app_harness.hpp"
#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/gpu_residency.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"

namespace pz::m8::tests {
namespace {

TEST(M8MultiGbMemoryAndAppGateTest, FiveCategoryMemoryFootprintAndPlacedHeapFragmentation) {
    // Bounded 512 MiB multi-slab pressure & fragmentation test (ASan-safe & fast across 4 configs)
    memory::MemoryBudgetTracker budget{memory::MemoryBudgetConfig::series_s_pressure_profile()};
    memory::PhysicalMemoryManager phys{budget};
    memory::GuestVaConfig va_cfg{};
    va_cfg.aperture_size = memory::binary_mib(512);
    va_cfg.mode = memory::AddressingMode::DirectIdentity;
    va_cfg.partition_count = 4;
    auto va = *memory::GuestVaManager::create(va_cfg, budget, phys);

    const auto backing = *phys.allocate(memory::PhysicalBackingDesc{
        .size = memory::binary_mib(16),
        .max_access = platform::vm::PageAccess::ReadWrite,
    });
    const auto va_h = *va->reserve(memory::VaReserveParams{
        memory::binary_mib(16), core::GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(
        va_h, core::ByteSize{0}, memory::binary_mib(16), backing,
        core::ByteSize{0}, platform::vm::PageAccess::ReadWrite).has_value());

    // Touch guest VA bytes and record active CPU access checksum
    auto* ptr = static_cast<std::uint64_t*>(va->query_allocation(va_h)->host_base.as_ptr());
    std::uint64_t cpu_xor = 0;
    for (std::size_t i = 0; i < 4096; ++i) {
        ptr[i] = 0x9E3779B97F4A7C15ULL ^ static_cast<std::uint64_t>(i);
        cpu_xor ^= ptr[i];
    }
    budget.record_mapped_bytes(memory::binary_mib(16));
    budget.record_active_cpu_access(core::ByteSize{4096u * sizeof(std::uint64_t)}, cpu_xor);

    // GPU placed-heap multi-slab allocation + checkerboard retirement to measure fragmentation
    graphics::GraphicsRuntimeConfig gcfg{};
    gcfg.memory.default_placed_heap_size_bytes = 32ULL * 1024ULL * 1024ULL;
    auto rt = *graphics::GraphicsRuntime::create(gcfg);

    std::vector<graphics::GpuResourceId> bufs;
    for (int i = 0; i < 64; ++i) {
        const std::uint64_t sz = (i % 3 == 0) ? (4ULL * 1024ULL * 1024ULL)
                               : (i % 3 == 1) ? (1ULL * 1024ULL * 1024ULL)
                                              : (256ULL * 1024ULL);
        auto b = rt->gpu_memory().create_buffer(graphics::GpuBufferDesc{
            .size = core::ByteSize{sz},
            .use_placed_suballocation = true,
        });
        ASSERT_TRUE(b.has_value()) << i << ": " << b.error().message;
        bufs.push_back(*b);
    }

    // Retire odd-indexed buffers to induce realistic checkerboard fragmentation
    for (std::size_t i = 1; i < bufs.size(); i += 2) {
        ASSERT_TRUE(rt->gpu_memory().retire_resource(bufs[i], {}).has_value());
        bufs[i] = graphics::GpuResourceId{};
    }

    const auto frag = rt->gpu_memory().fragmentation_stats();
    EXPECT_GT(frag.total_free_bytes, 0u);
    EXPECT_GE(frag.free_block_count, 2u);
    EXPECT_GE(frag.external_fragmentation_ratio, 0.0);
    EXPECT_LE(frag.external_fragmentation_ratio, 1.0);

    const auto fp = budget.footprint_snapshot(
        rt->gpu_memory().placed_heap_count() * (32ULL * 1024ULL * 1024ULL),
        rt->device().query_dxgi_memory_budget()->local_current_usage_bytes,
        0,
        rt->gpu_memory().placed_heap_count() * (32ULL * 1024ULL * 1024ULL));
    EXPECT_GE(fp.reserved_bytes, memory::binary_mib(128).value());
    EXPECT_GE(fp.committed_bytes, memory::binary_mib(16).value());
    EXPECT_GT(fp.resident_bytes, 0u);
    EXPECT_GE(fp.mapped_bytes, memory::binary_mib(16).value());
    EXPECT_GT(fp.actively_accessed_bytes, 0u);
    EXPECT_EQ(fp.cpu_touch_checksum, cpu_xor);

    for (const auto id : bufs) {
        if (id.is_valid()) {
            EXPECT_TRUE(rt->gpu_memory().retire_resource(id, {}).has_value());
        }
    }
    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);

    budget.release_mapped_bytes(memory::binary_mib(16));
    EXPECT_TRUE(va->unmap_range(va_h, core::ByteSize{0}, memory::binary_mib(16)).has_value());
    EXPECT_TRUE(va->release(va_h).has_value());
    EXPECT_TRUE(phys.release(backing).has_value());
}

TEST(M8MultiGbMemoryAndAppGateTest, SixStageGuestApplicationGatePassesEndToEndZeroFallbacks) {
    core::CompatibilityDiagnostics::instance().clear();

    const auto scratch = std::filesystem::temp_directory_path() / "pz_m8_gate_test";
    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
    std::filesystem::create_directories(scratch, ec);

    app::GuestAppHarnessConfig cfg{};
    cfg.payload_dir = PZ_PAYLOAD_DIR;
    cfg.save_root = scratch / "saves";
    cfg.asset_root = scratch / "assets";
    cfg.memory_profile = memory::ConsoleMemoryProfile::SeriesX_13_5GB;
    cfg.width = 640u;
    cfg.height = 360u;
    cfg.object_count = 512u;
    cfg.memory_target_mib = 512ULL;
    cfg.residency_cap_mib = 256ULL;
    cfg.loop_frames = 32ULL;
    cfg.enable_debug_layer = false;

    const auto res = app::GuestApplicationHarness::run(cfg);
    ASSERT_TRUE(res.has_value()) << res.error().message;
    const auto& s = *res;

    EXPECT_TRUE(s.all_six_gates_passed);
    for (std::size_t i = 0; i < 6; ++i) {
        EXPECT_TRUE(s.gates[i].passed)
            << "Gate " << (i + 1) << " (" << s.gates[i].name << "): " << s.gates[i].detail;
    }
    EXPECT_EQ(s.fallback_pso_substitutions, 0u);
    EXPECT_EQ(s.d3d12_info_queue_errors, 0u);
    EXPECT_EQ(s.device_lost_count, 0u);
    EXPECT_GT(s.first_frame_non_black_pixels, 0u);
    EXPECT_GE(s.save_commits, 1u);
    EXPECT_GE(s.save_verifications, 1u);
    EXPECT_GE(s.audio_quanta_mixed, 1u);
    EXPECT_EQ(s.audio_underruns, 0u);
    EXPECT_GE(s.guest_thread_ticks, 1u);
    EXPECT_GE(s.total_frames, 32u);
    EXPECT_GT(s.memory_footprint.committed_bytes, 0u);
    EXPECT_GT(s.memory_footprint.resident_bytes, 0u);
    EXPECT_GT(s.memory_footprint.actively_accessed_bytes, 0u);

    std::filesystem::remove_all(scratch, ec);
}

}  // namespace
}  // namespace pz::m8::tests
