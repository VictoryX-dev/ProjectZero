// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/core/types.hpp"
#include "pz/kernel/handle_table.hpp"
#include "pz/kernel/kernel_object.hpp"
#include "pz/kernel/sync_primitives.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace {

using pz::core::ByteSize;
using pz::core::Duration;
using pz::core::ErrorCategory;
using pz::core::GuestVirtAddr;
using pz::kernel::AddressWaitService;
using pz::kernel::CancellationSource;
using pz::kernel::EventType;
using pz::kernel::GuestHandle;
using pz::kernel::GuestHandleTable;
using pz::kernel::HandleTableConfig;
using pz::kernel::KernelEvent;
using pz::kernel::KernelMutex;
using pz::kernel::KernelObject;
using pz::kernel::KernelObjectRef;
using pz::kernel::KernelObjectType;
using pz::kernel::KernelSemaphore;
using pz::kernel::WaitResult;
using pz::kernel::WaitService;
using pz::kernel::WaitStatus;
using pz::kernel::WaitableObject;
using pz::kernel::kAccessAll;
using pz::kernel::kAccessQuery;
using pz::kernel::kAccessRead;
using pz::kernel::kAccessSynchronize;
using pz::memory::AddressingMode;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::PhysicalBackingDesc;
using pz::memory::PhysicalMemoryManager;
using pz::memory::binary_kib;
using pz::memory::binary_mib;
using pz::platform::vm::PageAccess;

TEST(HandleTableTest, PermanentSlotRetirementAndMaxHandlesExhaustion) {
    HandleTableConfig cfg;
    cfg.max_handles = 4;
    cfg.max_generations_per_slot = 4;
    GuestHandleTable table{cfg};

    std::vector<GuestHandle> stale_handles;
    // Exhaust slot generations by inserting and closing repeatedly on a 1-handle-at-a-time cycle
    for (int i = 0; i < 16; ++i) {
        auto ev = KernelObjectRef<KernelEvent>(new KernelEvent(EventType::ManualReset, false));
        auto h = table.insert(ev, kAccessAll);
        ASSERT_TRUE(h.has_value());
        stale_handles.push_back(*h);
        ASSERT_TRUE(table.close(*h).has_value());
    }

    EXPECT_GT(table.permanently_retired_slot_count(), 0U);
    EXPECT_EQ(table.active_handle_count(), 0U);

    // Every previously closed handle must remain permanently invalid (zero wraparound)
    for (const auto h : stale_handles) {
        EXPECT_FALSE(table.resolve(h, KernelObjectType::Event, kAccessSynchronize).has_value());
        EXPECT_FALSE(table.query(h).has_value());
    }

    // Exhaust max_handles
    std::vector<GuestHandle> live;
    for (std::uint32_t i = 0; i < cfg.max_handles; ++i) {
        auto ev = KernelObjectRef<KernelEvent>(new KernelEvent(EventType::ManualReset, false));
        auto h = table.insert(ev, kAccessAll);
        ASSERT_TRUE(h.has_value());
        live.push_back(*h);
    }
    auto ev_extra = KernelObjectRef<KernelEvent>(new KernelEvent(EventType::ManualReset, false));
    auto over = table.insert(ev_extra, kAccessAll);
    ASSERT_FALSE(over.has_value());
    EXPECT_EQ(over.error().category, ErrorCategory::OutOfMemory);

    table.close_all();
    EXPECT_EQ(table.active_handle_count(), 0U);
}

