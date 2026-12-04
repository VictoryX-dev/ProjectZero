// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <vector>

#include "pz/core/types.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace {

using pz::core::ByteSize;
using pz::core::GuestVirtAddr;
using pz::memory::AddressingMode;
using pz::memory::BackingDomain;
using pz::memory::GuestVaConfig;
using pz::memory::GuestVaManager;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using pz::memory::PhysicalAllocationId;
using pz::memory::PhysicalBackingDesc;
using pz::memory::PhysicalMemoryManager;
using pz::memory::VaHandle;
using pz::memory::VaReserveParams;
using pz::memory::VaSegmentState;
using pz::memory::binary_kib;
using pz::memory::binary_mib;
using pz::platform::vm::PageAccess;

TEST(RandomizedModelTest, SeededOperationsMatchReferencePageModel) {
    constexpr std::uint64_t kGranule = 64ULL * 1024ULL;
    constexpr std::size_t kApertureGranules = 64;  // 4 MiB aperture
    constexpr std::size_t kBackingCount = 4;
    constexpr std::size_t kBackingGranules = 4;    // 256 KiB per backing

    MemoryBudgetTracker budget{MemoryBudgetConfig::series_x_configurable()};
    PhysicalMemoryManager phys{budget};

    GuestVaConfig cfg;
    cfg.aperture_size = ByteSize{kApertureGranules * kGranule};
    cfg.rebased_guest_base = GuestVirtAddr{0x8'0000'0000ULL};
    cfg.mode = AddressingMode::ApertureRebased;
    cfg.partition_count = 4;

    auto va = *GuestVaManager::create(cfg, budget, phys);

    std::vector<PhysicalAllocationId> backings;
    for (std::size_t i = 0; i < kBackingCount; ++i) {
        PhysicalBackingDesc bdesc;
        bdesc.size = ByteSize{kBackingGranules * kGranule};
        bdesc.max_access = PageAccess::ReadWrite;
        bdesc.domain = BackingDomain::HostRamSection;
        backings.push_back(*phys.allocate(bdesc));
    }

    struct RefGranule {
        bool reserved{false};
        bool mapped{false};
        PageAccess access{PageAccess::NoAccess};
        std::size_t backing_idx{0};
        std::size_t backing_granule{0};
        std::uint8_t expected_byte{0};
    };

    struct ActiveAlloc {
        VaHandle handle{};
        std::size_t start_granule{0};
        std::size_t granule_count{0};
    };

    std::array<RefGranule, kApertureGranules> ref_va{};
    std::vector<std::vector<std::uint8_t>> ref_backing(
        kBackingCount, std::vector<std::uint8_t>(kBackingGranules, 0));
    std::vector<ActiveAlloc> allocs;

    std::mt19937_64 rng{0x5A17'2026'0001ULL};

    for (int step = 0; step < 300; ++step) {
        const std::uint64_t op = rng() % 5;

        if (op == 0 || allocs.empty()) {
            // Reserve a random free range
            const std::size_t len = 1 + (rng() % 4);
            const std::size_t start = rng() % (kApertureGranules - len + 1);
            bool free = true;
            for (std::size_t g = start; g < start + len; ++g) {
                if (ref_va[g].reserved) {
                    free = false;
                    break;
                }
            }
            const GuestVirtAddr addr{cfg.rebased_guest_base.value() + start * kGranule};
            auto res = va->reserve(VaReserveParams{ByteSize{len * kGranule}, addr, 0});
            EXPECT_EQ(res.has_value(), free);
            if (res.has_value()) {
                for (std::size_t g = start; g < start + len; ++g) {
                    ref_va[g].reserved = true;
                    ref_va[g].mapped = false;
                    ref_va[g].access = PageAccess::NoAccess;
                }
                allocs.push_back(ActiveAlloc{*res, start, len});
            }
        } else if (op == 1) {
            // Map a subrange of an existing allocation
            const auto& alloc = allocs[rng() % allocs.size()];
            const std::size_t off_g = rng() % alloc.granule_count;
            const std::size_t len_g = 1 + (rng() % (alloc.granule_count - off_g));
            const std::size_t b_idx = rng() % kBackingCount;
            const std::size_t b_off_g = rng() % (kBackingGranules - len_g + 1);
            const PageAccess access = PageAccess::ReadWrite;

            bool all_unmapped = true;
            for (std::size_t i = 0; i < len_g; ++i) {
                if (ref_va[alloc.start_granule + off_g + i].mapped) {
                    all_unmapped = false;
                    break;
                }
            }

            auto res = va->map_physical(
                alloc.handle,
                ByteSize{off_g * kGranule},
                ByteSize{len_g * kGranule},
                backings[b_idx],
                ByteSize{b_off_g * kGranule},
                access);
            EXPECT_EQ(res.has_value(), all_unmapped);

            if (res.has_value()) {
                for (std::size_t i = 0; i < len_g; ++i) {
                    auto& rg = ref_va[alloc.start_granule + off_g + i];
                    rg.mapped = true;
                    rg.access = access;
                    rg.backing_idx = b_idx;
                    rg.backing_granule = b_off_g + i;
                }
            }
        } else if (op == 2) {
            // Write to a ReadWrite mapped granule, or unmap a subrange
            const auto& alloc = allocs[rng() % allocs.size()];
            const std::size_t off_g = rng() % alloc.granule_count;
            const std::size_t g = alloc.start_granule + off_g;
            if (ref_va[g].mapped && ref_va[g].access == PageAccess::ReadWrite) {
                const GuestVirtAddr addr{cfg.rebased_guest_base.value() + g * kGranule};
                auto tx = va->translate(addr, ByteSize{kGranule}, PageAccess::ReadWrite);
                ASSERT_TRUE(tx.has_value());
                const auto val = static_cast<std::uint8_t>((step + 1) & 0xFF);
                tx->as_byte_ptr()[0] = static_cast<std::byte>(val);
                ref_backing[ref_va[g].backing_idx][ref_va[g].backing_granule] = val;
            } else if (ref_va[g].mapped) {
                ASSERT_TRUE(va->unmap_range(
                                  alloc.handle,
                                  ByteSize{off_g * kGranule},
                                  ByteSize{kGranule})
                                .has_value());
                ref_va[g].mapped = false;
                ref_va[g].access = PageAccess::NoAccess;
            }
        } else if (op == 3) {
            // Protect a mapped granule
            const auto& alloc = allocs[rng() % allocs.size()];
            const std::size_t off_g = rng() % alloc.granule_count;
            const std::size_t g = alloc.start_granule + off_g;
            if (ref_va[g].mapped) {
                const PageAccess next_acc = (rng() % 2 == 0) ? PageAccess::ReadOnly : PageAccess::ReadWrite;
                ASSERT_TRUE(va->protect_range(
                                  alloc.handle,
                                  ByteSize{off_g * kGranule},
                                  ByteSize{kGranule},
                                  next_acc)
                                .has_value());
                ref_va[g].access = next_acc;
            }
        } else {
            // Release a random allocation
            const std::size_t idx = rng() % allocs.size();
            const ActiveAlloc alloc = allocs[idx];
            ASSERT_TRUE(va->release(alloc.handle).has_value());
            for (std::size_t g = alloc.start_granule; g < alloc.start_granule + alloc.granule_count; ++g) {
                ref_va[g] = RefGranule{};
            }
            allocs.erase(allocs.begin() + static_cast<std::ptrdiff_t>(idx));
        }

        // Cross-check every granule against the reference model every 25 steps
        if (step % 25 == 0) {
            for (std::size_t g = 0; g < kApertureGranules; ++g) {
                const GuestVirtAddr addr{cfg.rebased_guest_base.value() + g * kGranule};
                auto seg = va->lookup(addr);
                ASSERT_TRUE(seg.has_value());
                if (!ref_va[g].reserved) {
                    EXPECT_EQ(seg->state, VaSegmentState::Free);
                } else if (!ref_va[g].mapped) {
                    EXPECT_EQ(seg->state, VaSegmentState::ReservedUnmapped);
                } else {
                    EXPECT_EQ(seg->state, VaSegmentState::Mapped);
                    EXPECT_EQ(seg->access, ref_va[g].access);
                    auto tx = va->translate(addr, ByteSize{kGranule}, PageAccess::ReadOnly);
                    ASSERT_TRUE(tx.has_value());
                    const std::uint8_t actual = static_cast<std::uint8_t>(tx->as_byte_ptr()[0]);
                    EXPECT_EQ(actual, ref_backing[ref_va[g].backing_idx][ref_va[g].backing_granule]);
                }
            }
        }
    }

    for (const auto& alloc : allocs) {
        ASSERT_TRUE(va->release(alloc.handle).has_value());
    }
    for (const auto id : backings) {
        ASSERT_TRUE(phys.release(id).has_value());
    }
    EXPECT_EQ(budget.snapshot().committed_physical_backing_bytes, 0ULL);
    EXPECT_EQ(budget.snapshot().aliased_mapping_bytes, 0ULL);
}

}  // namespace
