// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/kernel/guest_thread.hpp"

#include <algorithm>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <system_error>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"

namespace pz::kernel {

namespace {

thread_local GuestThread* t_current_guest_thread = nullptr;

[[nodiscard]] core::Timestamp compute_deadline(core::Duration timeout) noexcept {
    const core::Timestamp now = core::MonotonicClock::now();
    const auto sum = core::checked_add(now.nanoseconds, timeout.nanoseconds);
    if (!sum.has_value()) {
        return core::Timestamp{std::numeric_limits<std::uint64_t>::max()};
    }
    return core::Timestamp{sum.value()};
}

[[nodiscard]] core::Duration remaining_until(core::Timestamp deadline) noexcept {
    const core::Timestamp now = core::MonotonicClock::now();
    return core::elapsed_between(now, deadline);
}

}  // namespace

// ---------------------------------------------------------------------------
// GuestThread
// ---------------------------------------------------------------------------

GuestThread::GuestThread(GuestThreadId thread_id, std::string debug_name)
    : WaitableObject(KernelObjectType::Thread),
      thread_id_(thread_id),
      debug_name_(std::move(debug_name)),
      cancel_source_(),
      cancel_token_(cancel_source_.token()) {
    info_.thread_id = thread_id;
    info_.state = GuestThreadState::Created;
}

GuestThreadInfo GuestThread::info() const noexcept {
    std::unique_lock lock{state_mutex_};
    GuestThreadInfo copy = info_;
    copy.cancel_requested = info_.cancel_requested || cancel_source_.is_cancelled();
    return copy;
}

void GuestThread::request_cancel() noexcept {
    {
        std::unique_lock lock{state_mutex_};
        info_.cancel_requested = true;
    }
    cancel_source_.request_cancel();
}

void GuestThread::register_held_mutex(KernelObjectRef<KernelMutex> mtx) {
    if (!mtx) {
        return;
    }
    std::unique_lock lock{state_mutex_};
    const auto it = std::find_if(
        held_mutexes_.begin(),
        held_mutexes_.end(),
        [raw = mtx.get()](const KernelObjectRef<KernelMutex>& existing) noexcept {
            return existing.get() == raw;
        });
    if (it == held_mutexes_.end()) {
        held_mutexes_.push_back(std::move(mtx));
    }
}

void GuestThread::unregister_held_mutex(const KernelMutex* mtx) noexcept {
    if (mtx == nullptr) {
        return;
    }
    KernelObjectRef<KernelMutex> removed{};
    {
        std::unique_lock lock{state_mutex_};
        const auto it = std::find_if(
            held_mutexes_.begin(),
            held_mutexes_.end(),
            [mtx](const KernelObjectRef<KernelMutex>& existing) noexcept {
                return existing.get() == mtx;
            });
        if (it != held_mutexes_.end()) {
            removed = std::move(*it);
            held_mutexes_.erase(it);
        }
    }
    // Drop removed ref strictly outside state_mutex_.
}

bool GuestThread::can_satisfy_unlocked(std::uint64_t /*waiter_thread_id*/) const noexcept {
    return info_.state == GuestThreadState::Completed || info_.state == GuestThreadState::Faulted;
}

bool GuestThread::commit_satisfy_unlocked(std::uint64_t /*waiter_thread_id*/) noexcept {
    // Manual-reset semantics: thread remains signaled once Completed or Faulted.
    return false;
}

void GuestThread::mark_running() noexcept {
    std::unique_lock lock{state_mutex_};
    if (info_.state == GuestThreadState::Created) {
        info_.state = GuestThreadState::Running;
    }
}

void GuestThread::mark_finished(
    GuestThreadState final_state,
    std::uint64_t exit_code,
    std::uint32_t seh_exception_code) noexcept {
    std::unique_lock lock{state_mutex_};
    info_.state = final_state;
    info_.exit_code = exit_code;
    info_.seh_exception_code = seh_exception_code;
    notify_waiters_unlocked(true);
}

void GuestThread::mark_stranded() noexcept {
    std::unique_lock lock{state_mutex_};
    if (info_.state != GuestThreadState::Completed && info_.state != GuestThreadState::Faulted) {
        info_.state = GuestThreadState::StrandedOnShutdown;
    }
}

void GuestThread::abandon_all_held_mutexes() noexcept {
    std::vector<KernelObjectRef<KernelMutex>> local_mutexes{};
    {
        std::unique_lock lock{state_mutex_};
        local_mutexes = std::move(held_mutexes_);
        held_mutexes_.clear();
    }
    // Abandon each mutex strictly outside GuestThread::state_mutex_ to preserve ADR-018 lock order.
    const std::uint64_t tid = thread_id_.value();
    for (auto& mtx : local_mutexes) {
        if (mtx) {
            mtx->abandon_by_owner(tid);
        }
    }
}

// ---------------------------------------------------------------------------
// GuestThreadManager
// ---------------------------------------------------------------------------

GuestThreadManager::GuestThreadManager(
    exec::ModuleLoader& loader,
    exec::ExecutionEngine& engine,
    GuestHandleTable& handles) noexcept
    : loader_(loader), engine_(engine), handles_(handles) {}

GuestThreadManager::~GuestThreadManager() noexcept {
    (void)shutdown_and_drain(core::Duration{1'000'000'000ULL});
}

GuestThreadId GuestThreadManager::current_guest_thread_id() noexcept {
    if (t_current_guest_thread != nullptr) {
        return t_current_guest_thread->thread_id();
    }
    return GuestThreadId{detail::current_host_thread_key()};
}

GuestThread* GuestThreadManager::current_guest_thread() noexcept {
    return t_current_guest_thread;
}

core::Result<std::pair<GuestHandle, GuestThreadId>> GuestThreadManager::create_thread(
    const GuestThreadDesc& desc) noexcept {
    if (!desc.module.is_valid() || desc.entry_point.value() == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "create_thread requires a valid module handle and non-zero entry point"));
    }

    if (shutting_down_.load(std::memory_order_acquire)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "GuestThreadManager is shutting down and rejects new threads"));
    }

    // Acquire ModuleExecutionLease (+ VaPinGuard) BEFORE spawning the OS thread so the
    // guest module and its pages remain pinned across the entire thread lifetime.
    auto lease_res = loader_.acquire_execution_lease(desc.module);
    if (!lease_res.has_value()) {
        return std::unexpected(lease_res.error());
    }
    exec::ModuleExecutionLease lease = std::move(lease_res.value());

    // Allocate unique guest thread ID below bit 63 (disjoint from host thread keys).
    const std::uint64_t raw_tid = next_thread_id_.fetch_add(1, std::memory_order_relaxed);
    const GuestThreadId tid{raw_tid};

    KernelObjectRef<GuestThread> thread_obj{};
    try {
        thread_obj = KernelObjectRef<GuestThread>(new GuestThread(tid, desc.debug_name));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate GuestThread object"));
    }

    auto handle_res = handles_.insert(thread_obj, kAccessAll);
    if (!handle_res.has_value()) {
        return std::unexpected(handle_res.error());
    }
    const GuestHandle thread_handle = handle_res.value();

    // Re-check shutdown state under Level 0.7 mutex_ before spawning the OS thread.
    {
        std::unique_lock lock{mutex_};
        if (shutting_down_.load(std::memory_order_acquire)) {
            lock.unlock();
            (void)handles_.close(thread_handle);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "GuestThreadManager is shutting down and rejects new threads"));
        }

        active_threads_->fetch_add(1, std::memory_order_acq_rel);

        // Pre-insert the ManagedThread map entry BEFORE launching std::thread so a bad_alloc
        // from threads_.emplace can never destroy a joinable std::thread (std::terminate hazard).
        std::unordered_map<std::uint64_t, ManagedThread>::iterator inserted_it{};
        try {
            auto [it, ok] = threads_.emplace(
                tid.value(),
                ManagedThread{
                    .thread = thread_obj,
                    .os_thread = {},
                });
            (void)ok;
            inserted_it = it;
        } catch (const std::bad_alloc&) {
            active_threads_->fetch_sub(1, std::memory_order_acq_rel);
            lock.unlock();
            (void)handles_.close(thread_handle);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to register ManagedThread"));
        }

        try {
            auto worker_thread_ref = std::move(thread_obj);
            auto module_handle = desc.module;
            auto entry_point = desc.entry_point;
            auto arg0 = desc.arg0;
            auto arg1 = desc.arg1;
            exec::ExecutionEngine* const engine_ptr = &engine_;
            exec::ModuleLoader* const loader_ptr = &loader_;
            auto active_counter = active_threads_;

            // Hold ModuleExecutionLease by value on the worker thread's stack frame:
            // - On normal/faulted exit, lease is released strictly AFTER guest code returns.
            // - If stranded on shutdown (detached), lease stays alive until process exit (ADR-020).
            std::thread os_thread(
                [worker_thread = std::move(worker_thread_ref),
                 exec_lease = std::move(lease),
                 engine_ptr,
                 loader_ptr,
                 active_counter = std::move(active_counter),
                 module_handle,
                 entry_point,
                 arg0,
                 arg1]() mutable noexcept {
                    t_current_guest_thread = worker_thread.get();
                    worker_thread->mark_running();

                    const auto seh_res = engine_ptr->invoke_seh_guarded(
                        module_handle, entry_point, arg0, arg1);

                    // Run PIMAGE_TLS_CALLBACK(DLL_THREAD_DETACH) strictly BEFORE releasing
                    // ModuleExecutionLease so module pages remain pinned (ADR-032).
                    if (loader_ptr->has_any_static_tls_modules()) {
                        loader_ptr->notify_current_thread_exit();
                    }

                    worker_thread->abandon_all_held_mutexes();
                    t_current_guest_thread = nullptr;

                    // Release execution lease AFTER guest code has completely returned to host C++,
                    // and BEFORE signaling waiters so an immediate unload_module() after join succeeds.
                    exec_lease = exec::ModuleExecutionLease{};

                    active_counter->fetch_sub(1, std::memory_order_acq_rel);

                    if (seh_res.has_value()) {
                        if (seh_res->faulted) {
                            worker_thread->mark_finished(
                                GuestThreadState::Faulted, 0ULL, seh_res->exception_code);
                        } else {
                            worker_thread->mark_finished(
                                GuestThreadState::Completed, seh_res->return_value, 0u);
                        }
                    } else {
                        worker_thread->mark_finished(
                            GuestThreadState::Faulted, 0ULL, seh_res.error().os_code);
                    }
                });

            inserted_it->second.os_thread = std::move(os_thread);
        } catch (const std::system_error&) {
            KernelObjectRef<GuestThread> dropped_ref = std::move(inserted_it->second.thread);
            threads_.erase(inserted_it);
            active_threads_->fetch_sub(1, std::memory_order_acq_rel);
            lock.unlock();
            dropped_ref.reset();
            (void)handles_.close(thread_handle);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32, "failed to launch host thread for GuestThread"));
        } catch (const std::bad_alloc&) {
            KernelObjectRef<GuestThread> dropped_ref = std::move(inserted_it->second.thread);
            threads_.erase(inserted_it);
            active_threads_->fetch_sub(1, std::memory_order_acq_rel);
            lock.unlock();
            dropped_ref.reset();
            (void)handles_.close(thread_handle);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to allocate worker thread closure"));
        }
    }

    return std::make_pair(thread_handle, tid);
}

