// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>

#include "pz/core/error.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/kernel/timer_and_timeline.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::graphics {

enum class ResidencyPriority : std::uint8_t {
    Low = 0,
    Normal = 1,
    High = 2,
    CriticalPinned = 3,
};

enum class ResidencyState : std::uint8_t {
    Resident = 0,
    Evicted = 1,
};

struct GpuResidencyConfig {
    // 0 = auto-configure to 85% of DXGI local VRAM budget.
    // Set an explicit cap (e.g., 128 MiB - 512 MiB) to enforce Series S/X pressure paging.
    std::uint64_t soft_residency_budget_bytes{0};
};

struct GpuResidencyMetrics {
    std::uint64_t soft_budget_bytes{0};
    std::uint64_t resident_heap_bytes{0};
    std::uint64_t evicted_heap_bytes{0};
    std::uint32_t resident_heap_count{0};
    std::uint32_t evicted_heap_count{0};
    std::uint64_t eviction_count{0};
    std::uint64_t bytes_evicted{0};
    std::uint64_t evict_time_ns{0};
    std::uint64_t make_resident_count{0};
    std::uint64_t bytes_made_resident{0};
    std::uint64_t make_resident_time_ns{0};
    std::uint64_t in_flight_eviction_skips{0};
    memory::LockContentionSnapshot contention{};
};

struct ResidencyFrameDeltas {
    std::uint64_t make_resident_ns{0};
    std::uint64_t evict_ns{0};
    std::uint32_t make_resident_ops{0};
    std::uint32_t evict_ops{0};
    std::uint64_t resident_heap_bytes{0};
    std::uint64_t evicted_heap_bytes{0};
};

// Priority-aware, fence-safe LRU GPU heap residency manager (ADR-033, Lock Level 0.71).
// NEVER evicts a heap while completed_epoch(q) < last_queue_epoch[q] on ANY of Direct/Compute/Copy,
// while CriticalPinned, or while referenced in the current frame.
class GpuResidencyManager {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<GpuResidencyManager>> create(
        D3d12DeviceContext& device,
        GpuMemoryManager& gpu_memory,
        memory::ITimelineProvider& timelines,
        std::array<memory::CompletionDomainId, 3> queue_domains,
        const GpuResidencyConfig& config = {}) noexcept;

    [[nodiscard]] static core::Result<std::unique_ptr<GpuResidencyManager>> create(
        D3d12DeviceContext& device,
        GpuMemoryManager& gpu_memory,
        const kernel::MultiDomainTimelineHost& timelines,
        const GpuResidencyConfig& config = {}) noexcept;

    ~GpuResidencyManager() noexcept;

    GpuResidencyManager(const GpuResidencyManager&) = delete;
    GpuResidencyManager& operator=(const GpuResidencyManager&) = delete;

    [[nodiscard]] core::Status register_heap(
        GpuHeapId heap_id,
        std::uint64_t size_bytes,
        ResidencyPriority priority = ResidencyPriority::Normal) noexcept;

    void unregister_heap(GpuHeapId heap_id) noexcept;

    [[nodiscard]] core::Status set_heap_priority(
        GpuHeapId heap_id,
        ResidencyPriority priority) noexcept;

    void touch_heap(GpuHeapId heap_id, std::uint64_t frame_index) noexcept;

    void record_queue_submission(
        std::span<const GpuHeapId> referenced_heaps,
        GpuQueueType queue,
        std::uint64_t signaled_epoch) noexcept;

    // Ensures all required_heaps are Resident via MakeResident (outside locks) and trims
    // lowest-priority LRU idle heaps if resident_heap_bytes exceeds soft_residency_budget_bytes.
    [[nodiscard]] core::Status ensure_resident(
        std::span<const GpuHeapId> required_heaps,
        std::uint64_t frame_index) noexcept;

    // Evicts lowest-priority oldest-LRU Resident heaps that are NOT CriticalPinned, NOT touched
    // in frame_index, and strictly idle across all 3 GPU queues. Returns number of heaps evicted.
    [[nodiscard]] core::Result<std::uint32_t> trim_to_budget(
        std::uint64_t frame_index) noexcept;

    [[nodiscard]] core::Result<ResidencyState> query_heap_state(
        GpuHeapId heap_id) const noexcept;

    void set_soft_budget_bytes(std::uint64_t budget_bytes) noexcept;
    [[nodiscard]] std::uint64_t soft_budget_bytes() const noexcept;

    [[nodiscard]] GpuResidencyMetrics metrics() const noexcept;
    [[nodiscard]] ResidencyFrameDeltas consume_frame_deltas() noexcept;
    [[nodiscard]] ResidencyOverheadBreakdown residency_overhead_breakdown() const noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit GpuResidencyManager(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
