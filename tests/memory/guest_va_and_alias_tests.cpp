// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <thread>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace {

using pz::core::ByteSize;
using pz::core::Error;
using pz::core::ErrorCategory;
using pz::core::GuestVirtAddr;
using pz::core::HostVirtAddr;
using pz::memory::AddressingMode;
using pz::memory::BackingDomain;
using pz::memory::FaultInjectingOsMemoryProvider;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::OsMemoryOp;
using pz::memory::PhysicalAllocationId;
using pz::memory::PhysicalBackingDesc;
using pz::memory::PhysicalMemoryManager;
using pz::memory::VaHandle;
using pz::memory::VaReserveParams;
using pz::memory::VaSegmentInfo;
using pz::memory::VaSegmentState;
using pz::memory::Win32OsMemoryProvider;
using pz::memory::binary_kib;
using pz::memory::binary_mib;
using pz::platform::vm::PageAccess;

TEST(GuestVaTest, OverflowBoundariesAndOverlapDetection) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};

    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.rebased_guest_base = GuestVirtAddr{0x1'0000'0000ULL};
    cfg.mode = AddressingMode::ApertureRebased;
    cfg.partition_count = 4;

    auto va_res = GuestVaManager::create(cfg, budget, phys);
    ASSERT_TRUE(va_res.has_value());
    auto& va = *va_res;

    // Zero size / overflow / out of aperture
    EXPECT_FALSE(va->reserve(VaReserveParams{ByteSize{0}, GuestVirtAddr{0}, 0}).has_value());
    EXPECT_FALSE(va->reserve(VaReserveParams{
                                 ByteSize{std::numeric_limits<std::uint64_t>::max()},
                                 GuestVirtAddr{0},
                                 0})
                     .has_value());

    // Fixed reserve outside aperture
    EXPECT_FALSE(va->reserve(VaReserveParams{
                                 binary_kib(64),
                                 GuestVirtAddr{0x1000ULL},
                                 0})
                     .has_value());

    // Valid fixed reserve + overlapping fixed reserve rejected
    const GuestVirtAddr fixed_addr{cfg.rebased_guest_base.value() + binary_kib(128).value()};
    auto h1 = va->reserve(VaReserveParams{binary_kib(256), fixed_addr, 0});
    ASSERT_TRUE(h1.has_value());

    auto overlap = va->reserve(VaReserveParams{
        binary_kib(64),
        GuestVirtAddr{fixed_addr.value() + binary_kib(64).value()},
        0});
    EXPECT_FALSE(overlap.has_value());

    // Adjacent non-overlapping reserve succeeds
    auto adj = va->reserve(VaReserveParams{
        binary_kib(64),
        GuestVirtAddr{fixed_addr.value() + binary_kib(256).value()},
        0});
    ASSERT_TRUE(adj.has_value());

    ASSERT_TRUE(va->release(*h1).has_value());
    ASSERT_TRUE(va->release(*adj).has_value());
}

