// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/memory/coherency_model.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/memory/retirement_manager.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace {

using pz::core::ByteSize;
using pz::memory::AddressingMode;
using pz::memory::BackingDomain;
using pz::memory::CoherencyResourceState;
using pz::memory::CoherencyTracker;
using pz::memory::CompletionDomainId;
using pz::memory::CompletionDomainType;
using pz::memory::FenceDependency;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::HostWriteTrackingReport;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::PhysicalAllocationId;
using pz::memory::PhysicalBackingDesc;
using pz::memory::PhysicalMemoryManager;
using pz::memory::ResourceOwnership;
using pz::memory::RetireHandle;
using pz::memory::RetirementManager;
using pz::memory::SyntheticTimelineProvider;
using pz::memory::VaReserveParams;
using pz::memory::VisibilityDomain;
using pz::memory::binary_kib;
using pz::memory::binary_mib;
using pz::memory::probe_host_write_tracking_capabilities;
using pz::platform::vm::PageAccess;

TEST(RetirementTest, MultiDomainOutOfOrderCancelAndLockFreeReclaim) {
    auto timelines = std::make_shared<SyntheticTimelineProvider>();
    const CompletionDomainId cpu_dom = timelines->register_domain(CompletionDomainType::Cpu, 1);
    const CompletionDomainId gfx_dom = timelines->register_domain(CompletionDomainType::GraphicsQueue, 10);
    const CompletionDomainId cmp_dom = timelines->register_domain(CompletionDomainType::ComputeQueue, 20);
    const CompletionDomainId cpy_dom = timelines->register_domain(CompletionDomainType::CopyQueue, 30);

    RetirementManager mgr{timelines};

    std::vector<int> reclaimed_order;
    const std::array<FenceDependency, 2> deps_a{{{gfx_dom, 15}, {cpy_dom, 31}}};
    const std::array<FenceDependency, 1> deps_b{{{cmp_dom, 21}}};
    const std::array<FenceDependency, 1> deps_c{{{cpu_dom, 2}}};

    auto ha = *mgr.retire(100, deps_a, [&]() { reclaimed_order.push_back(1); });
    auto hb = *mgr.retire(200, deps_b, [&]() { reclaimed_order.push_back(2); });
    auto hc = *mgr.retire(300, deps_c, [&]() { reclaimed_order.push_back(3); });

    // Repeated retirement of the same active resource_key must be rejected
    EXPECT_FALSE(mgr.retire(100, deps_a, []() {}).has_value());

    EXPECT_EQ(mgr.pending_count(), 3U);
    EXPECT_TRUE(mgr.is_pending(ha));

    // Cancel hc before its fence completes
    ASSERT_TRUE(mgr.cancel(hc).has_value());
    EXPECT_FALSE(mgr.cancel(hc).has_value());  // stale handle rejected
    EXPECT_FALSE(mgr.is_pending(hc));
    EXPECT_EQ(mgr.pending_count(), 2U);

    // Advance compute queue first -> hb retires out-of-order before ha
    ASSERT_TRUE(timelines->advance_domain(cmp_dom, 21).has_value());
    EXPECT_EQ(mgr.poll(), 1U);
    ASSERT_EQ(reclaimed_order.size(), 1U);
    EXPECT_EQ(reclaimed_order[0], 2);

    // Advance only graphics (copy still at 30 < 31) -> ha stays pending
    ASSERT_TRUE(timelines->advance_domain(gfx_dom, 15).has_value());
    EXPECT_EQ(mgr.poll(), 0U);
    EXPECT_TRUE(mgr.is_pending(ha));

    // Advance copy -> ha retires
    ASSERT_TRUE(timelines->advance_domain(cpy_dom, 31).has_value());
    EXPECT_EQ(mgr.poll(), 1U);
    ASSERT_EQ(reclaimed_order.size(), 2U);
    EXPECT_EQ(reclaimed_order[1], 1);
    EXPECT_EQ(mgr.pending_count(), 0U);
}

TEST(RetirementTest, ReclaimCallbackSafeToReleaseMemoryResourcesWithoutDeadlock) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};
    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.mode = AddressingMode::ApertureRebased;
    auto va = *GuestVaManager::create(cfg, budget, phys);

    auto timelines = std::make_shared<SyntheticTimelineProvider>();
    const CompletionDomainId gfx = timelines->register_domain(CompletionDomainType::GraphicsQueue, 0);
    RetirementManager mgr{timelines};

    PhysicalBackingDesc bdesc;
    bdesc.size = binary_kib(64);
    auto backing = *phys.allocate(bdesc);
    auto h = *va->reserve(VaReserveParams{binary_kib(64), pz::core::GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(h, ByteSize{0}, binary_kib(64), backing, ByteSize{0}, PageAccess::ReadWrite).has_value());

    const std::array<FenceDependency, 1> deps{{{gfx, 1}}};
    auto rh = *mgr.retire(backing.value(), deps, [&va, &phys, h, backing]() {
        EXPECT_TRUE(va->release(h).has_value());
        EXPECT_TRUE(phys.release(backing).has_value());
    });
    EXPECT_TRUE(rh.is_valid());

    ASSERT_TRUE(timelines->advance_domain(gfx, 1).has_value());
    EXPECT_EQ(mgr.poll(), 1U);
    EXPECT_EQ(phys.active_backing_count(), 0U);
    EXPECT_EQ(budget.snapshot().committed_physical_backing_bytes, 0ULL);
}

