// SPDX-License-Identifier: GPL-3.0-or-later
#include <pz/graphics/graphics_runtime.hpp>

#include <array>
#include <atomic>
#include <mutex>

namespace pz::graphics {

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct GraphicsRuntime::Impl {
    mutable memory::ContentionMutex lifecycle_mutex{};  // Level 0.3 (ADR-023)
    std::atomic<bool> shut_down{false};

    // Owned or externally referenced M2/M4 coordination objects
    std::shared_ptr<kernel::MultiDomainTimelineHost> timelines{};
    std::unique_ptr<memory::RetirementManager> owned_retirement{};
    memory::RetirementManager* retirement{nullptr};
    std::unique_ptr<memory::MemoryBudgetTracker> owned_budget{};
    memory::MemoryBudgetTracker* budget{nullptr};

    // Graphics subsystems in strict initialization order (torn down in reverse!)
    std::unique_ptr<D3d12DeviceContext> device{};
    std::array<std::unique_ptr<GpuQueueContext>, static_cast<std::size_t>(GpuQueueType::Count)> queues{};
    std::unique_ptr<GpuMemoryManager> gpu_memory{};
    std::unique_ptr<DescriptorSystem> descriptors{};
    std::unique_ptr<CommandContextPool> command_pool{};
    std::unique_ptr<GpuCoherencyManager> coherency{};
    std::unique_ptr<FrameTelemetryCollector> telemetry{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void GraphicsRuntime::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

GraphicsRuntime::GraphicsRuntime(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

GraphicsRuntime::~GraphicsRuntime() noexcept {
    if (impl_ && !impl_->shut_down.load(std::memory_order_acquire)) {
        (void)shutdown(core::Duration{10'000'000'000ULL});
    }
}

core::Result<std::unique_ptr<GraphicsRuntime>> GraphicsRuntime::create(
    const GraphicsRuntimeConfig& config,
    std::shared_ptr<kernel::MultiDomainTimelineHost> shared_timelines,
    memory::RetirementManager* external_retirement,
    memory::MemoryBudgetTracker* external_budget) noexcept {
    try {
        std::unique_ptr<Impl, ImplDeleter> impl(new Impl());

        auto dev_res = D3d12DeviceContext::create(config.device);
        if (!dev_res.has_value()) {
            return std::unexpected(dev_res.error());
        }
        impl->device = std::move(*dev_res);

        impl->timelines = shared_timelines
                              ? std::move(shared_timelines)
                              : std::make_shared<kernel::MultiDomainTimelineHost>();

        if (external_retirement != nullptr) {
            impl->retirement = external_retirement;
        } else {
            impl->owned_retirement = std::make_unique<memory::RetirementManager>(impl->timelines);
            impl->retirement = impl->owned_retirement.get();
        }

        if (external_budget != nullptr) {
            impl->budget = external_budget;
        } else {
            impl->owned_budget = std::make_unique<memory::MemoryBudgetTracker>(config.budget);
            impl->budget = impl->owned_budget.get();
        }

        for (std::uint8_t q = 0; q < static_cast<std::uint8_t>(GpuQueueType::Count); ++q) {
            auto qres = GpuQueueContext::create(
                *impl->device, *impl->timelines, static_cast<GpuQueueType>(q));
            if (!qres.has_value()) {
                return std::unexpected(qres.error());
            }
            impl->queues[q] = std::move(*qres);
        }

        auto mem_res = GpuMemoryManager::create(
            *impl->device, *impl->budget, *impl->retirement, *impl->timelines, config.memory);
        if (!mem_res.has_value()) {
            return std::unexpected(mem_res.error());
        }
        impl->gpu_memory = std::move(*mem_res);

        auto desc_res = DescriptorSystem::create(
            *impl->device, *impl->timelines, *impl->retirement, config.descriptors);
        if (!desc_res.has_value()) {
            return std::unexpected(desc_res.error());
        }
        impl->descriptors = std::move(*desc_res);

        auto pool_res = CommandContextPool::create(
            *impl->device, *impl->timelines, config.enable_experimental_command_ir);
        if (!pool_res.has_value()) {
            return std::unexpected(pool_res.error());
        }
        impl->command_pool = std::move(*pool_res);

        impl->coherency = std::make_unique<GpuCoherencyManager>(
            *impl->device, *impl->gpu_memory, *impl->timelines);

        impl->telemetry = std::make_unique<FrameTelemetryCollector>(config.telemetry);

        return std::unique_ptr<GraphicsRuntime>(new GraphicsRuntime(std::move(impl)));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to initialize GraphicsRuntime"));
    }
}

D3d12DeviceContext& GraphicsRuntime::device() noexcept { return *impl_->device; }
const D3d12DeviceContext& GraphicsRuntime::device() const noexcept { return *impl_->device; }

kernel::MultiDomainTimelineHost& GraphicsRuntime::timelines() noexcept { return *impl_->timelines; }
const kernel::MultiDomainTimelineHost& GraphicsRuntime::timelines() const noexcept { return *impl_->timelines; }

memory::RetirementManager& GraphicsRuntime::retirement() noexcept { return *impl_->retirement; }
memory::MemoryBudgetTracker& GraphicsRuntime::budget() noexcept { return *impl_->budget; }

GpuQueueContext& GraphicsRuntime::queue(GpuQueueType type) noexcept {
    return *impl_->queues[static_cast<std::size_t>(type)];
}

const GpuQueueContext& GraphicsRuntime::queue(GpuQueueType type) const noexcept {
    return *impl_->queues[static_cast<std::size_t>(type)];
}

GpuMemoryManager& GraphicsRuntime::gpu_memory() noexcept { return *impl_->gpu_memory; }
const GpuMemoryManager& GraphicsRuntime::gpu_memory() const noexcept { return *impl_->gpu_memory; }

DescriptorSystem& GraphicsRuntime::descriptors() noexcept { return *impl_->descriptors; }
const DescriptorSystem& GraphicsRuntime::descriptors() const noexcept { return *impl_->descriptors; }

CommandContextPool& GraphicsRuntime::command_pool() noexcept { return *impl_->command_pool; }
const CommandContextPool& GraphicsRuntime::command_pool() const noexcept { return *impl_->command_pool; }

GpuCoherencyManager& GraphicsRuntime::coherency() noexcept { return *impl_->coherency; }
const GpuCoherencyManager& GraphicsRuntime::coherency() const noexcept { return *impl_->coherency; }

FrameTelemetryCollector& GraphicsRuntime::telemetry() noexcept { return *impl_->telemetry; }
const FrameTelemetryCollector& GraphicsRuntime::telemetry() const noexcept { return *impl_->telemetry; }

core::Status GraphicsRuntime::poll_and_reclaim() noexcept {
    if (!impl_ || impl_->shut_down.load(std::memory_order_acquire)) {
        return {};
    }

    core::Status first_err{};
    for (auto& q : impl_->queues) {
        if (q) {
            auto r = q->poll_completed_epoch();
            if (!r.has_value() && first_err.has_value()) {
                first_err = std::unexpected(r.error());
            }
        }
    }

    if (impl_->retirement != nullptr) {
        (void)impl_->retirement->poll();
    }
    if (impl_->descriptors) {
        impl_->descriptors->reclaim_completed();
    }
    if (impl_->gpu_memory) {
        impl_->gpu_memory->reclaim_completed_uploads();
    }
    if (impl_->command_pool) {
        impl_->command_pool->reclaim_completed();
    }

    return first_err;
}

core::Status GraphicsRuntime::wait_for_gpu_idle(core::Duration timeout) noexcept {
    if (!impl_ || impl_->shut_down.load(std::memory_order_acquire)) {
        return {};
    }

    // Strictly outside Level 0.3 lifecycle_mutex!
    core::Status first_err{};
    for (auto& q : impl_->queues) {
        if (q) {
            auto st = q->wait_for_idle_cpu(timeout);
            if (!st.has_value() && first_err.has_value()) {
                first_err = st;
            }
        }
    }

    auto poll_st = poll_and_reclaim();
    if (!first_err.has_value()) {
        return first_err;
    }
    return poll_st;
}

core::Status GraphicsRuntime::shutdown(core::Duration timeout) noexcept {
    if (!impl_) {
        return {};
    }

    {
        std::lock_guard lock(impl_->lifecycle_mutex);  // Level 0.3
        if (impl_->shut_down.load(std::memory_order_acquire)) {
            return {};
        }
    }

    // Drain GPU queues strictly outside lifecycle_mutex.
    core::Status idle_st = wait_for_gpu_idle(timeout);

    {
        std::lock_guard lock(impl_->lifecycle_mutex);
        if (impl_->shut_down.exchange(true, std::memory_order_acq_rel)) {
            return idle_st;
        }
    }

    // Tear down in strict reverse dependency order so zero child D3D12 COM objects leak!
    if (impl_->coherency) {
        impl_->coherency->shutdown();
    }
    if (impl_->command_pool) {
        impl_->command_pool->shutdown();
    }
    if (impl_->descriptors) {
        impl_->descriptors->shutdown();
    }
    if (impl_->retirement != nullptr) {
        (void)impl_->retirement->poll();
    }
    if (impl_->gpu_memory) {
        impl_->gpu_memory->shutdown();
    }
    for (auto& q : impl_->queues) {
        if (q) {
            q->shutdown();
        }
    }

    impl_->coherency.reset();
    impl_->command_pool.reset();
    impl_->descriptors.reset();
    impl_->gpu_memory.reset();
    for (auto& q : impl_->queues) {
        q.reset();
    }

    return idle_st;
}

bool GraphicsRuntime::is_shutdown() const noexcept {
    return !impl_ || impl_->shut_down.load(std::memory_order_acquire);
}

}  // namespace pz::graphics