core::Result<WaitResult> GuestThreadManager::join_thread(
    GuestHandle thread_handle,
    std::optional<core::Duration> timeout) noexcept {
    auto resolved = handles_.resolve_as<GuestThread>(
        thread_handle, KernelObjectType::Thread, kAccessSynchronize);
    if (!resolved.has_value()) {
        return std::unexpected(resolved.error());
    }
    KernelObjectRef<GuestThread> target = std::move(resolved.value());

    const std::uint64_t caller_tid = current_guest_thread_id().value();
    const auto wait_res = WaitService::wait_single(*target, caller_tid, timeout);
    if (!wait_res.has_value()) {
        return std::unexpected(wait_res.error());
    }

    if (wait_res->status == WaitStatus::Signaled) {
        // Reclaim finished std::thread strictly outside Level 0.7 mutex_.
        std::thread to_join{};
        {
            std::unique_lock lock{mutex_};
            const auto it = threads_.find(target->thread_id().value());
            if (it != threads_.end() &&
                it->second.os_thread.joinable() &&
                it->second.os_thread.get_id() != std::this_thread::get_id()) {
                to_join = std::move(it->second.os_thread);
                threads_.erase(it);
            }
        }
        if (to_join.joinable()) {
            to_join.join();
        }
    }

    return wait_res;
}