TEST(GuestVaTest, PhysicalAliasingVisibilityAndNonDoubleCharging) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};

    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.rebased_guest_base = GuestVirtAddr{0x2'0000'0000ULL};
    cfg.mode = AddressingMode::ApertureRebased;
    cfg.partition_count = 8;

    auto va_res = GuestVaManager::create(cfg, budget, phys);
    ASSERT_TRUE(va_res.has_value());
    auto& va = *va_res;

    PhysicalBackingDesc bdesc;
    bdesc.size = binary_kib(128);
    bdesc.max_access = PageAccess::ReadWrite;
    bdesc.domain = BackingDomain::HostRamSection;
    bdesc.charge_title_budget = true;

    auto backing_res = phys.allocate(bdesc);
    ASSERT_TRUE(backing_res.has_value());
    const PhysicalAllocationId backing = *backing_res;

    EXPECT_EQ(budget.snapshot().committed_physical_backing_bytes, binary_kib(128).value());

    auto h_rw = va->reserve(VaReserveParams{binary_kib(128), GuestVirtAddr{0}, 0});
    auto h_ro = va->reserve(VaReserveParams{binary_kib(128), GuestVirtAddr{0}, 0});
    ASSERT_TRUE(h_rw.has_value());
    ASSERT_TRUE(h_ro.has_value());

    // Primary RW mapping
    ASSERT_TRUE(va->map_physical(*h_rw, ByteSize{0}, binary_kib(128), backing, ByteSize{0}, PageAccess::ReadWrite).has_value());
    EXPECT_EQ(budget.snapshot().committed_physical_backing_bytes, binary_kib(128).value());
    EXPECT_EQ(budget.snapshot().aliased_mapping_bytes, 0ULL);
    EXPECT_EQ(budget.snapshot().active_alias_view_count, 0ULL);

    // Alias RO mapping of the same PhysicalAllocationId
    ASSERT_TRUE(va->map_physical(*h_ro, ByteSize{0}, binary_kib(128), backing, ByteSize{0}, PageAccess::ReadOnly).has_value());
    EXPECT_EQ(budget.snapshot().committed_physical_backing_bytes, binary_kib(128).value());
    EXPECT_EQ(budget.snapshot().aliased_mapping_bytes, binary_kib(128).value());
    EXPECT_EQ(budget.snapshot().active_alias_view_count, 1ULL);

    auto info_rw = va->query_allocation(*h_rw);
    auto info_ro = va->query_allocation(*h_ro);
    ASSERT_TRUE(info_rw.has_value());
    ASSERT_TRUE(info_ro.has_value());

    // Translate checks
    auto tx_rw = va->translate(info_rw->guest_base, binary_kib(4), PageAccess::ReadWrite);
    ASSERT_TRUE(tx_rw.has_value());
    auto tx_ro_denied = va->translate(info_ro->guest_base, binary_kib(4), PageAccess::ReadWrite);
    EXPECT_FALSE(tx_ro_denied.has_value());
    auto tx_ro_ok = va->translate(info_ro->guest_base, binary_kib(4), PageAccess::ReadOnly);
    ASSERT_TRUE(tx_ro_ok.has_value());

    // Write via RW alias, verify visible through RO alias
    auto* rw_ptr = reinterpret_cast<volatile std::uint64_t*>(tx_rw->as_ptr());
    const auto* ro_ptr = reinterpret_cast<const volatile std::uint64_t*>(tx_ro_ok->as_ptr());
    rw_ptr[0] = 0xCAFEBABE'DEADBEEFULL;
    rw_ptr[512] = 0x12345678'9ABCDEF0ULL;
    EXPECT_EQ(ro_ptr[0], 0xCAFEBABE'DEADBEEFULL);
    EXPECT_EQ(ro_ptr[512], 0x12345678'9ABCDEF0ULL);

    ASSERT_TRUE(va->release(*h_ro).has_value());
    EXPECT_EQ(budget.snapshot().aliased_mapping_bytes, 0ULL);
    EXPECT_EQ(budget.snapshot().active_alias_view_count, 0ULL);
    EXPECT_EQ(budget.snapshot().committed_physical_backing_bytes, binary_kib(128).value());

    ASSERT_TRUE(va->release(*h_rw).has_value());
    ASSERT_TRUE(phys.release(backing).has_value());
    EXPECT_EQ(budget.snapshot().committed_physical_backing_bytes, 0ULL);
}

TEST(GuestVaTest, PartialUnmapPlaceholderRestorationAndProtect) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};

    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.rebased_guest_base = GuestVirtAddr{0x3'0000'0000ULL};
    cfg.mode = AddressingMode::ApertureRebased;
    cfg.partition_count = 4;

    auto va_res = GuestVaManager::create(cfg, budget, phys);
    ASSERT_TRUE(va_res.has_value());
    auto& va = *va_res;

    PhysicalBackingDesc bdesc;
    bdesc.size = binary_kib(192);
    bdesc.max_access = PageAccess::ReadWrite;
    auto backing = *phys.allocate(bdesc);

    auto h = *va->reserve(VaReserveParams{binary_kib(192), GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(h, ByteSize{0}, binary_kib(192), backing, ByteSize{0}, PageAccess::ReadWrite).has_value());

    const GuestVirtAddr base = va->query_allocation(h)->guest_base;
    auto* ptr_left = va->translate(base, binary_kib(64), PageAccess::ReadWrite)->as_byte_ptr();
    auto* ptr_right = va->translate(GuestVirtAddr{base.value() + binary_kib(128).value()}, binary_kib(64), PageAccess::ReadWrite)->as_byte_ptr();
    ptr_left[0] = std::byte{0xAA};
    ptr_right[0] = std::byte{0xBB};

    // Partial unmap of the middle 64 KiB [64 KiB, 128 KiB)
    ASSERT_TRUE(va->unmap_range(h, binary_kib(64), binary_kib(64)).has_value());

    // Middle range is now ReservedUnmapped
    auto mid_info = va->lookup(GuestVirtAddr{base.value() + binary_kib(64).value()});
    ASSERT_TRUE(mid_info.has_value());
    EXPECT_EQ(mid_info->state, VaSegmentState::ReservedUnmapped);

    // Left and right survivors remain mapped and retain contents
    auto left_tx = va->translate(base, binary_kib(64), PageAccess::ReadWrite);
    auto right_tx = va->translate(GuestVirtAddr{base.value() + binary_kib(128).value()}, binary_kib(64), PageAccess::ReadWrite);
    ASSERT_TRUE(left_tx.has_value());
    ASSERT_TRUE(right_tx.has_value());
    EXPECT_EQ(left_tx->as_byte_ptr()[0], std::byte{0xAA});
    EXPECT_EQ(right_tx->as_byte_ptr()[0], std::byte{0xBB});

    // Protect left survivor to ReadOnly
    ASSERT_TRUE(va->protect_range(h, ByteSize{0}, binary_kib(64), PageAccess::ReadOnly).has_value());
    EXPECT_FALSE(va->translate(base, binary_kib(64), PageAccess::ReadWrite).has_value());
    EXPECT_TRUE(va->translate(base, binary_kib(64), PageAccess::ReadOnly).has_value());

    // Re-map middle 64 KiB into the restored placeholder
    ASSERT_TRUE(va->map_physical(h, binary_kib(64), binary_kib(64), backing, binary_kib(64), PageAccess::ReadWrite).has_value());
    EXPECT_TRUE(va->translate(GuestVirtAddr{base.value() + binary_kib(64).value()}, binary_kib(64), PageAccess::ReadWrite).has_value());

    ASSERT_TRUE(va->release(h).has_value());
    ASSERT_TRUE(phys.release(backing).has_value());
}

