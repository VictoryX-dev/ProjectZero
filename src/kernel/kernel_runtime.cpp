// SPDX-License-Identifier: GPL-3.0-or-later
#include <pz/kernel/kernel_runtime.hpp>

#include <mutex>

namespace pz::kernel {

core::Result<std::unique_ptr<KernelRuntime>> KernelRuntime::create(
    const KernelRuntimeConfig& config,
    memory::GuestVaManager& va_mgr,
    exec::ModuleLoader& module_loader,
    exec::ExecutionEngine& exec_engine) noexcept {
    try {
        std::unique_ptr<KernelRuntime> rt(new KernelRuntime());

        rt->timeline_host_ = std::make_shared<MultiDomainTimelineHost>();
        rt->retirement_ = std::make_unique<memory::RetirementManager>(rt->timeline_host_);
        rt->cpu_timeline_ = std::make_unique<CpuCompletionTimeline>(*rt->timeline_host_);
        rt->handles_ = std::make_unique<GuestHandleTable>(config.handle_table);
        rt->threads_ = std::make_unique<GuestThreadManager>(module_loader, exec_engine, *rt->handles_);

        if (!config.sandbox_root.empty()) {
            auto fs_res = SandboxedFileSystem::create(config.sandbox_root);
            if (!fs_res.has_value()) {
                return std::unexpected(fs_res.error());
            }
            rt->fs_ = std::move(*fs_res);
        }

        auto io_res = AsyncIoEngine::create(config.async_io, *rt->handles_, va_mgr, &module_loader);
        if (!io_res.has_value()) {
            return std::unexpected(io_res.error());
        }
        rt->async_io_ = std::move(*io_res);

        return rt;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate KernelRuntime"));
    }
}

KernelRuntime::~KernelRuntime() noexcept {
    if (!shut_down_.load(std::memory_order_acquire)) {
        (void)shutdown(core::Duration{5'000'000'000ULL});
    }
}

core::Status KernelRuntime::shutdown(core::Duration timeout) noexcept {
    {
        std::lock_guard lock(lifecycle_mutex_);  // Level 0.5
        if (shut_down_.load(std::memory_order_acquire)) {
            return stranded_on_shutdown_.load(std::memory_order_acquire)
                       ? std::unexpected(core::Error::make(
                             core::ErrorCategory::InvalidState,
                             "KernelRuntime shut down with stranded non-cooperative guest threads"))
                       : core::Status{};
        }
        shut_down_.store(true, std::memory_order_release);
    }

    // Phase 1: Request cancellation on all guest threads & drain (never calls TerminateThread!).
    core::Status thread_st{};
    if (threads_) {
        thread_st = threads_->shutdown_and_drain(timeout);
        if (threads_->stranded_thread_count() > 0) {
            stranded_on_shutdown_.store(true, std::memory_order_release);
        }
    }

    // Phase 2: Cancel & drain all in-flight asynchronous IOCP I/O requests.
    core::Status io_st{};
    if (async_io_) {
        io_st = async_io_->shutdown(timeout);
    }

    // Phase 3: Poll RetirementManager before closing remaining handles.
    if (retirement_) {
        (void)retirement_->poll();
    }

    // Phase 4: Close all remaining guest handles (dropping refs outside shard locks).
    if (handles_) {
        handles_->close_all();
    }

    // Phase 5: Final retirement poll after handle teardown.
    if (retirement_) {
        (void)retirement_->poll();
    }

    if (!thread_st.has_value()) {
        return thread_st;
    }
    if (!io_st.has_value()) {
        return io_st;
    }
    return {};
}

}  // namespace pz::kernel