core::Status GuestThreadManager::shutdown_and_drain(core::Duration timeout) noexcept {
    shutting_down_.store(true, std::memory_order_release);

    const core::Timestamp deadline = compute_deadline(timeout);
    const std::uint64_t caller_tid = current_guest_thread_id().value();
    bool any_stranded = false;

    auto drain_one = [&](ManagedThread& entry) noexcept {
        if (!entry.thread) {
            if (entry.os_thread.joinable()) {
                entry.os_thread.join();
            }
            return;
        }

        const core::Duration rem = remaining_until(deadline);
        const auto wait_res = WaitService::wait_single(*entry.thread, caller_tid, rem);
        if (wait_res.has_value() && wait_res->status == WaitStatus::Signaled) {
            if (entry.os_thread.joinable() &&
                entry.os_thread.get_id() != std::this_thread::get_id()) {
                entry.os_thread.join();
            }
        } else {
            // Non-cooperative guest thread failed to exit within shutdown timeout.
            // NEVER call TerminateThread (ADR-020): mark StrandedOnShutdown and detach
            // so the thread's stack frame keeps ModuleExecutionLease + VaPinGuard pinned.
            entry.thread->mark_stranded();
            if (entry.os_thread.joinable()) {
                entry.os_thread.detach();
            }
            stranded_threads_.fetch_add(1, std::memory_order_relaxed);
            any_stranded = true;
        }
    };

    std::vector<ManagedThread> pending{};
    bool oom_fallback = false;
    {
        std::unique_lock lock{mutex_};
        try {
            pending.reserve(threads_.size());
            for (auto& [tid, entry] : threads_) {
                (void)tid;
                pending.push_back(std::move(entry));
            }
            threads_.clear();
        } catch (const std::bad_alloc&) {
            oom_fallback = true;
        }
    }

    // Request cooperative cancellation on every extracted thread outside locks.
    for (auto& entry : pending) {
        if (entry.thread) {
            entry.thread->request_cancel();
        }
    }
    for (auto& entry : pending) {
        drain_one(entry);
    }

    if (oom_fallback) {
        // Allocation-free fallback: drain remaining threads one at a time without throwing.
        for (;;) {
            ManagedThread entry{};
            {
                std::unique_lock lock{mutex_};
                if (threads_.empty()) {
                    break;
                }
                auto it = threads_.begin();
                entry = std::move(it->second);
                threads_.erase(it);
            }
            if (entry.thread) {
                entry.thread->request_cancel();
            }
            drain_one(entry);
        }
    }

    if (any_stranded) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "shutdown_and_drain timed out with non-cooperative guest thread(s) stranded"));
    }
    return core::Status{};
}

std::size_t GuestThreadManager::active_thread_count() const noexcept {
    return active_threads_->load(std::memory_order_acquire);
}

std::size_t GuestThreadManager::stranded_thread_count() const noexcept {
    return stranded_threads_.load(std::memory_order_acquire);
}

}  // namespace pz::kernel
