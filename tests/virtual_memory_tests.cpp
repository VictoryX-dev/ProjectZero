// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/platform_caps.hpp"
#include "pz/core/types.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace {

using pz::core::ByteSize;
using pz::core::ErrorCategory;
using pz::core::HostVirtAddr;
using pz::core::platform_capabilities;
using pz::platform::vm::MemoryRegionInfo;
using pz::platform::vm::PageAccess;
using pz::platform::vm::ReserveOptions;
using pz::platform::vm::VirtualReservation;
using pz::platform::vm::system_allocation_granularity;
using pz::platform::vm::system_page_size;

TEST(VirtualMemoryTest, SystemGranularityAndPageSize) {
    EXPECT_EQ(system_page_size(), 4096ULL);
    EXPECT_EQ(system_allocation_granularity(), 65536ULL);
}

TEST(VirtualMemoryTest, InvalidReserveInputs) {
    // Zero size
    auto zero_res = VirtualReservation::reserve(ByteSize{0});
    ASSERT_FALSE(zero_res.has_value());
    EXPECT_EQ(zero_res.error().category, ErrorCategory::InvalidArgument);

    // Non-page-aligned size
    auto unaligned_size = VirtualReservation::reserve(ByteSize{4097});
    ASSERT_FALSE(unaligned_size.has_value());
    EXPECT_EQ(unaligned_size.error().category, ErrorCategory::AlignmentViolation);

    // Non-power-of-two alignment
    ReserveOptions bad_align_opts;
    bad_align_opts.alignment = 128ULL * 1024ULL + 4096ULL;
    auto bad_align = VirtualReservation::reserve(ByteSize::kib(64), bad_align_opts);
    ASSERT_FALSE(bad_align.has_value());
    EXPECT_EQ(bad_align.error().category, ErrorCategory::AlignmentViolation);

    // Alignment smaller than 64 KiB allocation granularity
    ReserveOptions small_align_opts;
    small_align_opts.alignment = 4096ULL;
    auto small_align = VirtualReservation::reserve(ByteSize::kib(64), small_align_opts);
    ASSERT_FALSE(small_align.has_value());
    EXPECT_EQ(small_align.error().category, ErrorCategory::AlignmentViolation);

    // Unaligned preferred_base
    ReserveOptions unaligned_base_opts;
    unaligned_base_opts.preferred_base = HostVirtAddr{0x100001000ULL};
    auto unaligned_base = VirtualReservation::reserve(ByteSize::kib(64), unaligned_base_opts);
    ASSERT_FALSE(unaligned_base.has_value());
    EXPECT_EQ(unaligned_base.error().category, ErrorCategory::AlignmentViolation);

    // Invalid min_address >= max_address
    ReserveOptions bad_range_opts;
    bad_range_opts.min_address = HostVirtAddr{0x20000000ULL};
    bad_range_opts.max_address = HostVirtAddr{0x10000000ULL};
    auto bad_range = VirtualReservation::reserve(ByteSize::kib(64), bad_range_opts);
    ASSERT_FALSE(bad_range.has_value());

    // Placeholder reservation requires 64 KiB allocation granularity
    ReserveOptions bad_placeholder_opts;
    bad_placeholder_opts.use_placeholder = true;
    auto bad_placeholder = VirtualReservation::reserve(ByteSize::kib(4), bad_placeholder_opts);
    ASSERT_FALSE(bad_placeholder.has_value());
    EXPECT_EQ(bad_placeholder.error().category, ErrorCategory::AlignmentViolation);
}

