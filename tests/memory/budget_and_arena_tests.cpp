// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/persistent_arena.hpp"
#include "pz/memory/physical_memory.hpp"

namespace {

using pz::core::ByteSize;
using pz::core::Error;
using pz::core::ErrorCategory;
using pz::memory::ArenaBlock;
using pz::memory::ArenaConfig;
using pz::memory::ArenaMetrics;
using pz::memory::BackingDomain;
using pz::memory::FaultInjectingOsMemoryProvider;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetSnapshot;
using pz::memory::MemoryBudgetTracker;
using pz::memory::OsMemoryOp;
using pz::memory::PersistentBackingArena;
using pz::memory::PhysicalAllocationId;
using pz::memory::PhysicalBackingDesc;
using pz::memory::PhysicalMemoryManager;
using pz::memory::Win32OsMemoryProvider;
using pz::memory::binary_gib;
using pz::memory::binary_kib;
using pz::memory::binary_mib;
using pz::memory::decimal_gb;
using pz::memory::decimal_kb;
using pz::memory::decimal_mb;
using pz::platform::vm::PageAccess;

TEST(MemoryUnitsTest, DecimalVsBinaryUnits) {
    EXPECT_EQ(decimal_kb(1).value(), 1'000ULL);
    EXPECT_EQ(decimal_mb(1).value(), 1'000'000ULL);
    EXPECT_EQ(decimal_gb(1).value(), 1'000'000'000ULL);
    EXPECT_EQ(binary_kib(1).value(), 1'024ULL);
    EXPECT_EQ(binary_mib(1).value(), 1'048'576ULL);
    EXPECT_EQ(binary_gib(1).value(), 1'073'741'824ULL);
    EXPECT_NE(decimal_gb(16).value(), binary_gib(16).value());
}

TEST(MemoryBudgetTest, EightCategoryAccountingAndExhaustion) {
    MemoryBudgetConfig cfg;
    cfg.guest_physical_capacity = binary_mib(16);
    cfg.title_accessible_budget = binary_mib(8);
    cfg.host_ram_limit = binary_mib(12);
    cfg.host_gpu_limit = binary_mib(6);

    MemoryBudgetTracker budget{cfg};

    // Guest VA reservation
    ASSERT_TRUE(budget.try_reserve_guest_va(binary_mib(32)).has_value());
    EXPECT_EQ(budget.snapshot().guest_va_reserved_bytes, binary_mib(32).value());

    // Physical backing (title budget = 8 MiB, host RAM = 12 MiB)
    ASSERT_TRUE(budget.try_charge_physical_backing(binary_mib(6), true, false).has_value());
    auto over_title = budget.try_charge_physical_backing(binary_mib(3), true, false);
    EXPECT_FALSE(over_title.has_value());

    // Non-title physical backing can still use remaining host RAM (12 - 6 = 6 MiB)
    ASSERT_TRUE(budget.try_charge_physical_backing(binary_mib(4), false, false).has_value());
    auto over_ram = budget.try_charge_physical_backing(binary_mib(3), false, false);
    EXPECT_FALSE(over_ram.has_value());

    // Host GPU limit (6 MiB) - release some RAM/title first
    budget.release_physical_backing(binary_mib(6), true, false);
    budget.release_physical_backing(binary_mib(4), false, false);
    ASSERT_TRUE(budget.try_charge_physical_backing(binary_mib(6), true, true).has_value());
    auto over_gpu = budget.try_charge_physical_backing(binary_mib(1), true, true);
    EXPECT_FALSE(over_gpu.has_value());
    budget.release_physical_backing(binary_mib(6), true, true);

    // Staging and alias tracking
    ASSERT_TRUE(budget.try_charge_staging(binary_mib(2)).has_value());
    budget.record_alias_mapping(binary_mib(4));
    budget.record_alias_mapping(binary_mib(4));
    MemoryBudgetSnapshot snap = budget.snapshot();
    EXPECT_EQ(snap.temporary_staging_bytes, binary_mib(2).value());
    EXPECT_EQ(snap.aliased_mapping_bytes, binary_mib(8).value());
    EXPECT_EQ(snap.active_alias_view_count, 2ULL);
    EXPECT_EQ(snap.committed_physical_backing_bytes, 0ULL);

    budget.release_alias_mapping(binary_mib(4));
    budget.release_alias_mapping(binary_mib(4));
    budget.release_staging(binary_mib(2));
    budget.release_guest_va(binary_mib(32));

    snap = budget.snapshot();
    EXPECT_EQ(snap.guest_va_reserved_bytes, 0ULL);
    EXPECT_EQ(snap.temporary_staging_bytes, 0ULL);
    EXPECT_EQ(snap.aliased_mapping_bytes, 0ULL);
    EXPECT_EQ(snap.active_alias_view_count, 0ULL);
    EXPECT_GE(snap.peak_guest_va_reserved_bytes, binary_mib(32).value());
    EXPECT_GE(snap.peak_aliased_mapping_bytes, binary_mib(8).value());

    // Console config presets
    const auto xs = MemoryBudgetConfig::series_x_configurable();
    const auto ss = MemoryBudgetConfig::series_s_configurable();
    EXPECT_EQ(xs.guest_physical_capacity, binary_gib(16));
    EXPECT_EQ(ss.guest_physical_capacity, binary_gib(10));
    EXPECT_LT(xs.title_accessible_budget, xs.guest_physical_capacity);
    EXPECT_LT(ss.title_accessible_budget, ss.guest_physical_capacity);
}

TEST(PhysicalMemoryTest, DoubleReleaseAndFaultInjectionRollback) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    auto fault_os = std::make_shared<FaultInjectingOsMemoryProvider>(
        std::make_shared<Win32OsMemoryProvider>());
    PhysicalMemoryManager phys{budget, fault_os};

    // Inject failure on first CreateSection
    fault_os->fail_on_nth_call(
        OsMemoryOp::CreateSection,
        1,
        Error::make(ErrorCategory::OutOfMemory, "injected section failure"));

    PhysicalBackingDesc desc;
    desc.size = binary_kib(64);
    desc.max_access = PageAccess::ReadWrite;
    desc.domain = BackingDomain::HostRamSection;
    desc.charge_title_budget = true;

    auto failed_alloc = phys.allocate(desc);
    ASSERT_FALSE(failed_alloc.has_value());
    EXPECT_EQ(phys.active_backing_count(), 0U);
    EXPECT_EQ(budget.snapshot().committed_physical_backing_bytes, 0ULL);
    EXPECT_EQ(budget.snapshot().host_ram_consumption_bytes, 0ULL);

    fault_os->clear_faults();

    // Valid allocation + double release check
    auto ok_alloc = phys.allocate(desc);
    ASSERT_TRUE(ok_alloc.has_value());
    const PhysicalAllocationId id = *ok_alloc;
    EXPECT_EQ(phys.active_backing_count(), 1U);
    EXPECT_EQ(budget.snapshot().committed_physical_backing_bytes, binary_kib(64).value());

    ASSERT_TRUE(phys.release(id).has_value());
    EXPECT_EQ(phys.active_backing_count(), 0U);
    EXPECT_EQ(budget.snapshot().committed_physical_backing_bytes, 0ULL);

    // Second release must fail cleanly without double-freeing budget
    auto double_rel = phys.release(id);
    EXPECT_FALSE(double_rel.has_value());
    EXPECT_EQ(budget.snapshot().committed_physical_backing_bytes, 0ULL);
}

TEST(PersistentArenaTest, LazyCommitBoundedTlcFragmentationAndOsCalls) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    auto os = std::make_shared<Win32OsMemoryProvider>();

    ArenaConfig cfg;
    cfg.reserve_size = binary_mib(16);
    cfg.chunk_size = binary_mib(1);
    cfg.max_thread_cache_bytes = binary_kib(256);
    cfg.shard_count = 4;

    auto arena_res = PersistentBackingArena::create(cfg, budget, os);
    ASSERT_TRUE(arena_res.has_value());
    auto& arena = *arena_res;

    const ArenaMetrics m0 = arena->metrics();
    EXPECT_EQ(m0.reserved_bytes, binary_mib(16).value());
    EXPECT_EQ(m0.committed_bytes, 0ULL);

    // Allocate 64 KiB -> commits first chunk lazily
    auto b1 = arena->allocate(binary_kib(64), 4096);
    ASSERT_TRUE(b1.has_value());
    EXPECT_NE(b1->host_address.as_ptr(), nullptr);
    EXPECT_GE(b1->allocated_size.value(), binary_kib(64).value());

    const std::uint64_t commits_after_first =
        arena->metrics().os_calls.count(OsMemoryOp::CommitVirtual);
    EXPECT_GE(commits_after_first, 1ULL);

    // Prime 32 KiB size class, then churn 32 KiB blocks with zero additional OS commit calls
    {
        auto prime = arena->allocate(binary_kib(32), 4096);
        ASSERT_TRUE(prime.has_value());
        ASSERT_TRUE(arena->deallocate(prime->handle).has_value());
    }
    const std::uint64_t commits_after_prime =
        arena->metrics().os_calls.count(OsMemoryOp::CommitVirtual);

    for (int i = 0; i < 64; ++i) {
        auto blk = arena->allocate(binary_kib(32), 4096);
        ASSERT_TRUE(blk.has_value());
        auto* bytes = blk->host_address.as_byte_ptr();
        bytes[0] = static_cast<std::byte>(i & 0xFF);
        ASSERT_TRUE(arena->deallocate(blk->handle).has_value());
    }
    EXPECT_EQ(arena->metrics().os_calls.count(OsMemoryOp::CommitVirtual), commits_after_prime);

    // Bounded TLC: allocate 512 KiB in 64 KiB blocks (> 256 KiB TLC limit) and deallocate all
    std::vector<ArenaBlock> blocks;
    for (int i = 0; i < 8; ++i) {
        auto blk = arena->allocate(binary_kib(64), 4096);
        ASSERT_TRUE(blk.has_value());
        blocks.push_back(*blk);
    }
    for (const auto& blk : blocks) {
        ASSERT_TRUE(arena->deallocate(blk.handle).has_value());
    }
    EXPECT_LE(arena->metrics().thread_cache_bytes, cfg.max_thread_cache_bytes.value());

    arena->flush_current_thread_cache();
    EXPECT_EQ(arena->metrics().thread_cache_bytes, 0ULL);

    // Deallocate initial block and reclaim idle chunks
    ASSERT_TRUE(arena->deallocate(b1->handle).has_value());
    const ByteSize reclaimed = arena->reclaim_idle_chunks();
    EXPECT_GT(reclaimed.value(), 0ULL);
    EXPECT_EQ(arena->metrics().in_use_bytes, 0ULL);
}

TEST(PersistentArenaTest, MultiThreadedConcurrentAllocations) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    ArenaConfig cfg;
    cfg.reserve_size = binary_mib(32);
    cfg.chunk_size = binary_mib(1);
    cfg.max_thread_cache_bytes = binary_kib(256);
    cfg.shard_count = 16;

    auto arena_res = PersistentBackingArena::create(cfg, budget);
    ASSERT_TRUE(arena_res.has_value());
    auto& arena = *arena_res;

    constexpr int kThreads = 16;
    constexpr int kIters = 32;
    std::atomic<int> failures{0};

    std::vector<std::jthread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([t, &arena, &failures]() {
            for (int i = 0; i < kIters; ++i) {
                auto blk = arena->allocate(binary_kib(16), 4096);
                if (!blk.has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                auto* ptr = blk->host_address.as_byte_ptr();
                const auto tag = static_cast<std::byte>((t + i) & 0xFF);
                ptr[0] = tag;
                ptr[4095] = tag;
                if (ptr[0] != tag || ptr[4095] != tag) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                if (!arena->deallocate(blk->handle).has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
            arena->flush_current_thread_cache();
        });
    }
    threads.clear();

    EXPECT_EQ(failures.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(arena->metrics().in_use_bytes, 0ULL);
}

TEST(PersistentArenaTest, ConcurrentAllocationsWithReclaimIdleChunks) {
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    ArenaConfig cfg;
    cfg.reserve_size = binary_mib(32);
    cfg.chunk_size = binary_mib(1);
    cfg.max_thread_cache_bytes = binary_kib(128);
    cfg.shard_count = 8;

    auto arena_res = PersistentBackingArena::create(cfg, budget);
    ASSERT_TRUE(arena_res.has_value());
    auto& arena = *arena_res;

    constexpr int kWorkers = 12;
    constexpr int kReclaimers = 2;
    constexpr int kIters = 40;
    std::atomic<bool> stop_reclaim{false};
    std::atomic<int> failures{0};

    std::vector<std::jthread> reclaimers;
    reclaimers.reserve(kReclaimers);
    for (int r = 0; r < kReclaimers; ++r) {
        reclaimers.emplace_back([&arena, &stop_reclaim]() {
            while (!stop_reclaim.load(std::memory_order_acquire)) {
                (void)arena->reclaim_idle_chunks();
                std::this_thread::yield();
            }
        });
    }

    std::vector<std::jthread> workers;
    workers.reserve(kWorkers);
    for (int t = 0; t < kWorkers; ++t) {
        workers.emplace_back([t, &arena, &failures]() {
            for (int i = 0; i < kIters; ++i) {
                auto blk = arena->allocate(binary_kib(16), 4096);
                if (!blk.has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                auto* ptr = blk->host_address.as_byte_ptr();
                const auto tag = static_cast<std::byte>((t * 7 + i) & 0xFF);
                ptr[0] = tag;
                ptr[4095] = tag;
                if (ptr[0] != tag || ptr[4095] != tag) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                if (!arena->deallocate(blk->handle).has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                if ((i % 8) == 7) {
                    arena->flush_current_thread_cache();
                }
            }
            arena->flush_current_thread_cache();
        });
    }

    workers.clear();
    stop_reclaim.store(true, std::memory_order_release);
    reclaimers.clear();

    EXPECT_EQ(failures.load(std::memory_order_relaxed), 0);
    EXPECT_EQ(arena->metrics().in_use_bytes, 0ULL);
    (void)arena->reclaim_idle_chunks();
}

}  // namespace