TEST(GuestVaTest, SplitMergeStaleHandlesAndDoubleRelease) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};

    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.rebased_guest_base = GuestVirtAddr{0x4'0000'0000ULL};
    cfg.mode = AddressingMode::ApertureRebased;
    cfg.partition_count = 4;

    auto va = *GuestVaManager::create(cfg, budget, phys);
    auto h = *va->reserve(VaReserveParams{binary_kib(128), GuestVirtAddr{0}, 0});

    auto right_res = va->split_allocation(h, binary_kib(64));
    ASSERT_TRUE(right_res.has_value());
    VaHandle h_right = *right_res;

    EXPECT_EQ(va->query_allocation(h)->size, binary_kib(64));
    EXPECT_EQ(va->query_allocation(h_right)->size, binary_kib(64));

    auto merged = va->merge_allocations(h, h_right);
    ASSERT_TRUE(merged.has_value());
    EXPECT_EQ(va->query_allocation(*merged)->size, binary_kib(128));

    // Release and verify stale handle + double release
    ASSERT_TRUE(va->release(*merged).has_value());
    EXPECT_FALSE(va->release(*merged).has_value());
    EXPECT_FALSE(va->query_allocation(*merged).has_value());
    EXPECT_FALSE(va->query_allocation(h_right).has_value());
}

