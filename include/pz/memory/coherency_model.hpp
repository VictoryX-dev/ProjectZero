// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <compare>
#include <cstdint>
#include <functional>
#include <span>
#include <unordered_map>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/memory/retirement_manager.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace pz::memory {

enum class ResourceOwnership : std::uint8_t {
    Unowned = 0,
    CpuExclusive = 1,
    GpuExclusive = 2,
    SharedExplicit = 3,
};

enum class VisibilityDomain : std::uint8_t {
    None     = 0,
    Cpu      = 1u << 0,
    Graphics = 1u << 1,
    Compute  = 1u << 2,
    Copy     = 1u << 3,
};

struct DirtyRange {
    std::uint64_t offset{0};
    std::uint64_t size{0};

    [[nodiscard]] constexpr auto operator<=>(const DirtyRange&) const noexcept = default;
};

enum class TransferDirection : std::uint8_t {
    CpuToGpu = 0,
    GpuToCpu = 1,
};

struct PendingTransfer {
    std::uint64_t transfer_id{0};
    TransferDirection direction{TransferDirection::CpuToGpu};
    std::uint64_t offset{0};
    std::uint64_t size{0};
    std::uint64_t source_version{0};
    FenceDependency completion_fence{};
};

struct CoherencyResourceState {
    PhysicalAllocationId backing_id{};
    core::ByteSize total_size{0};
    std::uint64_t cpu_version{1};
    std::uint64_t gpu_version{0};
    std::vector<DirtyRange> cpu_dirty_ranges{};
    std::vector<DirtyRange> gpu_dirty_ranges{};
    std::vector<PendingTransfer> pending_transfers{};
    platform::vm::PageAccess cpu_permissions{platform::vm::PageAccess::ReadWrite};
    bool gpu_writable{false};
    ResourceOwnership ownership{ResourceOwnership::CpuExclusive};
    std::uint8_t visibility_mask{static_cast<std::uint8_t>(VisibilityDomain::Cpu)};
    std::vector<FenceDependency> active_dependencies{};
};

struct HostWriteTrackingReport {
    bool private_write_watch_supported{false};
    bool section_view_write_watch_supported{false};
    std::uint32_t section_write_watch_os_error{0};
    bool veh_section_write_trap_verified{false};
};

[[nodiscard]] core::Result<HostWriteTrackingReport> probe_host_write_tracking_capabilities() noexcept;

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class CoherencyTracker {
public:
    explicit CoherencyTracker(RetirementManager& retirement);

    CoherencyTracker(const CoherencyTracker&) = delete;
    CoherencyTracker& operator=(const CoherencyTracker&) = delete;

    [[nodiscard]] core::Status register_resource(
        PhysicalAllocationId backing_id,
        core::ByteSize size,
        platform::vm::PageAccess cpu_permissions = platform::vm::PageAccess::ReadWrite,
        bool gpu_writable = true);

    [[nodiscard]] core::Status unregister_resource(PhysicalAllocationId backing_id) noexcept;

    [[nodiscard]] core::Status transition_ownership(
        PhysicalAllocationId backing_id,
        ResourceOwnership new_ownership,
        platform::vm::PageAccess new_cpu_permissions,
        bool new_gpu_writable) noexcept;

    [[nodiscard]] core::Status record_cpu_write(
        PhysicalAllocationId backing_id,
        core::ByteSize offset,
        core::ByteSize size);

    [[nodiscard]] core::Result<std::uint64_t> schedule_cpu_to_gpu_upload(
        PhysicalAllocationId backing_id,
        core::ByteSize offset,
        core::ByteSize size,
        FenceDependency completion_fence);

    [[nodiscard]] core::Result<std::uint64_t> schedule_gpu_to_cpu_readback(
        PhysicalAllocationId backing_id,
        core::ByteSize offset,
        core::ByteSize size,
        FenceDependency completion_fence);

    [[nodiscard]] core::Status complete_transfer(
        PhysicalAllocationId backing_id,
        std::uint64_t transfer_id,
        VisibilityDomain target_visibility = VisibilityDomain::Graphics) noexcept;

    [[nodiscard]] core::Status validate_gpu_read(
        PhysicalAllocationId backing_id,
        core::ByteSize offset,
        core::ByteSize size,
        VisibilityDomain queue_domain) const noexcept;

    [[nodiscard]] core::Status record_gpu_write(
        PhysicalAllocationId backing_id,
        core::ByteSize offset,
        core::ByteSize size,
        VisibilityDomain queue_domain,
        FenceDependency write_fence);

    [[nodiscard]] core::Status validate_cpu_read(
        PhysicalAllocationId backing_id,
        core::ByteSize offset,
        core::ByteSize size) const noexcept;

    [[nodiscard]] core::Result<RetireHandle> retire_resource(
        PhysicalAllocationId backing_id,
        std::span<const FenceDependency> extra_dependencies,
        std::move_only_function<void()> reclaim_fn);

    [[nodiscard]] core::Result<CoherencyResourceState> snapshot(
        PhysicalAllocationId backing_id) const;

    [[nodiscard]] LockContentionSnapshot contention_stats() const noexcept;

private:
    struct alignas(64) Shard {
        mutable ContentionMutex mutex{};
        std::unordered_map<std::uint64_t, CoherencyResourceState> resources{};
    };

    static constexpr std::size_t kShardCount = 16;

    [[nodiscard]] Shard& shard_for(PhysicalAllocationId id) noexcept {
        return shards_[id.value() % kShardCount];
    }

    [[nodiscard]] const Shard& shard_for(PhysicalAllocationId id) const noexcept {
        return shards_[id.value() % kShardCount];
    }

    RetirementManager& retirement_;
    std::atomic<std::uint64_t> next_transfer_id_{1};
    std::array<Shard, kShardCount> shards_{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace pz::memory
