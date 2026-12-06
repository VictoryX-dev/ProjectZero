// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/kernel/guest_thread.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <process.h>
#include <xmmintrin.h>
// <excpt.h> defines `exception_code` / `exception_info` as macros for the SEH intrinsics; this TU
// uses those identifiers as member names (SehCallResult) and only needs GetExceptionCode().
#undef exception_code
#undef exception_info

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <system_error>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"
#include "pz/exec/static_tls.hpp"

#if defined(__SANITIZE_ADDRESS__)
extern "C" void __asan_handle_no_return(void);
#endif

namespace pz::kernel {

namespace {

thread_local GuestThread* t_current_guest_thread = nullptr;

// ---------------------------------------------------------------------------
// ADR-055 exit anchor: the host base frame of an anchored guest thread captures its context
// once; exit_current_thread() restores it (RtlRestoreContext without an exception record), which
// abandons every frame above it without running unwind handlers. Only POD state lives here.
// ---------------------------------------------------------------------------
struct alignas(16) ExitAnchor {
    CONTEXT context;
    volatile LONG taken;
    std::uint64_t exit_code;
};
static_assert(alignof(ExitAnchor) >= 16u);

struct AnchoredRunResult {
    bool faulted;
    std::uint32_t exception_code;
    std::uint64_t return_value;
    bool exited;
    std::uint64_t exit_code;
};

thread_local ExitAnchor* t_exit_anchor = nullptr;

LONG anchored_fault_filter(
    EXCEPTION_POINTERS* ep,
    const GuestThreadHooks* hooks,
    AnchoredRunResult* out) noexcept {
    if (hooks != nullptr && hooks->fault_filter != nullptr) {
        const std::int32_t verdict = hooks->fault_filter(hooks->context, ep);
        if (verdict == EXCEPTION_CONTINUE_EXECUTION) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    out->faulted = true;
    if (ep != nullptr && ep->ExceptionRecord != nullptr) {
        out->exception_code = static_cast<std::uint32_t>(ep->ExceptionRecord->ExceptionCode);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

// Thread initialization that may run guest code (V3B-10): the embedder's on_init hook (private
// runtime DLL_PROCESS_ATTACH / DLL_THREAD_ATTACH) and the image's static-TLS attach callbacks. It
// runs inside the anchored region, so a guest exit path taken from a TLS callback or a DllMain
// (ExitProcess, exit, ...) ends the thread through the anchor as from the entry point, instead of
// raising an unanchored exit that a guarded callback wrapper would report as a fault. Its outcome
// is POD; a frame of it abandoned by an anchored exit holds no lock.
// X4: each guest call of it (DllMain attach calls of the embedder's hook, static-TLS attach
// callbacks) runs under a guest-callback anchor, so the host frames that invoke them - the loader's
// snapshot vectors and its attach bookkeeping - are left normally when a callback ends the thread; the
// thread then ends through the ADR-055 anchor with the code the callback's exit asked for.
struct AnchoredInit {
    exec::ModuleLoader* loader;
    exec::ModuleHandle module;
    const GuestThreadHooks* hooks;
    bool tls_process_attach;
    bool failed;
    core::Error error;
};

void run_anchored_init_calls(AnchoredInit* init) noexcept {
    const GuestThreadHooks& hooks = *init->hooks;
    if (hooks.on_init != nullptr) {
        if (const std::uint32_t status = hooks.on_init(hooks.context); status != 0u) {
            init->failed = true;
            init->error = core::Error::make(core::ErrorCategory::InvalidState, "guest thread initialization failed", status);
            return;
        }
        if (exec::guest_callback_ended()) {
            return;
        }
    }
    if (init->loader->has_any_static_tls_modules()) {
        // Natively the attach callbacks run inside the loader's thread initialization, after which
        // NtContinue starts the thread from its initial CONTEXT: a floating-point control change
        // made by a callback (_controlfp_s) does not reach the thread's own code (measured with
        // m11_e3_tlscb_app). On x64 that state is MXCSR.
        const unsigned int mxcsr = _mm_getcsr();
        const auto reason = init->tls_process_attach ? exec::TlsAttachReason::Process : exec::TlsAttachReason::Thread;
        const auto tls_st = init->loader->ensure_current_thread_tls(init->module, reason);
        _mm_setcsr(mxcsr);
        if (!tls_st.has_value()) {
            init->failed = true;
            init->error = tls_st.error();
        }
    }
}

void run_anchored_init(AnchoredInit* init) noexcept {
    exec::arm_guest_callback_anchor(true);
    run_anchored_init_calls(init);  // every host frame of it has returned when this returns
    exec::arm_guest_callback_anchor(false);
    if (exec::guest_callback_ended()) {
        // A callback ended the thread (exit path or cancellation): end it as from the entry point.
        GuestThreadManager::exit_current_thread(exec::guest_callback_end_code());
    }
}

// Pure POD function (C2712-safe). After RtlCaptureContext returns a second time (resumed by
// exit_current_thread), only memory reached through the thread-local anchor pointer is read.
__declspec(noinline) void run_anchored_pod(
    void* target_fn,
    std::uint64_t arg0,
    std::uint64_t arg1,
    ExitAnchor* anchor,
    const GuestThreadHooks* hooks,
    AnchoredInit* init,
    AnchoredRunResult* out) noexcept {
    anchor->taken = 0;
    anchor->exit_code = 0;
    t_exit_anchor = anchor;
    RtlCaptureContext(&t_exit_anchor->context);
    ExitAnchor* const resumed = t_exit_anchor;
    if (resumed != nullptr && resumed->taken != 0) {
        AnchoredRunResult* const result = out;
        result->exited = true;
        result->exit_code = resumed->exit_code;
        t_exit_anchor = nullptr;
        return;
    }
    run_anchored_init(init);
    if (init->failed) {
        t_exit_anchor = nullptr;
        return;
    }
    using GuestFn = std::uint64_t (*)(std::uint64_t, std::uint64_t);
    const auto fn = reinterpret_cast<GuestFn>(target_fn);
    __try {
        out->return_value = fn(arg0, arg1);
    } __except (anchored_fault_filter(GetExceptionInformation(), hooks, out)) {
        out->faulted = true;
    }
    t_exit_anchor = nullptr;
}

// Anchored replacement for ExecutionEngine::invoke_seh_guarded on the worker's own lease:
// hooks.on_start, static-TLS initialization, then the entry point under the exit anchor.
core::Result<exec::SehCallResult> run_anchored_entry(
    exec::ModuleLoader& loader,
    exec::ModuleHandle module,
    core::GuestVirtAddr entry_point,
    std::uint64_t arg0,
    std::uint64_t arg1,
    const GuestThreadHooks& hooks,
    bool tls_process_attach,
    bool& ended_by_exit_path,
    bool host_trampoline_entry) noexcept {
    ended_by_exit_path = false;
    if (hooks.on_start != nullptr) {
        hooks.on_start(hooks.context);
    }
    // The entry address is resolved before any guest code runs on this thread (no guest code runs
    // in query_module); the on_init hook and the static-TLS attach callbacks then run inside the
    // anchored region (run_anchored_init).
    core::Result<exec::LoadedModuleInfo> info = std::unexpected(
        core::Error::make(core::ErrorCategory::OutOfMemory, "query_module failed"));
    try {
        info = loader.query_module(module);
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "out of memory querying module for anchored entry"));
    }
    if (!info.has_value()) {
        return std::unexpected(info.error());
    }
    const std::uint64_t guest_base = info->actual_guest_base.value();
    const std::uint64_t size = info->mapped_size.value();
    void* host_fn = nullptr;
    if (host_trampoline_entry) {
        host_fn = reinterpret_cast<void*>(static_cast<std::uintptr_t>(entry_point.value()));
    } else {
        if (entry_point.value() < guest_base || entry_point.value() - guest_base >= size) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "anchored guest thread entry point lies outside its module"));
        }
        host_fn = reinterpret_cast<void*>(static_cast<std::uintptr_t>(
            info->actual_host_base.value() + (entry_point.value() - guest_base)));
    }