TEST(GuestVaTest, TransactionalRollbackUnderFaultInjection) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    auto fault_os = std::make_shared<FaultInjectingOsMemoryProvider>(
        std::make_shared<Win32OsMemoryProvider>());
    PhysicalMemoryManager phys{budget, fault_os};

    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.rebased_guest_base = GuestVirtAddr{0x5'0000'0000ULL};
    cfg.mode = AddressingMode::ApertureRebased;
    cfg.partition_count = 4;

    auto va = *GuestVaManager::create(cfg, budget, phys, fault_os);
    PhysicalBackingDesc bdesc;
    bdesc.size = binary_kib(192);
    bdesc.max_access = PageAccess::ReadWrite;
    auto backing = *phys.allocate(bdesc);

    auto h = *va->reserve(VaReserveParams{binary_kib(192), GuestVirtAddr{0}, 0});

    // Fail MapSectionView on first call
    fault_os->fail_on_nth_call(
        OsMemoryOp::MapSectionView,
        1,
        Error::make(ErrorCategory::OutOfMemory, "injected map failure"));
    auto failed_map = va->map_physical(h, ByteSize{0}, binary_kib(192), backing, ByteSize{0}, PageAccess::ReadWrite);
    ASSERT_FALSE(failed_map.has_value());
    EXPECT_EQ(va->query_allocation(h)->state, VaSegmentState::ReservedUnmapped);
    fault_os->clear_faults();

    // Now map cleanly, then reset fault counters and inject failure on MapSectionView during partial unmap
    ASSERT_TRUE(va->map_physical(h, ByteSize{0}, binary_kib(192), backing, ByteSize{0}, PageAccess::ReadWrite).has_value());
    const GuestVirtAddr base = va->query_allocation(h)->guest_base;
    va->translate(base, binary_kib(64), PageAccess::ReadWrite)->as_byte_ptr()[0] = std::byte{0x77};

    fault_os->clear_faults();
    fault_os->fail_on_nth_call(
        OsMemoryOp::MapSectionView,
        1,
        Error::make(ErrorCategory::OutOfMemory, "injected remap failure during partial unmap"));
    auto failed_unmap = va->unmap_range(h, binary_kib(64), binary_kib(64));
    ASSERT_FALSE(failed_unmap.has_value());
    fault_os->clear_faults();

    // Original mapping must be rolled back intact
    auto rolled_back = va->translate(base, binary_kib(64), PageAccess::ReadWrite);
    ASSERT_TRUE(rolled_back.has_value());
    EXPECT_EQ(rolled_back->as_byte_ptr()[0], std::byte{0x77});

    ASSERT_TRUE(va->release(h).has_value());
    ASSERT_TRUE(phys.release(backing).has_value());
}

