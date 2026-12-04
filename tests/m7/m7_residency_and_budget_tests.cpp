// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/gpu_residency.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"

namespace pz::m7::tests {
namespace {

[[nodiscard]] graphics::GraphicsRuntimeConfig make_m7_gbv_config(
    std::uint64_t heap_slab_bytes = 4ULL * 1024ULL * 1024ULL) noexcept {
    graphics::GraphicsRuntimeConfig cfg{};
    cfg.device.enable_debug_layer = true;
    cfg.device.enable_gpu_based_validation = true;
    cfg.memory.default_placed_heap_size_bytes = heap_slab_bytes;
    return cfg;
}

TEST(M7ResidencyAndBudgetTest, ConsolePressureProfilesSeriesS76GbAndSeriesX135Gb) {
    const auto ss = memory::MemoryBudgetConfig::series_s_pressure_profile();
    EXPECT_EQ(ss.profile, memory::ConsoleMemoryProfile::SeriesS_7_6GB);
    EXPECT_EQ(ss.guest_physical_capacity.value(), memory::binary_gib(10).value());
    EXPECT_EQ(ss.title_accessible_budget.value(), 7'600'000'000ULL);

    const auto sx = memory::MemoryBudgetConfig::series_x_pressure_profile();
    EXPECT_EQ(sx.profile, memory::ConsoleMemoryProfile::SeriesX_13_5GB);
    EXPECT_EQ(sx.guest_physical_capacity.value(), memory::binary_gib(16).value());
    EXPECT_EQ(sx.title_accessible_budget.value(), 13'500'000'000ULL);

    memory::MemoryBudgetTracker ss_tracker{ss};
    EXPECT_TRUE(ss_tracker.try_charge_physical_backing(
        core::ByteSize{7'500'000'000ULL}, true, false).has_value());
    const auto over = ss_tracker.try_charge_physical_backing(
        core::ByteSize{200'000'000ULL}, true, false);
    ASSERT_FALSE(over.has_value());
    EXPECT_EQ(over.error().category, core::ErrorCategory::OutOfMemory);
    ss_tracker.release_physical_backing(core::ByteSize{7'500'000'000ULL}, true, false);
}

TEST(M7ResidencyAndBudgetTest, MultiHeapGrowthLruEvictMakeResidentAndInFlightFenceGuard) {
    constexpr std::uint64_t kSlabBytes = 4ULL * 1024ULL * 1024ULL;
    auto rt_res = graphics::GraphicsRuntime::create(make_m7_gbv_config(kSlabBytes));
    ASSERT_TRUE(rt_res.has_value()) << rt_res.error().message;
    auto rt = std::move(*rt_res);

    // Allocate 6 x 2 MiB placed buffers -> forces >= 3 distinct 4 MiB placed heaps
    std::vector<graphics::GpuResourceId> bufs;
    for (int i = 0; i < 6; ++i) {
        auto b = rt->gpu_memory().create_buffer(graphics::GpuBufferDesc{
            .size = core::ByteSize{2ULL * 1024ULL * 1024ULL},
            .use_placed_suballocation = true,
        });
        ASSERT_TRUE(b.has_value()) << b.error().message;
        bufs.push_back(*b);
    }

    const auto heaps = rt->gpu_memory().active_placed_heaps();
    ASSERT_GE(heaps.size(), 3u);

    auto res_mgr_res = graphics::GpuResidencyManager::create(
        rt->device(),
        rt->gpu_memory(),
        rt->timelines(),
        graphics::GpuResidencyConfig{
            .soft_residency_budget_bytes = kSlabBytes,  // Tight 1-slab cap forces real Evict/MakeResident
        });
    ASSERT_TRUE(res_mgr_res.has_value()) << res_mgr_res.error().message;
    auto res_mgr = std::move(*res_mgr_res);

    ASSERT_TRUE(res_mgr->register_heap(
        heaps[0], kSlabBytes, graphics::ResidencyPriority::CriticalPinned).has_value());
    ASSERT_TRUE(res_mgr->register_heap(
        heaps[1], kSlabBytes, graphics::ResidencyPriority::Low).has_value());
    ASSERT_TRUE(res_mgr->register_heap(
        heaps[2], kSlabBytes, graphics::ResidencyPriority::Normal).has_value());

    // Simulate in-flight GPU work on heaps[1] so it MUST NOT be evicted before fence completion
    const std::uint64_t future_ep = rt->direct_queue().last_submitted_epoch() + 1ULL;
    const std::array<graphics::GpuHeapId, 1> in_flight_heaps{heaps[1]};
    res_mgr->record_queue_submission(in_flight_heaps, graphics::GpuQueueType::Direct, future_ep);

    // Frame 1: touch heaps[0] and heaps[2], leave heaps[1] untouched -> heaps[1] is in-flight so skipped!
    res_mgr->touch_heap(heaps[0], 1);
    res_mgr->touch_heap(heaps[2], 1);
    auto trimmed1 = res_mgr->trim_to_budget(1);
    ASSERT_TRUE(trimmed1.has_value());
    EXPECT_EQ(*res_mgr->query_heap_state(heaps[1]), graphics::ResidencyState::Resident);
    EXPECT_GE(res_mgr->metrics().in_flight_eviction_skips, 1u);

    // Record real completed Direct submission on heaps[1], wait for GPU, then trim -> must evict heaps[1]!
    auto lease = *rt->command_pool().acquire_context(graphics::GpuQueueType::Direct);
    auto ticket = *rt->command_pool().submit_and_recycle(std::move(lease), rt->direct_queue());
    ASSERT_TRUE(rt->direct_queue().wait_for_epoch_cpu(ticket.epoch).has_value());
    res_mgr->record_queue_submission(in_flight_heaps, graphics::GpuQueueType::Direct, ticket.epoch);

    auto trimmed2 = res_mgr->trim_to_budget(2);
    ASSERT_TRUE(trimmed2.has_value());
    EXPECT_GE(*trimmed2, 1u);
    EXPECT_EQ(*res_mgr->query_heap_state(heaps[1]), graphics::ResidencyState::Evicted);
    EXPECT_EQ(*res_mgr->query_heap_state(heaps[0]), graphics::ResidencyState::Resident);  // CriticalPinned never evicted

    // Now require heaps[1] on frame 3 -> MakeResident brings it back and evicts heaps[2]
    const std::array<graphics::GpuHeapId, 2> req3{heaps[0], heaps[1]};
    ASSERT_TRUE(res_mgr->ensure_resident(req3, 3).has_value());
    EXPECT_EQ(*res_mgr->query_heap_state(heaps[1]), graphics::ResidencyState::Resident);

    const auto m = res_mgr->metrics();
    EXPECT_GE(m.eviction_count, 1u);
    EXPECT_GE(m.make_resident_count, 1u);

    for (const auto h : heaps) {
        res_mgr->unregister_heap(h);
    }
    for (const auto id : bufs) {
        EXPECT_TRUE(rt->gpu_memory().retire_resource(id, {}).has_value());
    }

    EXPECT_EQ(rt->device().info_queue_error_count(), 0u);
    ASSERT_TRUE(rt->shutdown().has_value());
    EXPECT_EQ(rt->device().report_live_device_objects_summary(), 0u);
}

}  // namespace
}  // namespace pz::m7::tests
