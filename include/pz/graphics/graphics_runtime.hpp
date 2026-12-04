// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>

#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/frame_telemetry.hpp"
#include "pz/graphics/gpu_coherency.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/gpu_queues.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/kernel/timer_and_timeline.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::graphics {

struct GraphicsRuntimeConfig {
    D3d12DeviceConfig device{};
    GpuMemoryConfig memory{};
    DescriptorSystemConfig descriptors{};
    memory::MemoryBudgetConfig budget{};
    FrameTelemetryConfig telemetry{};
    bool enable_experimental_command_ir{false};
};

class GraphicsRuntime {
public:
    // Creates a standalone GraphicsRuntime (owning its own MultiDomainTimelineHost,
    // RetirementManager, and MemoryBudgetTracker) OR integrates with externally owned
    // M2/M4 instances when provided.
    [[nodiscard]] static core::Result<std::unique_ptr<GraphicsRuntime>> create(
        const GraphicsRuntimeConfig& config = {},
        std::shared_ptr<kernel::MultiDomainTimelineHost> shared_timelines = nullptr,
        memory::RetirementManager* external_retirement = nullptr,
        memory::MemoryBudgetTracker* external_budget = nullptr) noexcept;

    ~GraphicsRuntime() noexcept;

    GraphicsRuntime(const GraphicsRuntime&) = delete;
    GraphicsRuntime& operator=(const GraphicsRuntime&) = delete;

    [[nodiscard]] D3d12DeviceContext& device() noexcept;
    [[nodiscard]] const D3d12DeviceContext& device() const noexcept;

    [[nodiscard]] kernel::MultiDomainTimelineHost& timelines() noexcept;
    [[nodiscard]] const kernel::MultiDomainTimelineHost& timelines() const noexcept;

    [[nodiscard]] memory::RetirementManager& retirement() noexcept;
    [[nodiscard]] memory::MemoryBudgetTracker& budget() noexcept;

    [[nodiscard]] GpuQueueContext& queue(GpuQueueType type) noexcept;
    [[nodiscard]] const GpuQueueContext& queue(GpuQueueType type) const noexcept;
    [[nodiscard]] GpuQueueContext& direct_queue() noexcept { return queue(GpuQueueType::Direct); }
    [[nodiscard]] GpuQueueContext& compute_queue() noexcept { return queue(GpuQueueType::Compute); }
    [[nodiscard]] GpuQueueContext& copy_queue() noexcept { return queue(GpuQueueType::Copy); }

    [[nodiscard]] GpuMemoryManager& gpu_memory() noexcept;
    [[nodiscard]] const GpuMemoryManager& gpu_memory() const noexcept;

    [[nodiscard]] DescriptorSystem& descriptors() noexcept;
    [[nodiscard]] const DescriptorSystem& descriptors() const noexcept;

    [[nodiscard]] CommandContextPool& command_pool() noexcept;
    [[nodiscard]] const CommandContextPool& command_pool() const noexcept;

    [[nodiscard]] GpuCoherencyManager& coherency() noexcept;
    [[nodiscard]] const GpuCoherencyManager& coherency() const noexcept;

    [[nodiscard]] FrameTelemetryCollector& telemetry() noexcept;
    [[nodiscard]] const FrameTelemetryCollector& telemetry() const noexcept;

    // Polls all 3 GPU queues, advances timelines, polls RetirementManager, and reclaims
    // completed descriptor ring slots, upload ring slices, and command allocators.
    [[nodiscard]] core::Status poll_and_reclaim() noexcept;

    // Drains all 3 GPU queues (Direct, Compute, Copy) and reclaims all retired resources.
    [[nodiscard]] core::Status wait_for_gpu_idle(
        core::Duration timeout = core::Duration{10'000'000'000ULL}) noexcept;

    [[nodiscard]] core::Status shutdown(
        core::Duration timeout = core::Duration{10'000'000'000ULL}) noexcept;

    [[nodiscard]] bool is_shutdown() const noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit GraphicsRuntime(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
