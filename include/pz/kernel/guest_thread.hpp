// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/core/types.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/kernel/handle_table.hpp"
#include "pz/kernel/kernel_object.hpp"
#include "pz/kernel/sync_primitives.hpp"
#include "pz/memory/os_memory_interface.hpp"

namespace pz::kernel {

struct GuestThreadTag {};
using GuestThreadId = core::StrongId<GuestThreadTag, std::uint64_t>;

enum class GuestThreadState : std::uint8_t {
    Created = 0,
    Running = 1,
    Completed = 2,
    Faulted = 3,
    StrandedOnShutdown = 4,
};

struct GuestThreadDesc {
    exec::ModuleHandle module{};
    core::GuestVirtAddr entry_point{0};
    std::uint64_t arg0{0};
    std::uint64_t arg1{0};
    std::string debug_name{};
};

struct GuestThreadInfo {
    GuestThreadId thread_id{};
    GuestThreadState state{GuestThreadState::Created};
    std::uint64_t exit_code{0};
    std::uint32_t seh_exception_code{0};
    bool cancel_requested{false};
};

class GuestThreadManager;

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class GuestThread final : public WaitableObject {
public:
    explicit GuestThread(GuestThreadId thread_id, std::string debug_name = {});
    ~GuestThread() override = default;

    // Signaled (manual-reset semantics) once thread reaches Completed or Faulted.
    [[nodiscard]] GuestThreadId thread_id() const noexcept { return thread_id_; }
    [[nodiscard]] GuestThreadInfo info() const noexcept;
    [[nodiscard]] const std::string& debug_name() const noexcept { return debug_name_; }

    void request_cancel() noexcept;
    [[nodiscard]] const CancellationToken& cancellation_token() const noexcept {
        return cancel_token_;
    }

    void register_held_mutex(KernelObjectRef<KernelMutex> mtx);
    void unregister_held_mutex(const KernelMutex* mtx) noexcept;

    [[nodiscard]] bool can_satisfy_unlocked(std::uint64_t waiter_thread_id) const noexcept override;
    [[nodiscard]] bool commit_satisfy_unlocked(std::uint64_t waiter_thread_id) noexcept override;

private:
    friend class GuestThreadManager;

    void mark_running() noexcept;
    void mark_finished(
        GuestThreadState final_state,
        std::uint64_t exit_code,
        std::uint32_t seh_exception_code) noexcept;
    void mark_stranded() noexcept;
    void abandon_all_held_mutexes() noexcept;

    GuestThreadId thread_id_{};
    std::string debug_name_{};
    CancellationSource cancel_source_{};
    CancellationToken cancel_token_{};
    GuestThreadInfo info_{};
    std::vector<KernelObjectRef<KernelMutex>> held_mutexes_{};
};

class GuestThreadManager {
public:
    GuestThreadManager(
        exec::ModuleLoader& loader,
        exec::ExecutionEngine& engine,
        GuestHandleTable& handles) noexcept;
    ~GuestThreadManager() noexcept;

    GuestThreadManager(const GuestThreadManager&) = delete;
    GuestThreadManager& operator=(const GuestThreadManager&) = delete;

    [[nodiscard]] core::Result<std::pair<GuestHandle, GuestThreadId>> create_thread(
        const GuestThreadDesc& desc) noexcept;

    [[nodiscard]] static GuestThreadId current_guest_thread_id() noexcept;
    [[nodiscard]] static GuestThread* current_guest_thread() noexcept;

    [[nodiscard]] core::Result<WaitResult> join_thread(
        GuestHandle thread_handle,
        std::optional<core::Duration> timeout = std::nullopt) noexcept;

    // Requests cancellation on all active threads and waits up to timeout;
    // NEVER calls TerminateThread!
    [[nodiscard]] core::Status shutdown_and_drain(core::Duration timeout) noexcept;
    [[nodiscard]] std::size_t active_thread_count() const noexcept;
    [[nodiscard]] std::size_t stranded_thread_count() const noexcept;

private:
    struct ManagedThread {
        KernelObjectRef<GuestThread> thread{};
        std::thread os_thread{};
    };

    exec::ModuleLoader& loader_;
    exec::ExecutionEngine& engine_;
    GuestHandleTable& handles_;

    // Level 0.7 lock (ADR-018): never held across join() or blocking waits.
    mutable memory::ContentionMutex mutex_{};
    std::unordered_map<std::uint64_t, ManagedThread> threads_{};
    std::atomic<std::uint64_t> next_thread_id_{1};
    std::shared_ptr<std::atomic<std::size_t>> active_threads_{
        std::make_shared<std::atomic<std::size_t>>(0)};
    std::atomic<std::size_t> stranded_threads_{0};
    std::atomic<bool> shutting_down_{false};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace pz::kernel