    ExitAnchor anchor{};
    AnchoredRunResult raw{};
    AnchoredInit init{
        .loader = &loader,
        .module = module,
        .hooks = &hooks,
        .tls_process_attach = tls_process_attach,
        .failed = false,
        .error = {},
    };
    run_anchored_pod(host_fn, arg0, arg1, &anchor, &hooks, &init, &raw);

    exec::SehCallResult out{};
    if (!raw.exited && init.failed) {
        return std::unexpected(init.error);
    }
    if (raw.exited) {
        ended_by_exit_path = true;
        out.return_value = raw.exit_code;
        return out;
    }
    out.faulted = raw.faulted;
    out.exception_code = raw.exception_code;
    out.return_value = raw.return_value;
    return out;
}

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

bool GuestThreadManager::current_thread_has_exit_anchor() noexcept {
    return t_exit_anchor != nullptr || exec::guest_callback_anchor_active();
}

std::uintptr_t GuestThreadManager::current_thread_guest_stack_top() noexcept {
    // The stack grows down: the innermost anchor has the lowest stack pointer.
    std::uintptr_t top = 0u;
    if (t_exit_anchor != nullptr) {
        top = static_cast<std::uintptr_t>(t_exit_anchor->context.Rsp);
    }
    if (const std::uintptr_t cb = exec::guest_callback_anchor_stack_pointer(); cb != 0u && (top == 0u || cb < top)) {
        top = cb;
    }
    return top;
}

