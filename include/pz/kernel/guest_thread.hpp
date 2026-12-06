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

// Which static-TLS callbacks a guest thread receives when it ends (WP-E3, W2A-6/W2A-9).
enum class GuestThreadTlsExit : std::uint8_t {
    ThreadDetach,   // DLL_THREAD_DETACH (an ordinary thread exit)
    ProcessDetach,  // DLL_PROCESS_DETACH of the thread's module (the thread that ends the process)
    None,           // nothing: a native process would have killed the thread, or it ended fatally
};

// How an anchored guest thread ended (ADR-055).
struct GuestThreadExitInfo {
    bool faulted{false};
    std::uint32_t seh_code{0};  // Not `exception_code`: <excpt.h> defines that as a macro.
    std::uint64_t exit_code{0};
    bool ended_by_exit_path{false};  // GuestThreadManager::exit_current_thread() was used.
    // What the thread received (set before on_finish runs).
    GuestThreadTlsExit tls_exit{GuestThreadTlsExit::ThreadDetach};
};

// Optional per-thread hooks for anchored guest threads. All hooks run on the guest thread.
struct GuestThreadHooks {
    void* context{nullptr};
    // Before static-TLS initialization and before any guest code runs on the thread.
    void (*on_start)(void* context) noexcept {nullptr};
    // After on_start, before static-TLS initialization: the embedder's per-thread initialization
    // that natively precedes the loader's TLS callbacks (DLL_PROCESS_ATTACH / DLL_THREAD_ATTACH of
    // the DLLs it maps itself). A nonzero status ends the thread as faulted with that status
    // before any TLS callback or the entry point runs (natively: a DLL initialization failure).
    // nullptr = nothing to do (unchanged behaviour).
    std::uint32_t (*on_init)(void* context) noexcept {nullptr};
    // After the static-TLS detach callbacks, before the module lease is released and waiters are
    // signalled. Runs for normal returns, faults and the exit path alike.
    void (*on_finish)(void* context, const GuestThreadExitInfo& info) noexcept {nullptr};
    // After the entry point ended (any way) and before any static-TLS detach callback: runs the
    // embedder's per-thread exit work that natively precedes the loader's TLS callbacks (FLS
    // callbacks) and decides which TLS callbacks the thread receives. nullptr = ThreadDetach.
    // X13: it may replace info.exit_code - the thread's exit code (GetExitCodeThread) when it ends
    // normally; natively ExitThread inside an FLS callback of a thread's exit starts that exit over
    // with the new code.
    GuestThreadTlsExit (*tls_exit)(void* context, GuestThreadExitInfo& info) noexcept {nullptr};
    // Consulted from the thread's top-level SEH filter before the fault is recorded. Receives
    // an EXCEPTION_POINTERS*; returning -1 (EXCEPTION_CONTINUE_EXECUTION) resumes the guest,
    // anything else lets the fault end the thread.
    std::int32_t (*fault_filter)(void* context, void* exception_pointers) noexcept {nullptr};
};

struct GuestThreadDesc {
    exec::ModuleHandle module{};
    core::GuestVirtAddr entry_point{0};
    std::uint64_t arg0{0};
    std::uint64_t arg1{0};
    std::string debug_name{};
    // ADR-055: run the entry point under an exit anchor so exit_current_thread() can end the
    // thread without unwinding guest frames. Hooks are only honoured for anchored threads.
    bool anchored_exit{false};
    // WP-E3 (W2A-6): the thread's first static-TLS initialization delivers the module's deferred
    // DLL_PROCESS_ATTACH (ModuleLoadOptions::defer_process_tls_callbacks) instead of
    // DLL_THREAD_ATTACH - the guest main thread, as natively. Anchored threads only.
    bool tls_process_attach{false};
    GuestThreadHooks hooks{};
    // Stack reservation of the host thread in bytes (ADR-061 item 6). 0 = the host default
    // (std::thread, unchanged M1-M10 behaviour); otherwise the OS thread is created with exactly
    // this reservation (STACK_SIZE_PARAM_IS_A_RESERVATION). Must not exceed kMaxGuestStackReserve.
    std::uint64_t stack_reserve{0};
    // Private runtime (ADR-062): entry_point is a host trampoline owned by the runtime
    // (not a guest address inside `module`). Only honoured for anchored threads; `module` is still
    // leased and its static TLS initialized. Default false: unchanged behaviour.
    bool host_trampoline_entry{false};
    // The OS thread is created suspended (CREATE_SUSPENDED, as the guest asked for); it starts
    // when the guest resumes it through its thread handle (ResumeThread). Default false.
    bool create_suspended{false};
};

