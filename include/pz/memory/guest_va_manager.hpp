// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace pz::memory {

enum class AddressingMode : std::uint8_t {
    DirectIdentity = 0,
    ApertureRebased = 1,
};

struct VaHandle {
    std::uint64_t id{0};
    std::uint64_t generation{0};

    [[nodiscard]] constexpr bool is_valid() const noexcept { return generation != 0; }
    [[nodiscard]] constexpr auto operator<=>(const VaHandle&) const noexcept = default;
};

enum class VaSegmentState : std::uint8_t {
    Free = 0,
    ReservedUnmapped = 1,
    Mapped = 2,
    Poisoned = 3,
};

struct VaSegmentInfo {
    core::GuestVirtAddr guest_base{0};
    core::HostVirtAddr host_base{0};
    core::ByteSize size{0};
    VaSegmentState state{VaSegmentState::Free};
    platform::vm::PageAccess access{platform::vm::PageAccess::NoAccess};
    PhysicalAllocationId backing_id{};
    core::ByteSize backing_offset{0};
    VaHandle owning_allocation{};
};

struct GuestVaConfig {
    core::ByteSize aperture_size{binary_mib(256)};
    core::GuestVirtAddr rebased_guest_base{binary_gib(4).value()};
    AddressingMode mode{AddressingMode::ApertureRebased};
    std::uint32_t partition_count{16};
};

struct VaReserveParams {
    core::ByteSize size{0};
    core::GuestVirtAddr fixed_guest_address{0};
    std::uint64_t alignment{0};
};

class GuestVaManager;

class VaPinGuard {
public:
    VaPinGuard() noexcept = default;
    ~VaPinGuard() noexcept;

    VaPinGuard(VaPinGuard&& other) noexcept;
    VaPinGuard& operator=(VaPinGuard&& other) noexcept;

    VaPinGuard(const VaPinGuard&) = delete;
    VaPinGuard& operator=(const VaPinGuard&) = delete;

    [[nodiscard]] bool valid() const noexcept { return mgr_ != nullptr && handle_.is_valid(); }
    [[nodiscard]] VaHandle handle() const noexcept { return handle_; }
    void release() noexcept;

private:
    friend class GuestVaManager;
    VaPinGuard(GuestVaManager* mgr, VaHandle handle) noexcept : mgr_(mgr), handle_(handle) {}

    GuestVaManager* mgr_{nullptr};
    VaHandle handle_{};
};

class GuestVaManager {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<GuestVaManager>> create(
        const GuestVaConfig& config,
        MemoryBudgetTracker& budget,
        PhysicalMemoryManager& physical_mgr,
        std::shared_ptr<IOsMemoryProvider> os_provider = nullptr) noexcept;

    ~GuestVaManager() noexcept;

    GuestVaManager(const GuestVaManager&) = delete;
    GuestVaManager& operator=(const GuestVaManager&) = delete;

    [[nodiscard]] AddressingMode addressing_mode() const noexcept { return mode_; }
    [[nodiscard]] core::GuestVirtAddr guest_aperture_base() const noexcept {
        return guest_aperture_base_;
    }
    [[nodiscard]] core::HostVirtAddr host_aperture_base() const noexcept {
        return host_aperture_base_;
    }
    [[nodiscard]] core::ByteSize aperture_size() const noexcept { return aperture_size_; }

    [[nodiscard]] core::Result<VaHandle> reserve(const VaReserveParams& params) noexcept;
    [[nodiscard]] core::Status release(VaHandle handle) noexcept;

    [[nodiscard]] core::Status map_physical(
        VaHandle handle,
        core::ByteSize allocation_offset,
        core::ByteSize size,
        PhysicalAllocationId backing_id,
        core::ByteSize backing_offset,
        platform::vm::PageAccess access) noexcept;

    [[nodiscard]] core::Status unmap_range(
        VaHandle handle,
        core::ByteSize allocation_offset,
        core::ByteSize size) noexcept;

    [[nodiscard]] core::Status protect_range(
        VaHandle handle,
        core::ByteSize allocation_offset,
        core::ByteSize size,
        platform::vm::PageAccess new_access) noexcept;

    [[nodiscard]] core::Result<VaHandle> split_allocation(
        VaHandle handle,
        core::ByteSize split_offset) noexcept;

    [[nodiscard]] core::Result<VaHandle> merge_allocations(
        VaHandle left_handle,
        VaHandle right_handle) noexcept;

    [[nodiscard]] core::Result<VaSegmentInfo> lookup(
        core::GuestVirtAddr guest_addr) const noexcept;
    [[nodiscard]] core::Result<VaSegmentInfo> query_allocation(VaHandle handle) const noexcept;

    [[nodiscard]] core::Result<core::HostVirtAddr> translate(
        core::GuestVirtAddr guest_addr,
        core::ByteSize size,
        platform::vm::PageAccess required_access) const noexcept;

    [[nodiscard]] core::Result<VaPinGuard> pin_allocation(VaHandle handle) noexcept;
    [[nodiscard]] core::Result<std::uint32_t> pin_count(VaHandle handle) const noexcept;

    [[nodiscard]] LockContentionSnapshot contention_stats() const noexcept;

private:
    friend class VaPinGuard;