TEST(GuestVaTest, Concurrent16ThreadMappingsAndLookups) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};

    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(32);
    cfg.rebased_guest_base = GuestVirtAddr{0x6'0000'0000ULL};
    cfg.mode = AddressingMode::ApertureRebased;
    cfg.partition_count = 16;

    auto va = *GuestVaManager::create(cfg, budget, phys);

    constexpr int kThreads = 16;
    constexpr int kIters = 12;
    std::atomic<int> failures{0};

    std::vector<std::jthread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([t, &va, &phys, &failures]() {
            PhysicalBackingDesc bdesc;
            bdesc.size = binary_kib(64);
            bdesc.max_access = PageAccess::ReadWrite;
            auto backing = phys.allocate(bdesc);
            if (!backing.has_value()) {
                failures.fetch_add(1, std::memory_order_relaxed);
                return;
            }

            for (int i = 0; i < kIters; ++i) {
                auto h = va->reserve(VaReserveParams{binary_kib(64), GuestVirtAddr{0}, 0});
                if (!h.has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                if (!va->map_physical(*h, ByteSize{0}, binary_kib(64), *backing, ByteSize{0}, PageAccess::ReadWrite).has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    (void)va->release(*h);
                    break;
                }
                auto info = va->query_allocation(*h);
                if (!info.has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    (void)va->release(*h);
                    break;
                }
                auto tx = va->translate(info->guest_base, binary_kib(64), PageAccess::ReadWrite);
                if (!tx.has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    (void)va->release(*h);
                    break;
                }
                tx->as_byte_ptr()[0] = static_cast<std::byte>((t + i) & 0xFF);
                if (!va->release(*h).has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }
            (void)phys.release(*backing);
        });
    }
    threads.clear();

    EXPECT_EQ(failures.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(phys.active_backing_count(), 0U);
}

TEST(GuestVaTest, DirectIdentityAddressingMode) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};

    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.mode = AddressingMode::DirectIdentity;
    cfg.partition_count = 4;

    auto va_res = GuestVaManager::create(cfg, budget, phys);
    ASSERT_TRUE(va_res.has_value());
    auto& va = *va_res;

    EXPECT_EQ(va->addressing_mode(), AddressingMode::DirectIdentity);
    EXPECT_EQ(va->guest_aperture_base().value(), va->host_aperture_base().value());

    PhysicalBackingDesc bdesc;
    bdesc.size = binary_kib(64);
    bdesc.max_access = PageAccess::ReadWrite;
    auto backing = *phys.allocate(bdesc);

    auto h = *va->reserve(VaReserveParams{binary_kib(64), GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(h, ByteSize{0}, binary_kib(64), backing, ByteSize{0}, PageAccess::ReadWrite).has_value());

    auto info = va->query_allocation(h);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info->guest_base.value(), info->host_base.value());

    auto tx = va->translate(info->guest_base, binary_kib(64), PageAccess::ReadWrite);
    ASSERT_TRUE(tx.has_value());
    EXPECT_EQ(tx->value(), info->guest_base.value());
    tx->as_byte_ptr()[0] = std::byte{0x5A};
    EXPECT_EQ(tx->as_byte_ptr()[0], std::byte{0x5A});

    ASSERT_TRUE(va->release(h).has_value());
    ASSERT_TRUE(phys.release(backing).has_value());
}

TEST(GuestVaSection10Test, PinGuardBlocksMutationsUntilReleased) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};
    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.mode = AddressingMode::DirectIdentity;
    cfg.partition_count = 4;

    auto va = *GuestVaManager::create(cfg, budget, phys);
    PhysicalBackingDesc bdesc;
    bdesc.size = binary_kib(128);
    bdesc.max_access = PageAccess::ReadWrite;
    auto backing = *phys.allocate(bdesc);

    auto h = *va->reserve(VaReserveParams{binary_kib(128), GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(h, ByteSize{0}, binary_kib(128), backing, ByteSize{0}, PageAccess::ReadWrite).has_value());

    {
        auto pin = va->pin_allocation(h);
        ASSERT_TRUE(pin.has_value());
        EXPECT_EQ(*va->pin_count(h), 1U);

        EXPECT_EQ(va->unmap_range(h, ByteSize{0}, binary_kib(64)).error().category, ErrorCategory::InvalidState);
        EXPECT_EQ(va->protect_range(h, ByteSize{0}, binary_kib(64), PageAccess::ReadOnly).error().category, ErrorCategory::InvalidState);
        EXPECT_EQ(va->split_allocation(h, binary_kib(64)).error().category, ErrorCategory::InvalidState);
        EXPECT_EQ(va->release(h).error().category, ErrorCategory::InvalidState);
    }

    EXPECT_EQ(*va->pin_count(h), 0U);
    ASSERT_TRUE(va->release(h).has_value());
    ASSERT_TRUE(phys.release(backing).has_value());
}