// Upper bound accepted for GuestThreadDesc::stack_reserve (1 GiB).
inline constexpr std::uint64_t kMaxGuestStackReserve = 1ULL << 30;

// Host thread of a managed guest thread: a std::thread (default stack) or a raw OS thread
// created with an explicit stack reservation. Mirrors the parts of the std::thread interface
// the manager uses.
class HostThread {
public:
    HostThread() noexcept = default;
    explicit HostThread(std::thread t) noexcept : std_(std::move(t)) {}
    HostThread(void* handle, std::uint32_t id) noexcept : handle_(handle), id_(id) {}
    HostThread(HostThread&& o) noexcept;
    HostThread& operator=(HostThread&& o) noexcept;
    HostThread(const HostThread&) = delete;
    HostThread& operator=(const HostThread&) = delete;
    ~HostThread();

    [[nodiscard]] bool joinable() const noexcept { return std_.joinable() || handle_ != nullptr; }
    [[nodiscard]] bool is_current() const noexcept;
    [[nodiscard]] void* native_handle() noexcept;
    void join() noexcept;
    void detach() noexcept;

private:
    std::thread std_{};
    void* handle_{nullptr};
    std::uint32_t id_{0};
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

    // ADR-055 non-returning guest-thread exit path. On an anchored guest thread this resumes
    // the thread's host base frame without unwinding guest frames (no guest destructors,
    // __finally blocks or exception filters run), after which the manager performs the same
    // bookkeeping as a normal return (DLL_THREAD_DETACH, hooks, lease release, exit code,
    // waiter signalling). Callers must not hold locks or live host RAII objects on the stack.
    // On a thread without an anchor it raises the non-continuable exception
    // kUnanchoredExitExceptionCode, which the nearest SEH guard reports as a fault.
    // X4: inside a guest callback that runs under a guest-callback anchor (exec/static_tls.hpp: the
    // thread-exit phase of a thread that does not own the guest's exit, the static-TLS and DllMain
    // attach calls) that anchor is the innermost one: the callback ends there, its invoker cleans up and
    // runs no further guest callback of the phase, and the thread ends after it.
    static constexpr std::uint32_t kUnanchoredExitExceptionCode = 0xE0505A45u;
    [[noreturn]] static void exit_current_thread(std::uint64_t exit_code) noexcept;
    // True when exit_current_thread() can end the calling thread (an ADR-055 anchor, or a running
    // anchored guest callback).
    [[nodiscard]] static bool current_thread_has_exit_anchor() noexcept;
    // X9 (V3A-14): where guest execution starts on the calling thread's stack - the stack pointer its
    // innermost anchor captured (the ADR-055 exit anchor taken just before the entry point is called, or a
    // running guest-callback anchor). Every frame at or above it is the host's (the frames the exception
    // dispatcher walks to reach the host's guard); the guest runs below it. 0 without an anchor.
    [[nodiscard]] static std::uintptr_t current_thread_guest_stack_top() noexcept;

    // Duplicates the host OS thread handle of a live managed thread (waitable, SYNCHRONIZE |
    // THREAD_QUERY_LIMITED_INFORMATION semantics of the original). The caller owns the result
    // and must CloseHandle it.
    [[nodiscard]] core::Result<void*> duplicate_host_thread_handle(GuestThreadId thread_id) noexcept;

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
        HostThread os_thread{};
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
