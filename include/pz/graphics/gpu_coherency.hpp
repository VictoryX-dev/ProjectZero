// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::graphics {

class ICommandRecorder;

struct CoherentResourceDesc {
    core::ByteSize size{0};
    GpuResourceCoherencyClass coherency_class{
        GpuResourceCoherencyClass::ExplicitStagedUploadReadback};
    bool allow_gpu_uav{false};
    bool use_placed_suballocation{true};
    // Optional primary CPU mapping (e.g., MapViewOfFile3 view) for SmallBufferShadowDiff
    // or ScopedEpochPageTrap.
    void* external_cpu_view{nullptr};
    // Optional page-trap tile size for ScopedEpochPageTrap (default 4 KiB; supports 4 KiB / 64 KiB).
    std::uint64_t page_trap_tile_size{4096};
    memory::PhysicalAllocationId backing_id{};
    std::string_view debug_name{};
};

struct CoherentResourceStats {
    GpuResourceId resource_id{};
    GpuResourceCoherencyClass coherency_class{
        GpuResourceCoherencyClass::ExplicitStagedUploadReadback};
    std::uint64_t size_bytes{0};
    std::uint64_t cpu_version{0};
    std::uint64_t gpu_version{0};
    std::array<std::uint64_t, 3> queue_visible_version{0, 0, 0};
    std::uint64_t pending_upload_count{0};
    std::uint64_t pending_readback_count{0};
    std::uint64_t dirty_range_count{0};
    std::uint64_t virtual_protect_calls{0};
    std::uint64_t page_trap_faults{0};
    std::uint64_t upload_bytes_copied{0};
    std::uint64_t readback_bytes_copied{0};
    std::uint64_t shadow_diff_scans{0};
    bool avx2_diff_used{false};
    bool gpu_dirty{false};
    bool immutable_sealed{false};
};

struct CoherencyPrepareResult {
    std::uint64_t upload_bytes_copied{0};
    std::uint64_t dirty_ranges_uploaded{0};
    std::uint64_t upload_slice_token{0};
    bool upload_recorded{false};
};

struct CoherencyFrameDeltas {
    std::uint64_t virtual_protect_calls{0};
    std::uint64_t page_trap_faults{0};
    std::uint64_t shadow_diff_scan_ns{0};
    std::uint64_t shadow_diff_scans{0};
    std::uint64_t uploaded_bytes{0};
    std::uint64_t readback_bytes{0};
};

class GpuCoherencyManager {
public:
    GpuCoherencyManager(
        D3d12DeviceContext& device,
        GpuMemoryManager& gpu_memory,
        memory::ITimelineProvider& timelines) noexcept;
    ~GpuCoherencyManager() noexcept;

    GpuCoherencyManager(const GpuCoherencyManager&) = delete;
    GpuCoherencyManager& operator=(const GpuCoherencyManager&) = delete;

    // Registers a coherent GPU resource. Deterministically rejects
    // GpuResourceCoherencyClass::UnsynchronizedConcurrentCpuGpuAliased with UnsupportedFeature.
    [[nodiscard]] core::Result<GpuResourceId> register_resource(
        const CoherentResourceDesc& desc) noexcept;

    // Registers an additional CPU alias view (e.g., second MapViewOfFile3 mapping of the same
    // PhysicalAllocationId) for SmallBufferShadowDiff or ScopedEpochPageTrap.
    [[nodiscard]] core::Status register_cpu_alias_view(
        GpuResourceId id,
        void* view_ptr,
        core::ByteSize view_size) noexcept;

    // Returns the direct CPU writable pointer for PrivateWriteWatchCoherent,
    // SmallBufferShadowDiff, ScopedEpochPageTrap, or DirectGpuUploadHeap (nullptr otherwise).
    [[nodiscard]] core::Result<std::byte*> cpu_writable_ptr(GpuResourceId id) const noexcept;

    // Explicit CPU write serialized under the resource's Level 0.4 coherency lock.
    [[nodiscard]] core::Status write_cpu_range(
        GpuResourceId id,
        std::uint64_t offset,
        std::span<const std::byte> data) noexcept;

    // Arms read-only page-trap protection for a ScopedEpochPageTrap resource (no-op for other classes).
    [[nodiscard]] core::Status arm_page_trap_epoch(GpuResourceId id) noexcept;

    // Harvests dirty ranges according to the resource's coherency class, snapshots them into
    // immutable UPLOAD ring slices (preventing corruption from subsequent CPU writes during
    // pending GPU transfers), and records copy + transition barriers via ICommandRecorder.
    [[nodiscard]] core::Result<CoherencyPrepareResult> prepare_gpu_access(
        GpuResourceId id,
        ICommandRecorder& recorder,
        GpuQueueType target_queue,
        memory::FenceDependency completion_fence,
        GpuResourceState target_state = GpuResourceState::AllShaderResource,
        bool rearm_page_trap_after_sync = true) noexcept;

    // Direct ID3D12GraphicsCommandList* overload performing identical snapshot & copy recording.
    [[nodiscard]] core::Result<CoherencyPrepareResult> prepare_gpu_access_direct(
        GpuResourceId id,
        ID3D12GraphicsCommandList* cmd_list,
        GpuQueueType target_queue,
        memory::FenceDependency completion_fence,
        GpuResourceState target_state = GpuResourceState::AllShaderResource,
        bool rearm_page_trap_after_sync = true) noexcept;

    // Records a GPU UAV/render write to the resource, marking CPU view stale until readback completes.
    [[nodiscard]] core::Status record_gpu_write(
        GpuResourceId id,
        GpuQueueType writer_queue,
        memory::FenceDependency write_fence,
        GpuResourceState state_after_write = GpuResourceState::UnorderedAccess) noexcept;

    // Schedules an explicit GPU -> CPU readback copy into a fence-tracked READBACK buffer.
    [[nodiscard]] core::Status schedule_cpu_readback(
        GpuResourceId id,
        std::uint64_t offset,
        std::uint64_t size,
        ICommandRecorder& recorder,
        GpuQueueType queue,
        memory::FenceDependency readback_fence) noexcept;

    [[nodiscard]] core::Status schedule_cpu_readback_direct(
        GpuResourceId id,
        std::uint64_t offset,
        std::uint64_t size,
        ID3D12GraphicsCommandList* cmd_list,
        GpuQueueType queue,
        memory::FenceDependency readback_fence) noexcept;

    // Reads CPU-visible bytes, gating strictly on completed GPU readback fence when GPU-dirty.
    [[nodiscard]] core::Status read_cpu_range(
        GpuResourceId id,
        std::uint64_t offset,
        std::span<std::byte> out_dst) noexcept;

    [[nodiscard]] core::Status retire_coherent_resource(
        GpuResourceId id,
        std::span<const memory::FenceDependency> deps = {}) noexcept;

    [[nodiscard]] core::Result<CoherentResourceStats> query_stats(
        GpuResourceId id) const noexcept;

    [[nodiscard]] core::Result<GpuResourceInfo> query_gpu_resource(
        GpuResourceId id) const noexcept;

    [[nodiscard]] memory::LockContentionSnapshot contention_stats() const noexcept;

    // Returns cumulative or per-frame delta counters across all registered coherent resources
    // (virtual_protect_calls, page_trap_faults, shadow_diff_scan_ns, uploaded_bytes, etc.).
    [[nodiscard]] CoherencyFrameDeltas consume_frame_deltas() noexcept;
    [[nodiscard]] CoherencyFrameDeltas total_counters() const noexcept;

    void shutdown() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