TEST(GuestVaSection10Test, EnforceWxForbidsRwxAndSimultaneousRwRxAliases) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};
    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.mode = AddressingMode::DirectIdentity;
    cfg.partition_count = 4;

    auto va = *GuestVaManager::create(cfg, budget, phys);
    PhysicalBackingDesc bdesc;
    bdesc.size = binary_kib(64);
    bdesc.max_access = PageAccess::ExecuteReadWrite;
    bdesc.enforce_wx = true;
    auto backing = *phys.allocate(bdesc);

    auto h1 = *va->reserve(VaReserveParams{binary_kib(64), GuestVirtAddr{0}, 0});
    auto h2 = *va->reserve(VaReserveParams{binary_kib(64), GuestVirtAddr{0}, 0});

    // Direct RWX view must be rejected
    auto rwx_res = va->map_physical(h1, ByteSize{0}, binary_kib(64), backing, ByteSize{0}, PageAccess::ExecuteReadWrite);
    ASSERT_FALSE(rwx_res.has_value());
    EXPECT_EQ(rwx_res.error().category, ErrorCategory::PermissionDenied);

    // Map h1 as ReadWrite, then try to alias h2 as ExecuteRead -> must be rejected
    ASSERT_TRUE(va->map_physical(h1, ByteSize{0}, binary_kib(64), backing, ByteSize{0}, PageAccess::ReadWrite).has_value());
    auto rx_alias = va->map_physical(h2, ByteSize{0}, binary_kib(64), backing, ByteSize{0}, PageAccess::ExecuteRead);
    ASSERT_FALSE(rx_alias.has_value());
    EXPECT_EQ(rx_alias.error().category, ErrorCategory::PermissionDenied);

    // Unmap h1 (writable_views == 0), then h2 ExecuteRead succeeds (verifies SECTION_MAP_EXECUTE fix!)
    ASSERT_TRUE(va->unmap_range(h1, ByteSize{0}, binary_kib(64)).has_value());
    ASSERT_TRUE(va->map_physical(h2, ByteSize{0}, binary_kib(64), backing, ByteSize{0}, PageAccess::ExecuteRead).has_value());

    // Simultaneous ReadWrite alias on h1 while ExecuteRead is active on h2 must be rejected
    auto rw_alias = va->map_physical(h1, ByteSize{0}, binary_kib(64), backing, ByteSize{0}, PageAccess::ReadWrite);
    ASSERT_FALSE(rw_alias.has_value());
    EXPECT_EQ(rw_alias.error().category, ErrorCategory::PermissionDenied);

    // Map h1 as ReadOnly while h2 is ExecuteRead (allowed), then protect_range h1 -> ReadWrite must be rejected!
    ASSERT_TRUE(va->map_physical(h1, ByteSize{0}, binary_kib(64), backing, ByteSize{0}, PageAccess::ReadOnly).has_value());
    auto prot_rw = va->protect_range(h1, ByteSize{0}, binary_kib(64), PageAccess::ReadWrite);
    ASSERT_FALSE(prot_rw.has_value());
    EXPECT_EQ(prot_rw.error().category, ErrorCategory::PermissionDenied);

    ASSERT_TRUE(va->release(h1).has_value());
    ASSERT_TRUE(va->release(h2).has_value());
    ASSERT_TRUE(phys.release(backing).has_value());
}