void GuestThreadManager::exit_current_thread(std::uint64_t exit_code) noexcept {
    if (exec::guest_callback_anchor_active()) {
        exec::end_anchored_guest_callback(exit_code);  // the innermost anchor (X4)
    }
    ExitAnchor* const anchor = t_exit_anchor;
    if (anchor == nullptr) {
        RaiseException(kUnanchoredExitExceptionCode, EXCEPTION_NONCONTINUABLE, 0u, nullptr);
        std::abort();  // Unreachable: a non-continuable exception never resumes here.
    }
    anchor->exit_code = exit_code;
    anchor->taken = 1;
#if defined(__SANITIZE_ADDRESS__)
    // RtlRestoreContext abandons every frame above the anchor without their epilogues, so under
    // AddressSanitizer their stack redzones would stay poisoned and trip a later user of that
    // stack (ntdll's thread-exit memset). Same contract as longjmp: unpoison before jumping.
    __asan_handle_no_return();
#endif
    RtlRestoreContext(&anchor->context, nullptr);
    std::abort();  // Unreachable: RtlRestoreContext does not return.
}

// ---- HostThread ---------------------------------------------------------------------------------

HostThread::HostThread(HostThread&& o) noexcept
    : std_(std::move(o.std_)), handle_(std::exchange(o.handle_, nullptr)), id_(std::exchange(o.id_, 0u)) {}

HostThread& HostThread::operator=(HostThread&& o) noexcept {
    if (this != &o) {
        if (joinable()) {
            std::terminate();  // same contract as std::thread
        }
        std_ = std::move(o.std_);
        handle_ = std::exchange(o.handle_, nullptr);
        id_ = std::exchange(o.id_, 0u);
    }
    return *this;
}

HostThread::~HostThread() {
    if (std_.joinable() || handle_ != nullptr) {
        std::terminate();  // same contract as std::thread
    }
}

bool HostThread::is_current() const noexcept {
    if (std_.joinable()) {
        return std_.get_id() == std::this_thread::get_id();
    }
    return handle_ != nullptr && id_ == GetCurrentThreadId();
}