    void unpin_allocation(VaHandle handle) noexcept;
    struct VaSegment {
        std::uint64_t guest_base{0};
        std::uint64_t size{0};
        VaSegmentState state{VaSegmentState::Free};
        platform::vm::PageAccess access{platform::vm::PageAccess::NoAccess};
        PhysicalAllocationId backing_id{};
        std::uint64_t backing_offset{0};
        VaHandle owning_allocation{};
    };

    struct PlaceholderSpan {
        std::uint64_t host_base{0};
        std::uint64_t size{0};
        bool mapped{false};
        PhysicalAllocationId backing_id{};
        std::uint64_t backing_offset{0};
        std::uint64_t view_token{0};
        platform::vm::PageAccess initial_access{platform::vm::PageAccess::NoAccess};
    };

    struct AllocationRecord {
        std::uint64_t generation{0};
        std::uint64_t guest_base{0};
        std::uint64_t size{0};
        std::uint32_t end_partition{0};
        std::uint32_t pin_count{0};
        bool alive{false};
        bool poisoned{false};
    };

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

    struct alignas(64) Partition {
        mutable ContentionSharedMutex mutex{};
        std::uint64_t guest_base{0};
        std::uint64_t host_base{0};
        std::uint64_t size{0};
        std::vector<VaSegment> segments{};
        std::vector<PlaceholderSpan> placeholders{};
        std::vector<AllocationRecord> allocs{};
        std::vector<std::uint32_t> free_slots{};
    };

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    GuestVaManager(
        AddressingMode mode,
        core::GuestVirtAddr guest_base,
        core::HostVirtAddr host_base,
        core::ByteSize aperture_size,
        MemoryBudgetTracker& budget,
        PhysicalMemoryManager& physical_mgr,
        std::shared_ptr<IOsMemoryProvider> os_provider) noexcept;

    [[nodiscard]] std::uint64_t guest_to_host_u64(std::uint64_t guest_addr) const noexcept {
        return host_aperture_base_.value() + (guest_addr - guest_aperture_base_.value());
    }

    [[nodiscard]] std::uint32_t partition_index_for_guest(
        std::uint64_t guest_addr) const noexcept;

    [[nodiscard]] static VaHandle make_handle(
        std::uint32_t home_partition,
        std::uint32_t slot,
        std::uint64_t generation) noexcept {
        return VaHandle{
            .id = (static_cast<std::uint64_t>(home_partition) << 48u) |
                  static_cast<std::uint64_t>(slot),
            .generation = generation,
        };
    }

    [[nodiscard]] static std::uint32_t handle_home_partition(VaHandle h) noexcept {
        return static_cast<std::uint32_t>(h.id >> 48u);
    }

    [[nodiscard]] static std::uint32_t handle_slot(VaHandle h) noexcept {
        return static_cast<std::uint32_t>(h.id & 0x0000'FFFF'FFFF'FFFFULL);
    }

    [[nodiscard]] core::Result<VaHandle> allocate_handle_slot(
        Partition& home,
        std::uint32_t home_idx,
        std::uint64_t guest_base,
        std::uint64_t size,
        std::uint32_t end_partition) noexcept;

    void retire_handle_slot(Partition& home, std::uint32_t slot) noexcept;

    [[nodiscard]] core::Status isolate_free_placeholder(
        Partition& part,
        std::uint64_t target_host,
        std::uint64_t target_size,
        std::size_t& out_idx,
        bool& out_did_split,
        std::uint64_t& out_orig_base,
        std::uint64_t& out_orig_size) noexcept;

    [[nodiscard]] core::Status coalesce_free_placeholders_around(
        Partition& part,
        std::size_t idx) noexcept;

    void poison_allocation_unlocked(
        std::uint32_t p_home,
        std::uint32_t slot,
        VaHandle handle) noexcept;

    struct UnmapSlice {
        std::uint32_t partition{0};
        std::uint64_t guest_start{0};
        std::uint64_t guest_end{0};
    };

    [[nodiscard]] core::Status unmap_slices_transactional_unlocked(
        const std::vector<UnmapSlice>& slices,
        std::uint32_t p_home,
        std::uint32_t slot,
        VaHandle owner_handle) noexcept;

    static void replace_segments_in_range(
        std::vector<VaSegment>& segments,
        std::uint64_t range_start,
        std::uint64_t range_end,
        const VaSegment& replacement);

    [[nodiscard]] static bool range_is_all_state(
        const std::vector<VaSegment>& segments,
        std::uint64_t range_start,
        std::uint64_t range_end,
        VaSegmentState expected_state,
        VaHandle required_owner,
        bool check_owner) noexcept;

    AddressingMode mode_{AddressingMode::ApertureRebased};
    core::GuestVirtAddr guest_aperture_base_{0};
    core::HostVirtAddr host_aperture_base_{0};
    core::ByteSize aperture_size_{0};
    MemoryBudgetTracker& budget_;
    PhysicalMemoryManager& physical_mgr_;
    std::shared_ptr<IOsMemoryProvider> os_provider_;
    std::vector<std::unique_ptr<Partition>> partitions_{};
    std::atomic<std::uint64_t> reserve_cursor_{0};
};

}  // namespace pz::memory