TEST(GuestVaSection10Test, FourKibPlaceholderViewGranularity) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};
    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.mode = AddressingMode::DirectIdentity;
    cfg.partition_count = 4;

    auto va = *GuestVaManager::create(cfg, budget, phys);

    PhysicalBackingDesc rx_desc;
    rx_desc.size = ByteSize::kib(4);
    rx_desc.max_access = PageAccess::ExecuteReadWrite;
    rx_desc.enforce_wx = true;
    auto rx_backing = *phys.allocate(rx_desc);

    PhysicalBackingDesc rw_desc;
    rw_desc.size = ByteSize::kib(4);
    rw_desc.max_access = PageAccess::ReadWrite;
    auto rw_backing = *phys.allocate(rw_desc);

    auto h = *va->reserve(VaReserveParams{binary_kib(64), GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(h, ByteSize::kib(4), ByteSize::kib(4), rx_backing, ByteSize{0}, PageAccess::ExecuteRead).has_value());
    ASSERT_TRUE(va->map_physical(h, ByteSize::kib(8), ByteSize::kib(4), rw_backing, ByteSize{0}, PageAccess::ReadWrite).has_value());

    const GuestVirtAddr base = va->query_allocation(h)->guest_base;
    EXPECT_TRUE(va->translate(GuestVirtAddr{base.value() + 4096ULL}, ByteSize::kib(4), PageAccess::ExecuteRead).has_value());
    auto rw_tx = va->translate(GuestVirtAddr{base.value() + 8192ULL}, ByteSize::kib(4), PageAccess::ReadWrite);
    ASSERT_TRUE(rw_tx.has_value());
    rw_tx->as_byte_ptr()[0] = std::byte{0xC3};
    EXPECT_EQ(rw_tx->as_byte_ptr()[0], std::byte{0xC3});

    ASSERT_TRUE(va->release(h).has_value());
    ASSERT_TRUE(phys.release(rx_backing).has_value());
    ASSERT_TRUE(phys.release(rw_backing).has_value());
}

TEST(GuestVaSection10Test, DoubleFaultRollbackTransitionsToFailClosedPoisoned) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    auto fault_os = std::make_shared<FaultInjectingOsMemoryProvider>(
        std::make_shared<Win32OsMemoryProvider>());
    PhysicalMemoryManager phys{budget, fault_os};

    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.mode = AddressingMode::DirectIdentity;
    cfg.partition_count = 4;
    auto va = *GuestVaManager::create(cfg, budget, phys, fault_os);

    PhysicalBackingDesc bdesc;
    bdesc.size = binary_kib(192);
    bdesc.max_access = PageAccess::ReadWrite;
    auto backing = *phys.allocate(bdesc);

    auto h = *va->reserve(VaReserveParams{binary_kib(192), GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(h, ByteSize{0}, binary_kib(192), backing, ByteSize{0}, PageAccess::ReadWrite).has_value());

    // Double-fault on MapSectionView: 1st fails survivor remap, 2nd fails rollback remap -> Poisoned!
    fault_os->clear_faults();
    fault_os->fail_on_nth_call(
        OsMemoryOp::MapSectionView,
        1,
        Error::make(ErrorCategory::OutOfMemory, "primary remap fault"));
    fault_os->fail_on_nth_call(
        OsMemoryOp::MapSectionView,
        2,
        Error::make(ErrorCategory::OutOfMemory, "rollback remap fault"));

    auto double_fault = va->unmap_range(h, binary_kib(64), binary_kib(64));
    ASSERT_FALSE(double_fault.has_value());
    fault_os->clear_faults();

    const GuestVirtAddr base = va->query_allocation(h)->guest_base;
    auto seg = va->lookup(base);
    ASSERT_TRUE(seg.has_value());
    EXPECT_EQ(seg->state, VaSegmentState::Poisoned);

    // Fail-closed: all future operations on poisoned handle/range must fail with InvalidState
    EXPECT_EQ(va->translate(base, binary_kib(64), PageAccess::ReadOnly).error().category, ErrorCategory::InvalidState);
    EXPECT_EQ(va->protect_range(h, ByteSize{0}, binary_kib(64), PageAccess::ReadOnly).error().category, ErrorCategory::InvalidState);
    EXPECT_EQ(va->unmap_range(h, ByteSize{0}, binary_kib(64)).error().category, ErrorCategory::InvalidState);
    EXPECT_EQ(va->split_allocation(h, binary_kib(64)).error().category, ErrorCategory::InvalidState);

    ASSERT_TRUE(phys.release(backing).has_value());
}

}  // namespace
