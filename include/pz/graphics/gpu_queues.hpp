// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>

#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/kernel/timer_and_timeline.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::graphics {

struct GpuQueueMetrics {
    std::uint64_t total_submissions{0};
    std::uint64_t total_command_lists_submitted{0};
    std::uint64_t total_gpu_waits_inserted{0};
    std::uint64_t total_cpu_waits{0};
    std::uint64_t last_submitted_epoch{0};
    std::uint64_t last_completed_epoch{0};
    memory::LockContentionSnapshot contention{};
};

class GpuQueueContext {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<GpuQueueContext>> create(
        D3d12DeviceContext& device,
        kernel::MultiDomainTimelineHost& timelines,
        GpuQueueType queue_type) noexcept;

    ~GpuQueueContext() noexcept;

    GpuQueueContext(const GpuQueueContext&) = delete;
    GpuQueueContext& operator=(const GpuQueueContext&) = delete;

    // Atomically executes command lists and signals the queue's monotonic timeline fence
    // under the queue's Level 0.6 submission lock (ordered Direct < Compute < Copy).
    [[nodiscard]] core::Result<std::uint64_t> submit_command_lists(
        std::span<ID3D12CommandList* const> lists) noexcept;

    [[nodiscard]] core::Result<CommandSubmissionTicket> submit_ticket(
        std::span<ID3D12CommandList* const> lists) noexcept;

    // Explicitly signals a new monotonic epoch (useful for idle/barrier synchronization).
    [[nodiscard]] core::Result<std::uint64_t> signal_epoch() noexcept;

    // Inserts a GPU-side queue Wait on producer_queue's fence without stalling the CPU.
    [[nodiscard]] core::Status insert_gpu_wait(
        const GpuQueueContext& producer_queue,
        std::uint64_t producer_epoch) noexcept;

    // Convenience alias matching ADR-034 cross-queue sync notation.
    [[nodiscard]] core::Status wait_for_queue(
        const GpuQueueContext& producer_queue,
        std::uint64_t producer_epoch) noexcept {
        return insert_gpu_wait(producer_queue, producer_epoch);
    }

    // Polls ID3D12Fence::GetCompletedValue(), explicitly guarding UINT64_MAX device removal
    // (ADR-023) so MultiDomainTimelineHost / RetirementManager NEVER advance to UINT64_MAX.
    [[nodiscard]] core::Result<std::uint64_t> poll_completed_epoch() noexcept;

    // Blocks CPU thread using a pooled Win32 event + SetEventOnCompletion (zero spin loops).
    [[nodiscard]] core::Status wait_for_epoch_cpu(
        std::uint64_t target_epoch,
        std::optional<core::Duration> timeout = std::nullopt) noexcept;

    [[nodiscard]] core::Status wait_for_idle_cpu(
        std::optional<core::Duration> timeout = std::nullopt) noexcept;

    [[nodiscard]] GpuQueueType queue_type() const noexcept;
    [[nodiscard]] memory::CompletionDomainId domain_id() const noexcept;
    [[nodiscard]] std::uint64_t last_submitted_epoch() const noexcept;
    [[nodiscard]] std::uint64_t last_completed_epoch() const noexcept;
    [[nodiscard]] GpuQueueMetrics metrics() const noexcept;

    [[nodiscard]] ID3D12CommandQueue* native_queue() const noexcept;
    [[nodiscard]] ID3D12Fence* native_fence() const noexcept;

    void shutdown() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit GpuQueueContext(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

class GpuTimestampProfiler {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<GpuTimestampProfiler>> create(
        D3d12DeviceContext& device,
        const GpuQueueContext& queue,
        std::uint32_t max_queries = 256) noexcept;

    ~GpuTimestampProfiler() noexcept;

    GpuTimestampProfiler(const GpuTimestampProfiler&) = delete;
    GpuTimestampProfiler& operator=(const GpuTimestampProfiler&) = delete;

    [[nodiscard]] core::Status write_timestamp(
        ID3D12GraphicsCommandList* cmd_list,
        std::uint32_t query_index) noexcept;

    [[nodiscard]] core::Status resolve_queries(
        ID3D12GraphicsCommandList* cmd_list,
        std::uint32_t first_query,
        std::uint32_t query_count) noexcept;

    // Must be called after the GPU fence resolving the queries has completed.
    [[nodiscard]] core::Result<double> read_elapsed_ns(
        std::uint32_t start_query,
        std::uint32_t end_query) const noexcept;

    [[nodiscard]] std::uint64_t timestamp_frequency_hz() const noexcept;
    [[nodiscard]] std::uint32_t max_queries() const noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit GpuTimestampProfiler(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