TEST(VirtualMemoryTest, ReserveCommitProtectDecommitReleaseLifecycle) {
    const std::uint64_t page_sz = system_page_size();
    const ByteSize reserve_sz = ByteSize::kib(256);

    auto res = VirtualReservation::reserve(reserve_sz);
    ASSERT_TRUE(res.has_value());
    VirtualReservation vm = std::move(*res);

    EXPECT_FALSE(vm.empty());
    EXPECT_NE(vm.base().as_ptr(), nullptr);
    EXPECT_EQ(vm.size(), reserve_sz);
    EXPECT_EQ(vm.as_span().size(), reserve_sz.value());

    // Initial state must be reserved, not committed
    auto q0 = vm.query(ByteSize{0});
    ASSERT_TRUE(q0.has_value());
    EXPECT_TRUE(q0->is_reserved);
    EXPECT_FALSE(q0->is_committed);

    // Commit first 2 pages as ReadWrite
    const ByteSize commit_sz{page_sz * 2ULL};
    ASSERT_TRUE(vm.commit(ByteSize{0}, commit_sz, PageAccess::ReadWrite).has_value());

    auto q1 = vm.query(ByteSize{0});
    ASSERT_TRUE(q1.has_value());
    EXPECT_TRUE(q1->is_committed);
    EXPECT_EQ(q1->access, PageAccess::ReadWrite);

    // Write and read back data
    auto span = vm.as_span();
    for (std::size_t i = 0; i < commit_sz.value(); ++i) {
        span[i] = static_cast<std::byte>(i & 0xFFU);
    }
    for (std::size_t i = 0; i < commit_sz.value(); ++i) {
        EXPECT_EQ(span[i], static_cast<std::byte>(i & 0xFFU));
    }

    // Protect first page to ReadOnly and verify previous access returned
    auto prev_access = vm.protect(ByteSize{0}, ByteSize{page_sz}, PageAccess::ReadOnly);
    ASSERT_TRUE(prev_access.has_value());
    EXPECT_EQ(*prev_access, PageAccess::ReadWrite);

    auto q2 = vm.query(ByteSize{0});
    ASSERT_TRUE(q2.has_value());
    EXPECT_EQ(q2->access, PageAccess::ReadOnly);

    // Decommit committed pages
    ASSERT_TRUE(vm.decommit(ByteSize{0}, commit_sz).has_value());
    auto q3 = vm.query(ByteSize{0});
    ASSERT_TRUE(q3.has_value());
    EXPECT_TRUE(q3->is_reserved);
    EXPECT_FALSE(q3->is_committed);

    // Release and verify idempotency
    void* raw_base = vm.base().as_ptr();
    ASSERT_TRUE(vm.release().has_value());
    EXPECT_TRUE(vm.empty());
    EXPECT_TRUE(vm.release().has_value());

    MEMORY_BASIC_INFORMATION mbi{};
    ASSERT_NE(VirtualQuery(raw_base, &mbi, sizeof(mbi)), 0U);
    EXPECT_EQ(mbi.State, static_cast<DWORD>(MEM_FREE));
}

TEST(VirtualMemoryTest, InvalidCommitDecommitProtectOperations) {
    VirtualReservation empty_vm;
    EXPECT_EQ(empty_vm.commit(ByteSize{0}, ByteSize::kib(4)).error().category, ErrorCategory::InvalidState);
    EXPECT_EQ(empty_vm.decommit(ByteSize{0}, ByteSize::kib(4)).error().category, ErrorCategory::InvalidState);
    EXPECT_EQ(empty_vm.protect(ByteSize{0}, ByteSize::kib(4), PageAccess::ReadOnly).error().category, ErrorCategory::InvalidState);

    auto res = VirtualReservation::reserve(ByteSize::kib(64));
    ASSERT_TRUE(res.has_value());
    VirtualReservation vm = std::move(*res);

    // Zero size
    EXPECT_EQ(vm.commit(ByteSize{0}, ByteSize{0}).error().category, ErrorCategory::InvalidArgument);
    EXPECT_EQ(vm.decommit(ByteSize{0}, ByteSize{0}).error().category, ErrorCategory::InvalidArgument);
    EXPECT_EQ(vm.protect(ByteSize{0}, ByteSize{0}, PageAccess::ReadOnly).error().category, ErrorCategory::InvalidArgument);

    // Unaligned offset / size
    EXPECT_EQ(vm.commit(ByteSize{1}, ByteSize::kib(4)).error().category, ErrorCategory::AlignmentViolation);
    EXPECT_EQ(vm.commit(ByteSize{0}, ByteSize{4097}).error().category, ErrorCategory::AlignmentViolation);
    EXPECT_EQ(vm.decommit(ByteSize{512}, ByteSize::kib(4)).error().category, ErrorCategory::AlignmentViolation);
    EXPECT_EQ(vm.protect(ByteSize{0}, ByteSize{1024}, PageAccess::ReadOnly).error().category, ErrorCategory::AlignmentViolation);

    // Out of bounds
    EXPECT_EQ(vm.commit(ByteSize::kib(64), ByteSize::kib(4)).error().category, ErrorCategory::OutOfBounds);
    EXPECT_EQ(vm.commit(ByteSize::kib(32), ByteSize::kib(64)).error().category, ErrorCategory::OutOfBounds);
}