void* HostThread::native_handle() noexcept {
    return std_.joinable() ? static_cast<void*>(std_.native_handle()) : handle_;
}

void HostThread::join() noexcept {
    if (std_.joinable()) {
        std_.join();
        return;
    }
    if (handle_ != nullptr) {
        (void)WaitForSingleObject(static_cast<HANDLE>(handle_), INFINITE);
        (void)CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
        id_ = 0u;
    }
}

void HostThread::detach() noexcept {
    if (std_.joinable()) {
        std_.detach();
        return;
    }
    if (handle_ != nullptr) {
        (void)CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
        id_ = 0u;
    }
}

namespace {

// Entry of a raw OS thread created with an explicit stack reservation: runs and destroys the
// heap-allocated worker closure.
template <typename Body>
unsigned __stdcall run_thread_body(void* p) noexcept {
    std::unique_ptr<Body> body{static_cast<Body*>(p)};
    (*body)();
    return 0u;
}

}  // namespace

core::Result<void*> GuestThreadManager::duplicate_host_thread_handle(GuestThreadId thread_id) noexcept {
    std::unique_lock lock{mutex_};
    const auto it = threads_.find(thread_id.value());
    if (it == threads_.end() || !it->second.os_thread.joinable()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "no live managed thread with that id"));
    }
    HANDLE native = static_cast<HANDLE>(it->second.os_thread.native_handle());
    HANDLE dup = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), native, GetCurrentProcess(), &dup, 0, FALSE,
                        DUPLICATE_SAME_ACCESS) == FALSE) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32, "DuplicateHandle failed for guest thread", GetLastError()));
    }
    return static_cast<void*>(dup);
}

