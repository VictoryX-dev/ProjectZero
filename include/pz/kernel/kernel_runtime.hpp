// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <pz/core/error.hpp>
#include <pz/core/time.hpp>
#include <pz/exec/execution_engine.hpp>
#include <pz/exec/module_loader.hpp>
#include <pz/kernel/async_io.hpp>
#include <pz/kernel/filesystem.hpp>
#include <pz/kernel/guest_thread.hpp>
#include <pz/kernel/handle_table.hpp>
#include <pz/kernel/timer_and_timeline.hpp>
#include <pz/memory/guest_va_manager.hpp>
#include <pz/memory/os_memory_interface.hpp>
#include <pz/memory/retirement_manager.hpp>

#include <atomic>
#include <filesystem>
#include <memory>

namespace pz::kernel {

struct KernelRuntimeConfig {
    HandleTableConfig handle_table{};
    AsyncIoConfig async_io{};
    std::filesystem::path sandbox_root{};
};

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class KernelRuntime {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<KernelRuntime>> create(
        const KernelRuntimeConfig& config,
        memory::GuestVaManager& va_mgr,
        exec::ModuleLoader& module_loader,
        exec::ExecutionEngine& exec_engine) noexcept;

    ~KernelRuntime() noexcept;

    KernelRuntime(const KernelRuntime&) = delete;
    KernelRuntime& operator=(const KernelRuntime&) = delete;

    [[nodiscard]] GuestHandleTable& handles() noexcept { return *handles_; }
    [[nodiscard]] const GuestHandleTable& handles() const noexcept { return *handles_; }

    [[nodiscard]] GuestThreadManager& threads() noexcept { return *threads_; }
    [[nodiscard]] const GuestThreadManager& threads() const noexcept { return *threads_; }

    [[nodiscard]] MultiDomainTimelineHost& timeline_host() noexcept { return *timeline_host_; }
    [[nodiscard]] const MultiDomainTimelineHost& timeline_host() const noexcept { return *timeline_host_; }

    [[nodiscard]] CpuCompletionTimeline& cpu_timeline() noexcept { return *cpu_timeline_; }
    [[nodiscard]] const CpuCompletionTimeline& cpu_timeline() const noexcept { return *cpu_timeline_; }

    [[nodiscard]] memory::RetirementManager& retirement() noexcept { return *retirement_; }
    [[nodiscard]] const memory::RetirementManager& retirement() const noexcept { return *retirement_; }

    [[nodiscard]] SandboxedFileSystem* filesystem() noexcept { return fs_.get(); }
    [[nodiscard]] const SandboxedFileSystem* filesystem() const noexcept { return fs_.get(); }

    [[nodiscard]] AsyncIoEngine& async_io() noexcept { return *async_io_; }
    [[nodiscard]] const AsyncIoEngine& async_io() const noexcept { return *async_io_; }

    [[nodiscard]] core::Status shutdown(core::Duration timeout = core::Duration{5'000'000'000ULL}) noexcept;
    [[nodiscard]] bool is_shutdown() const noexcept { return shut_down_.load(std::memory_order_acquire); }
    [[nodiscard]] bool has_stranded_threads() const noexcept { return stranded_on_shutdown_.load(std::memory_order_acquire); }

private:
    KernelRuntime() noexcept = default;

    mutable memory::ContentionMutex lifecycle_mutex_{};  // Level 0.5 (ADR-018)
    std::atomic<bool> shut_down_{false};
    std::atomic<bool> stranded_on_shutdown_{false};

    std::shared_ptr<MultiDomainTimelineHost> timeline_host_{};
    std::unique_ptr<memory::RetirementManager> retirement_{};
    std::unique_ptr<CpuCompletionTimeline> cpu_timeline_{};
    std::unique_ptr<GuestHandleTable> handles_{};
    std::unique_ptr<GuestThreadManager> threads_{};
    std::unique_ptr<SandboxedFileSystem> fs_{};
    std::unique_ptr<AsyncIoEngine> async_io_{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace pz::kernel