TEST(VirtualMemoryTest, RaiiMoveAndDestructorCleanupVerifiedViaVirtualQuery) {
    void* base1 = nullptr;
    void* base2 = nullptr;

    {
        auto r1 = VirtualReservation::reserve(ByteSize::kib(64));
        auto r2 = VirtualReservation::reserve(ByteSize::kib(64));
        ASSERT_TRUE(r1.has_value());
        ASSERT_TRUE(r2.has_value());

        base1 = r1->base().as_ptr();
        base2 = r2->base().as_ptr();

        // Move-assign r2 over r1; base1 must be freed immediately
        *r1 = std::move(*r2);
        EXPECT_TRUE(r2->empty());
        EXPECT_EQ(r1->base().as_ptr(), base2);

        MEMORY_BASIC_INFORMATION mbi1{};
        ASSERT_NE(VirtualQuery(base1, &mbi1, sizeof(mbi1)), 0U);
        EXPECT_EQ(mbi1.State, static_cast<DWORD>(MEM_FREE));
    }

    // Scope exit must have freed base2
    MEMORY_BASIC_INFORMATION mbi2{};
    ASSERT_NE(VirtualQuery(base2, &mbi2, sizeof(mbi2)), 0U);
    EXPECT_EQ(mbi2.State, static_cast<DWORD>(MEM_FREE));
}

TEST(VirtualMemoryTest, BoundedAndPlaceholderReservations) {
    const auto& caps = platform_capabilities();
    if (caps.virtual_alloc2_available) {
        // Placeholder reservation
        ReserveOptions ph_opts;
        ph_opts.use_placeholder = true;
        auto ph_res = VirtualReservation::reserve(ByteSize::kib(128), ph_opts);
        ASSERT_TRUE(ph_res.has_value());
        EXPECT_FALSE(ph_res->empty());

        // Bounded address reservation within a 128 KiB-aligned subrange
        ReserveOptions bounded_opts;
        bounded_opts.min_address = HostVirtAddr{0x10000000ULL};
        bounded_opts.max_address = HostVirtAddr{0x7FFFFFFFULL};
        bounded_opts.alignment = 128ULL * 1024ULL;
        auto bounded = VirtualReservation::reserve(ByteSize::kib(128), bounded_opts);
        ASSERT_TRUE(bounded.has_value())
            << bounded.error().message << " (os_code=" << bounded.error().os_code << ")";
        EXPECT_EQ(bounded->base().value() % bounded_opts.alignment, 0ULL);
        EXPECT_GE(bounded->base(), bounded_opts.min_address);
        EXPECT_LE(bounded->base().value() + bounded->size().value() - 1ULL, bounded_opts.max_address.value());
    }
}

TEST(VirtualMemoryTest, MultiThreadedConcurrentIndependentAllocations) {
    constexpr int kThreadCount = 12;
    constexpr int kIterationsPerThread = 16;
    std::atomic<int> failures{0};

    std::vector<std::jthread> threads;
    threads.reserve(kThreadCount);

    for (int tid = 0; tid < kThreadCount; ++tid) {
        threads.emplace_back([tid, &failures]() {
            const std::uint64_t page_sz = system_page_size();
            for (int iter = 0; iter < kIterationsPerThread; ++iter) {
                auto res = VirtualReservation::reserve(ByteSize::kib(128));
                if (!res.has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                VirtualReservation vm = std::move(*res);

                if (!vm.commit(ByteSize{0}, ByteSize{page_sz * 2ULL}, PageAccess::ReadWrite).has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }

                auto span = vm.as_span();
                const auto marker = static_cast<std::byte>((tid * 31 + iter) & 0xFF);
                span[0] = marker;
                span[page_sz] = marker;

                if (span[0] != marker || span[page_sz] != marker) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }

                if (!vm.protect(ByteSize{0}, ByteSize{page_sz}, PageAccess::ReadOnly).has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }

                if (!vm.decommit(ByteSize{0}, ByteSize{page_sz * 2ULL}).has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }

                if (!vm.release().has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }

    threads.clear();  // Joins all std::jthread instances
    EXPECT_EQ(failures.load(std::memory_order_relaxed), 0);
}

}  // namespace