core::Result<std::pair<GuestHandle, GuestThreadId>> GuestThreadManager::create_thread(
    const GuestThreadDesc& desc) noexcept {
    if (!desc.module.is_valid() || desc.entry_point.value() == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "create_thread requires a valid module handle and non-zero entry point"));
    }
    if (desc.stack_reserve > kMaxGuestStackReserve) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "guest thread stack reservation exceeds the supported maximum",
            ERROR_NOT_ENOUGH_MEMORY));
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
            const bool anchored = desc.anchored_exit;
            const bool trampoline = desc.host_trampoline_entry;
            const bool tls_process_attach = desc.anchored_exit && desc.tls_process_attach;
            const GuestThreadHooks hooks = desc.hooks;
            const std::uint64_t stack_reserve = desc.stack_reserve;
            exec::ExecutionEngine* const engine_ptr = &engine_;
            exec::ModuleLoader* const loader_ptr = &loader_;
            auto active_counter = active_threads_;

            // Hold ModuleExecutionLease by value on the worker thread's stack frame:
            // - On normal/faulted exit, lease is released strictly AFTER guest code returns.
            // - If stranded on shutdown (detached), lease stays alive until process exit (ADR-020).
            // - On the ADR-055 exit path the anchor lives in this frame, below every guest frame,
            //   so the lease and closure state are still released here, never skipped.
            auto body =
                [worker_thread = std::move(worker_thread_ref),
                 exec_lease = std::move(lease),
                 engine_ptr,
                 loader_ptr,
                 active_counter = std::move(active_counter),
                 module_handle,
                 entry_point,
                 arg0,
                 arg1,
                 anchored,
                 trampoline,
                 tls_process_attach,
                 hooks]() mutable noexcept {
                    t_current_guest_thread = worker_thread.get();
                    worker_thread->mark_running();

                    core::Result<exec::SehCallResult> seh_res = std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidState, "guest thread did not run"));
                    bool ended_by_exit_path = false;
                    if (anchored) {
                        seh_res = run_anchored_entry(*loader_ptr, module_handle, entry_point, arg0, arg1, hooks,
                                                     tls_process_attach, ended_by_exit_path, trampoline);
                    } else {
                        seh_res = engine_ptr->invoke_seh_guarded(module_handle, entry_point, arg0, arg1);
                    }

                    GuestThreadExitInfo info{};
                    if (seh_res.has_value()) {
                        info.faulted = seh_res->faulted;
                        info.seh_code = seh_res->exception_code;
                        info.exit_code = seh_res->return_value;
                        info.ended_by_exit_path = ended_by_exit_path;
                    } else {
                        info.faulted = true;
                        info.seh_code = seh_res.error().os_code;
                    }
                    // WP-E3: the embedder's exit work (FLS callbacks) precedes the TLS callbacks,
                    // and the embedder decides which TLS callbacks the thread receives.
                    if (anchored && hooks.tls_exit != nullptr) {
                        info.tls_exit = hooks.tls_exit(hooks.context, info);
                    }

                    // Run the PIMAGE_TLS_CALLBACK detach notifications strictly BEFORE releasing
                    // ModuleExecutionLease so module pages remain pinned (ADR-032).
                    if (loader_ptr->has_any_static_tls_modules()) {
                        switch (info.tls_exit) {
                            case GuestThreadTlsExit::ThreadDetach:
                                loader_ptr->notify_current_thread_exit();
                                break;
                            case GuestThreadTlsExit::ProcessDetach:
                                // Drops the thread's DLL_THREAD_DETACH for a deferred module;
                                // anything else attached on the thread detaches as usual.
                                (void)loader_ptr->run_process_detach_on_current_thread(module_handle);
                                loader_ptr->notify_current_thread_exit();
                                break;
                            case GuestThreadTlsExit::None:
                                loader_ptr->discard_current_thread_exit();
                                break;
                        }
                    }

                    if (anchored && hooks.on_finish != nullptr) {
                        hooks.on_finish(hooks.context, info);
                    }
                    // X4: the embedder's tls_exit hook arms the guest-callback anchor for the exit phase
                    // of a thread that does not own the guest's exit (FLS callbacks, the static-TLS
                    // DLL_THREAD_DETACH callbacks above, its DllMain(DLL_THREAD_DETACH) calls in on_finish).
                    exec::arm_guest_callback_anchor(false);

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
                            // info.exit_code: the entry's return value or ExitThread's code, unless the
                            // tls_exit hook replaced it (X13).
                            worker_thread->mark_finished(GuestThreadState::Completed, info.exit_code, 0u);
                        }
                    } else {
                        worker_thread->mark_finished(
                            GuestThreadState::Faulted, 0ULL, seh_res.error().os_code);
                    }
                };

            if (stack_reserve == 0u && !desc.create_suspended) {
                inserted_it->second.os_thread = HostThread{std::thread(std::move(body))};
            } else {
                // ADR-061 item 6: an OS thread whose stack reservation is exactly the guest's
                // (0: the host default); created suspended when the guest asked for that.
                using Body = decltype(body);
                auto heap_body = std::make_unique<Body>(std::move(body));
                unsigned os_id = 0u;
                const unsigned flags = (stack_reserve != 0u ? STACK_SIZE_PARAM_IS_A_RESERVATION : 0u) |
                                       (desc.create_suspended ? CREATE_SUSPENDED : 0u);
                const std::uintptr_t h = _beginthreadex(
                    nullptr, static_cast<unsigned>(stack_reserve), &run_thread_body<Body>, heap_body.get(),
                    flags, &os_id);
                if (h == 0u) {
                    throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
                }
                (void)heap_body.release();  // owned by the new thread
                inserted_it->second.os_thread = HostThread{reinterpret_cast<void*>(h), os_id};
            }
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
        HostThread to_join{};
        {
            std::unique_lock lock{mutex_};
            const auto it = threads_.find(target->thread_id().value());
            if (it != threads_.end() &&
                it->second.os_thread.joinable() &&
                !it->second.os_thread.is_current()) {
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
                !entry.os_thread.is_current()) {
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