TEST(HandleTableTest, DuplicateRightsSubsetAndConcurrentCloseDuringWait) {
    GuestHandleTable table;
    auto ev = KernelObjectRef<KernelEvent>(new KernelEvent(EventType::ManualReset, false));
    auto h1 = *table.insert(ev, kAccessQuery | kAccessSynchronize);

    // Escalating access rights on duplicate must fail with PermissionDenied
    auto escalated = table.duplicate(h1, kAccessAll, false);
    ASSERT_FALSE(escalated.has_value());
    EXPECT_EQ(escalated.error().category, ErrorCategory::PermissionDenied);

    // Subset duplicate succeeds
    auto h2 = *table.duplicate(h1, kAccessSynchronize, false);
    EXPECT_FALSE(table.resolve(h2, KernelObjectType::Event, kAccessQuery).has_value());
    ASSERT_TRUE(table.resolve(h2, KernelObjectType::Event, kAccessSynchronize).has_value());

    // Close h1; object stays alive via h2
    ASSERT_TRUE(table.close(h1).has_value());
    EXPECT_EQ(table.active_handle_count(), 1U);

    // Start a pending wait holding a resolved ref, close h2 concurrently, then signal
    auto resolved = *table.resolve_as<KernelEvent>(h2, KernelObjectType::Event, kAccessSynchronize);
    std::jthread waiter([resolved]() {
        auto wr = WaitService::wait_single(*resolved, 101ULL, Duration{2'000'000'000ULL});
        EXPECT_TRUE(wr.has_value());
        if (wr.has_value()) {
            EXPECT_EQ(wr->status, WaitStatus::Signaled);
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    ASSERT_TRUE(table.close(h2).has_value());
    EXPECT_EQ(table.active_handle_count(), 0U);

    resolved->set();
    waiter.join();
}

TEST(SyncPrimitivesTest, AutoResetPreservedWhenWaitAllCannotSatisfy) {
    KernelEvent auto_ev{EventType::AutoReset, false};
    KernelEvent manual_ev{EventType::ManualReset, false};

    std::atomic<bool> wait_all_started{false};
    std::atomic<WaitStatus> wait_all_status{WaitStatus::Timeout};

    // Waiter 1: wait_all(auto_ev, manual_ev) with short timeout
    std::jthread t_all([&]() {
        std::array<WaitableObject*, 2> objs{&auto_ev, &manual_ev};
        wait_all_started.store(true, std::memory_order_release);
        auto res = WaitService::wait_multiple(objs, true, 1ULL, Duration{40'000'000ULL});
        if (res.has_value()) {
            wait_all_status.store(res->status, std::memory_order_release);
        }
    });

    while (!wait_all_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    // Signal auto_ev ONLY; wait_all cannot satisfy manual_ev so auto_ev MUST remain signaled!
    auto_ev.set();
    t_all.join();
    EXPECT_EQ(wait_all_status.load(std::memory_order_acquire), WaitStatus::Timeout);
    EXPECT_TRUE(auto_ev.is_signaled());

    // A single waiter on auto_ev now consumes the preserved signal immediately
    auto single = WaitService::wait_single(auto_ev, 2ULL, Duration{0});
    ASSERT_TRUE(single.has_value());
    EXPECT_EQ(single->status, WaitStatus::Signaled);
    EXPECT_FALSE(auto_ev.is_signaled());
}

TEST(SyncPrimitivesTest, DuplicateObjectRejectedAndSemaphoreAndMutexSemantics) {
    KernelEvent ev{EventType::ManualReset, true};
    std::array<WaitableObject*, 2> dup_objs{&ev, &ev};
    auto dup_res = WaitService::wait_multiple(dup_objs, true, 1ULL, Duration{0});
    ASSERT_FALSE(dup_res.has_value());
    EXPECT_EQ(dup_res.error().category, ErrorCategory::InvalidArgument);

    // Semaphore limits
    KernelSemaphore sem{1, 3};
    EXPECT_EQ(WaitService::wait_single(sem, 1ULL, Duration{0})->status, WaitStatus::Signaled);
    EXPECT_EQ(WaitService::wait_single(sem, 1ULL, Duration{0})->status, WaitStatus::Timeout);
    auto prev = sem.release_semaphore(2);
    ASSERT_TRUE(prev.has_value());
    EXPECT_EQ(*prev, 0U);
    auto over = sem.release_semaphore(2);
    ASSERT_FALSE(over.has_value());
    EXPECT_EQ(over.error().category, ErrorCategory::OutOfBounds);

    // Recursive mutex & abandonment
    KernelMutex mtx{false};
    EXPECT_EQ(WaitService::wait_single(mtx, 77ULL, Duration{0})->status, WaitStatus::Signaled);
    EXPECT_EQ(WaitService::wait_single(mtx, 77ULL, Duration{0})->status, WaitStatus::Signaled);
    EXPECT_EQ(mtx.recursion_count(), 2U);
    EXPECT_EQ(WaitService::wait_single(mtx, 88ULL, Duration{0})->status, WaitStatus::Timeout);

    ASSERT_TRUE(mtx.release_mutex(77ULL).has_value());
    EXPECT_EQ(mtx.recursion_count(), 1U);
    mtx.abandon_by_owner(77ULL);
    EXPECT_TRUE(mtx.is_abandoned());

    auto acq = WaitService::wait_single(mtx, 88ULL, Duration{0});
    ASSERT_TRUE(acq.has_value());
    EXPECT_EQ(acq->status, WaitStatus::Abandoned);
    EXPECT_TRUE(acq->any_abandoned);
}

TEST(SyncPrimitivesTest, CancellationWakesWaitAndAddressWaitService) {
    KernelEvent ev{EventType::ManualReset, false};
    CancellationSource cancel_src;
    const auto token = cancel_src.token();

    std::jthread canceller([&cancel_src]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        cancel_src.request_cancel();
    });

    auto res = WaitService::wait_single(ev, 5ULL, Duration{2'000'000'000ULL}, &token);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res->status, WaitStatus::Cancelled);
    canceller.join();

    // AddressWaitService + VaPinGuard
    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};
    GuestVaConfig cfg;
    cfg.aperture_size = binary_mib(16);
    cfg.mode = AddressingMode::DirectIdentity;
    cfg.partition_count = 4;
    auto va = *GuestVaManager::create(cfg, budget, phys);

    PhysicalBackingDesc bdesc;
    bdesc.size = binary_kib(64);
    bdesc.max_access = PageAccess::ReadWrite;
    auto backing = *phys.allocate(bdesc);
    auto h = *va->reserve(pz::memory::VaReserveParams{binary_kib(64), GuestVirtAddr{0}, 0});
    ASSERT_TRUE(va->map_physical(h, ByteSize{0}, binary_kib(64), backing, ByteSize{0}, PageAccess::ReadWrite).has_value());

    const GuestVirtAddr addr = va->query_allocation(h)->guest_base;
    auto* word = reinterpret_cast<std::atomic<std::uint32_t>*>(
        va->translate(addr, ByteSize{4}, PageAccess::ReadWrite)->as_ptr());
    word->store(1U, std::memory_order_release);

    std::jthread waker([&va, addr, word]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        word->store(2U, std::memory_order_release);
        (void)AddressWaitService::wake_guest_address_all(*va, addr);
    });

    const std::uint32_t expected = 1U;
    auto aw = AddressWaitService::wait_on_guest_address(
        *va, h, addr, &expected, sizeof(expected), Duration{2'000'000'000ULL});
    ASSERT_TRUE(aw.has_value());
    EXPECT_EQ(*aw, WaitStatus::Signaled);
    waker.join();

    ASSERT_TRUE(va->release(h).has_value());
    ASSERT_TRUE(phys.release(backing).has_value());
}

}  // namespace