TEST(CoherencyTest, NineDimensionLifecycleAndWriteTrackingProbe) {
    // Host write-tracking capability probe (ASan-safe scoped VEH + MEM_WRITE_WATCH check)
    auto probe_res = probe_host_write_tracking_capabilities();
    ASSERT_TRUE(probe_res.has_value());
    const HostWriteTrackingReport& report = *probe_res;
    EXPECT_TRUE(report.private_write_watch_supported);
    EXPECT_FALSE(report.section_view_write_watch_supported);
    EXPECT_NE(report.section_write_watch_os_error, 0U);
    EXPECT_TRUE(report.veh_section_write_trap_verified);

    auto timelines = std::make_shared<SyntheticTimelineProvider>();
    const CompletionDomainId gfx = timelines->register_domain(CompletionDomainType::GraphicsQueue, 0);
    const CompletionDomainId cmp = timelines->register_domain(CompletionDomainType::ComputeQueue, 0);
    RetirementManager retirement{timelines};
    CoherencyTracker tracker{retirement};

    const PhysicalAllocationId id{42ULL};
    ASSERT_TRUE(tracker.register_resource(id, binary_kib(64), PageAccess::ReadWrite, true).has_value());

    // CPU writes -> GPU read must fail until uploaded + completed
    ASSERT_TRUE(tracker.record_cpu_write(id, ByteSize{0}, binary_kib(4)).has_value());
    EXPECT_FALSE(tracker.validate_gpu_read(id, ByteSize{0}, binary_kib(4), VisibilityDomain::Graphics).has_value());

    // Upload CPU -> GPU
    const FenceDependency upload_fence{gfx, 1};
    auto xfer_up = tracker.schedule_cpu_to_gpu_upload(id, ByteSize{0}, binary_kib(4), upload_fence);
    ASSERT_TRUE(xfer_up.has_value());
    ASSERT_TRUE(tracker.complete_transfer(id, *xfer_up, VisibilityDomain::Graphics).has_value());
    ASSERT_TRUE(tracker.transition_ownership(id, ResourceOwnership::GpuExclusive, PageAccess::NoAccess, true).has_value());

    // Graphics queue can read; Compute queue without visibility cannot
    EXPECT_TRUE(tracker.validate_gpu_read(id, ByteSize{0}, binary_kib(4), VisibilityDomain::Graphics).has_value());
    EXPECT_FALSE(tracker.validate_gpu_read(id, ByteSize{0}, binary_kib(4), VisibilityDomain::Compute).has_value());

    // GPU writes on Compute queue -> CPU read must fail until readback completes
    ASSERT_TRUE(tracker.record_gpu_write(id, ByteSize{0}, binary_kib(4), VisibilityDomain::Compute, FenceDependency{cmp, 1}).has_value());
    EXPECT_FALSE(tracker.validate_cpu_read(id, ByteSize{0}, binary_kib(4)).has_value());

    auto xfer_down = tracker.schedule_gpu_to_cpu_readback(id, ByteSize{0}, binary_kib(4), FenceDependency{cmp, 2});
    ASSERT_TRUE(xfer_down.has_value());
    ASSERT_TRUE(tracker.complete_transfer(id, *xfer_down, VisibilityDomain::Cpu).has_value());
    ASSERT_TRUE(tracker.transition_ownership(id, ResourceOwnership::SharedExplicit, PageAccess::ReadWrite, false).has_value());
    EXPECT_TRUE(tracker.validate_cpu_read(id, ByteSize{0}, binary_kib(4)).has_value());

    // Retire resource with extra fence dependency
    bool reclaimed = false;
    const std::array<FenceDependency, 1> extra{{{gfx, 2}}};
    auto rh = tracker.retire_resource(id, extra, [&reclaimed]() { reclaimed = true; });
    ASSERT_TRUE(rh.has_value());

    ASSERT_TRUE(timelines->advance_domain(gfx, 2).has_value());
    ASSERT_TRUE(timelines->advance_domain(cmp, 2).has_value());
    EXPECT_EQ(retirement.poll(), 1U);
    EXPECT_TRUE(reclaimed);
}

}  // namespace
