// SPDX-License-Identifier: GPL-3.0-or-later
// Private runtime (ADR-062): cancellable lock acquisition, thread-pool work (run as guest threads), the
// INIT_ONCE family and cancellable blocking I/O of the private runtime.
#include "private_internal.hpp"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <new>
#include <unordered_map>
#include <unordered_set>

#include "pz/abi/private_runtime_diagnostics.hpp"
#include "pz/kernel/guest_thread.hpp"

#if defined(__SANITIZE_ADDRESS__)
extern "C" void __asan_handle_no_return(void);
#endif

namespace pz::abi::detail::priv {

namespace {

constexpr std::uint32_t kStatusInvalidParameter = 0xC000000Du;
constexpr std::uint32_t kStatusAccessViolation = 0xC0000005u;
constexpr std::uint32_t kStatusInvalidParameter2 = 0xC00000F0u;
constexpr std::uint32_t kStatusInvalidParameter3 = 0xC00000F1u;

bool anchored_guest_thread() noexcept {
    return current_runtime() != nullptr && kernel::GuestThreadManager::current_thread_has_exit_anchor();
}

// WaitOnAddress / WakeByAddress* (kernelbase, Windows 8+), resolved once.
using WaitOnAddressFn = BOOL(WINAPI*)(volatile VOID*, PVOID, SIZE_T, DWORD);
using WakeByAddressFn = void(WINAPI*)(PVOID);

struct AddressWaitApi {
    WaitOnAddressFn wait{nullptr};
    WakeByAddressFn wake_all{nullptr};
    WakeByAddressFn wake_single{nullptr};
};

const AddressWaitApi& address_wait_api() noexcept {
    static const AddressWaitApi api = [] {
        AddressWaitApi a{};
        if (const HMODULE kb = ::GetModuleHandleW(L"kernelbase.dll"); kb != nullptr) {
            a.wait = reinterpret_cast<WaitOnAddressFn>(::GetProcAddress(kb, "WaitOnAddress"));
            a.wake_all = reinterpret_cast<WakeByAddressFn>(::GetProcAddress(kb, "WakeByAddressAll"));
            a.wake_single = reinterpret_cast<WakeByAddressFn>(::GetProcAddress(kb, "WakeByAddressSingle"));
        }
        return a;
    }();
    return api;
}

}  // namespace

// ---- The exit owner's unwind anchor (V3B-2) ------------------------------------------------------------------
// Natively ExitProcess kills every other thread before the exiting thread runs its FLS callbacks and the
// DLL_PROCESS_DETACH notifications; a lock one of the killed threads held can never be acquired again, and the
// loader ends the process at once when the exiting thread waits for it (the pending exit status stands). Here
// those phases run on the exit owner after its guest frames were left (no ADR-055 anchor), so each phase gets
// an anchor of its own: a blocking primitive that the exit owner can never be granted abandons the phase
// through it. Only POD state lives here (the context is restored without unwinding, as for the ADR-055 anchor).

namespace {

struct alignas(16) OwnerAnchor {
    CONTEXT context;
    volatile LONG taken;
};

thread_local OwnerAnchor* t_owner_anchor = nullptr;
thread_local const char* t_owner_phase = nullptr;

// Bound for a thread that never reaches a cancellation point (it is stranded and the host quarantined anyway;
// natively it is dead, so the lock it holds is orphaned as well).
constexpr ULONGLONG kOwnerGraceMs = 250u;

__declspec(noinline) bool run_owner_phase_pod(void (*fn)(void*) noexcept, void* arg, OwnerAnchor* anchor) noexcept {
    anchor->taken = 0;
    t_owner_anchor = anchor;
    RtlCaptureContext(&t_owner_anchor->context);
    OwnerAnchor* const resumed = t_owner_anchor;  // after a restore only thread-local state is read
    if (resumed != nullptr && resumed->taken != 0) {
        t_owner_anchor = nullptr;
        return true;
    }
    fn(arg);
    t_owner_anchor = nullptr;
    return false;
}

bool exit_owner_phase_active() noexcept {
    return t_owner_anchor != nullptr;
}

}  // namespace

bool run_exit_owner_phase(GuestRuntime& rt, const char* phase, void (*fn)(void*) noexcept, void* arg) noexcept {
    (void)rt;
    if (t_owner_anchor != nullptr) {
        fn(arg);  // nested: the outer phase's anchor applies
        return false;
    }
    OwnerAnchor anchor{};
    t_owner_phase = phase;
    const bool abandoned = run_owner_phase_pod(fn, arg, &anchor);
    t_owner_phase = nullptr;
    return abandoned;
}

namespace {

// A blocking primitive of the exit owner inside an anchored exit phase could not be satisfied. Once exit was
// signalled and every other guest thread has ended (or `waited_ms` exceeded the grace bound), it never can be:
// the guest process ends here - no further guest callback, destructor or module entry point runs (the
// fatal-end rule), the recorded exit status is unchanged, and the event is a diagnostic. Otherwise returns.
// Call with no lock held and nothing queued.
bool exit_owner_cannot_proceed(ULONGLONG waited_ms, bool* others_ended) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || t_owner_anchor == nullptr || !rt->exit_requested()) {
        return false;
    }
    *others_ended = rt->threads == nullptr || rt->threads->active_thread_count() <= 1u;
    return *others_ended || waited_ms >= kOwnerGraceMs;
}

// `unsatisfiable_wait` names the two kinds of primitive (measured natively, X8 follow-up): a lock a thread that
// ended still holds ends a native process with its exit code (false); a wait only another thread could complete -
// a condition variable, an INIT_ONCE initialization - makes a native process wait for ever (true). The guest ends
// in both cases; the line says which one it was.
[[noreturn]] void exit_owner_abandon(const char* what, bool others_ended, bool unsatisfiable_wait) noexcept {
    GuestRuntime* const rt = current_runtime();
    OwnerAnchor* const anchor = t_owner_anchor;
    const char* const phase = t_owner_phase != nullptr ? t_owner_phase : "the exit";
    const char* const bound = others_ended ? "" : " [grace bound]";
    char line[352];
    if (unsatisfiable_wait) {
        (void)std::snprintf(line, sizeof(line),
                            "exit: the exiting thread waits on %s that no remaining thread can complete, "
                            "during %s; the guest process ends with its recorded status "
                            "(a native process waits for ever here)%s",
                            what, phase, bound);
    } else {
        (void)std::snprintf(line, sizeof(line),
                            "exit: %s held by a thread that ended can never be acquired by the exiting thread "
                            "during %s; the guest process ends with its recorded status (as natively)%s",
                            what, phase, bound);
    }
    rt->append_debug_log(line);
    rt->fatal_end.store(true, std::memory_order_release);
    anchor->taken = 1;
#if defined(__SANITIZE_ADDRESS__)
    __asan_handle_no_return();
#endif
    RtlRestoreContext(&anchor->context, nullptr);
    std::abort();  // unreachable
}

void exit_owner_blocked(const char* what, ULONGLONG waited_ms, bool unsatisfiable_wait) noexcept {
    bool others_ended = false;
    if (exit_owner_cannot_proceed(waited_ms, &others_ended)) {
        exit_owner_abandon(what, others_ended, unsatisfiable_wait);
    }
}

}  // namespace

bool exit_owner_phase_running() noexcept {
    return t_owner_anchor != nullptr;
}

// X11: an exit path the exit owner takes inside an anchored exit phase. Measured natively (m11_x8_app `xe`, 5 runs
// per cell): exit, _exit, quick_exit, ExitProcess and TerminateProcess inside the exiting thread's FLS callbacks or
// the EXE's static-TLS DLL_PROCESS_DETACH callback end the process at once - no further FLS callback, TLS callback
// or exit handler runs. The phase ends through its anchor as an abandoned one does; the caller recorded the status.
[[noreturn]] void end_exit_owner_phase(const char* cause) noexcept {
    GuestRuntime* const rt = current_runtime();
    OwnerAnchor* const anchor = t_owner_anchor;
    if (rt == nullptr || anchor == nullptr) {
        std::abort();  // precondition violated: no exit-owner phase runs on this thread
    }
    char line[256];
    (void)std::snprintf(line, sizeof(line),
                        "exit: %s by the exiting thread during %s ends the guest process at once "
                        "(as natively); nothing further runs",
                        cause != nullptr ? cause : "an exit path taken",
                        t_owner_phase != nullptr ? t_owner_phase : "the exit");
    rt->append_debug_log(line);
    rt->fatal_end.store(true, std::memory_order_release);
    anchor->taken = 1;
#if defined(__SANITIZE_ADDRESS__)
    __asan_handle_no_return();
#endif
    RtlRestoreContext(&anchor->context, nullptr);
    std::abort();  // unreachable
}

// ---- Cancellable lock acquisition (ADR-061 item 5 / W2A-5) and the contended wait (X8) ----------------------
// A guest thread blocked on a lock of its private runtime must still end when the guest process exits
// (natively it is killed). Every acquisition is a cancellation point; the uncontended path is one Try*.
//
// Contended wait (X8). Before X8 a contended guest thread polled the lock (Try*, then SwitchToThread, then
// Sleep(1)). A thread that holds a lock almost continuously and re-takes it at once (the UCRT locale lock in
// a std::locale loop) starved the polling thread: it was rarely runnable at the instant the lock was free
// (measured on msvc-asan: the guest's main thread waited > 5 s at exit for the locale lock held by a live,
// progressing worker; rtmatrix case locale_worker_exit timed out in 6 of 200 runs). Natively the waiter is
// queued in the lock and woken by the release.
//
// Design: the lock's native storage is used as it is natively (Try*, native release); its contents are never
// read for bookkeeping, so a forged, stale or re-initialised lock is just a key. A contended waiter registers a
// LockWaiter (on its own stack) in a host-side table sharded by the lock's address, re-tries the Try* AFTER
// registering, and sleeps on its own `signalled` word (WaitOnAddress) in bounded slices, keeping the
// cancellation checks between slices. The release wrappers (LeaveCriticalSection, ReleaseSRWLock*) perform the
// native release and then ONE atomic read of the shard's waiter count; only when it is non-zero do they take the
// shard lock and signal a registered waiter of that address. Ordering (Dekker): the waiter's registration
// (locked increment) precedes its Try*, the releaser's native release (a locked instruction on x86-64) precedes
// its read of the count, so either the waiter's Try* sees the release or the releaser sees the waiter.
// The woken waiter re-tries; another thread may take the lock first (barging, as natively since Windows Vista)
// and its release wakes again. A release signals the first waiter of the address that is not already signalled
// (and, when that one waits for shared ownership, every other unsignalled shared waiter) - unless a waiter of the
// address was signalled and has not re-tried yet: its re-try comes after this release, so it observes it. A
// signalled waiter that leaves without the lock (cancelled at exit, the exit owner's abandon) passes the wake on.
// Initialize* of a registered address signals all of its waiters (re-initialised storage). The table is
// host-process-wide but holds only nodes of threads that are inside a contended acquisition: every way out of
// the wait (acquired, cancelled, abandoned) unregisters first.
namespace {

constexpr DWORD kLockSliceMs = 100u;
constexpr std::size_t kLockShards = 64u;
// Bounded spin before registering (and before going back to sleep after a wake that lost the race): a lock
// held briefly is usually free again within a few hundred cycles, as with a critical section's spin count.
constexpr unsigned kLockSpinTries = 32u;

struct LockWaiter {
    const void* lock{nullptr};
    LockWaiter* prev{nullptr};
    LockWaiter* next{nullptr};
    std::uint32_t signalled{0};  // 1: a release (or Initialize*) signalled this waiter; written under the shard lock
    bool shared{false};          // waits for shared ownership of an SRW lock
};

struct LockShard {
    SRWLOCK lock = SRWLOCK_INIT;
    LockWaiter* head{nullptr};
    LockWaiter* tail{nullptr};
    std::atomic<std::uint32_t> waiters{0};  // registered nodes; read without the shard lock by every release
    std::byte pad[36]{};                    // one cache line per shard
};
static_assert(sizeof(LockShard) == 64u);

LockShard g_lock_shards[kLockShards];

LockShard& lock_shard(const void* lock) noexcept {
    const auto v = reinterpret_cast<std::uintptr_t>(lock);
    return g_lock_shards[((v >> 3u) ^ (v >> 12u)) % kLockShards];
}

std::atomic_ref<std::uint32_t> lock_signalled(LockWaiter& w) noexcept {
    return std::atomic_ref<std::uint32_t>{w.signalled};
}

// Under s.lock: signals `w` (the waiter cannot leave the table before the shard lock is released).
void lock_signal(LockWaiter& w) noexcept {
    lock_signalled(w).store(1u, std::memory_order_release);
    if (const AddressWaitApi& api = address_wait_api(); api.wake_single != nullptr) {
        api.wake_single(&w.signalled);
    }
}

// Under s.lock: the wake of one release of `lock` (see the design note above).
void lock_wake_locked(LockShard& s, const void* lock) noexcept {
    LockWaiter* first = nullptr;
    for (LockWaiter* w = s.head; w != nullptr; w = w->next) {
        if (w->lock != lock) {
            continue;
        }
        if (lock_signalled(*w).load(std::memory_order_acquire) != 0u) {
            return;  // a woken waiter has not re-tried yet; its re-try observes this release
        }
        if (first == nullptr) {
            first = w;
        }
    }
    if (first == nullptr) {
        return;
    }
    lock_signal(*first);
    if (first->shared) {
        for (LockWaiter* w = first->next; w != nullptr; w = w->next) {
            if (w->lock == lock && w->shared) {
                lock_signal(*w);
            }
        }
    }
}

enum class LockWake : std::uint8_t { Release, All };

__declspec(noinline) void lock_wake_slow(LockShard& s, const void* lock, LockWake kind) noexcept {
    const DWORD saved_error = ::GetLastError();
    ::AcquireSRWLockExclusive(&s.lock);
    if (kind == LockWake::All) {
        for (LockWaiter* w = s.head; w != nullptr; w = w->next) {
            if (w->lock == lock) {
                lock_signal(*w);
            }
        }
    } else {
        lock_wake_locked(s, lock);
    }
    ::ReleaseSRWLockExclusive(&s.lock);
    ::SetLastError(saved_error);
}

// After the native release (or initialisation) of `lock`: one atomic read when nobody is registered in its shard.
void lock_wake(const void* lock, LockWake kind) noexcept {
#if !defined(_M_X64) && !defined(__x86_64__)
    std::atomic_thread_fence(std::memory_order_seq_cst);  // elsewhere the native release need not be a full barrier
#endif
    LockShard& s = lock_shard(lock);
    if (s.waiters.load(std::memory_order_seq_cst) == 0u) {
        return;
    }
    lock_wake_slow(s, lock, kind);
}

void lock_register(LockShard& s, LockWaiter& w) noexcept {
    ::AcquireSRWLockExclusive(&s.lock);
    w.prev = s.tail;
    w.next = nullptr;
    if (s.tail != nullptr) {
        s.tail->next = &w;
    } else {
        s.head = &w;
    }
    s.tail = &w;
    (void)s.waiters.fetch_add(1u, std::memory_order_seq_cst);
    ::ReleaseSRWLockExclusive(&s.lock);
}

// `acquired`: the waiter leaves holding the lock. Otherwise a wake it received is passed on.
void lock_unregister(LockShard& s, LockWaiter& w, bool acquired) noexcept {
    ::AcquireSRWLockExclusive(&s.lock);
    (w.prev != nullptr ? w.prev->next : s.head) = w.next;
    (w.next != nullptr ? w.next->prev : s.tail) = w.prev;
    w.prev = nullptr;
    w.next = nullptr;
    (void)s.waiters.fetch_sub(1u, std::memory_order_seq_cst);
    if (!acquired && lock_signalled(w).load(std::memory_order_acquire) != 0u) {
        lock_wake_locked(s, w.lock);
    }
    ::ReleaseSRWLockExclusive(&s.lock);
}

template <typename TryFn>
bool lock_spin(TryFn& try_fn) noexcept {
    unsigned pause = 1u;
    for (unsigned i = 0; i < kLockSpinTries; ++i) {
        for (unsigned p = 0; p < pause; ++p) {
            YieldProcessor();
        }
        if (pause < 64u) {
            pause *= 2u;
        }
        if (try_fn()) {
            return true;
        }
    }
    return false;
}

// The contended wait of an anchored guest thread or of the exit owner inside an anchored exit phase.
template <typename TryFn>
void lock_wait(GuestRuntime& rt, const void* lock, bool shared, const char* what, bool owner_phase,
               TryFn& try_fn) noexcept {
    if (lock_spin(try_fn)) {
        return;
    }
    if (rt.priv != nullptr) {
        rt.priv->contended_lock_waits.fetch_add(1u, std::memory_order_relaxed);
    }
    struct LastErrorKeeper {  // the wait's own calls (WaitOnAddress timeouts) must not leak into the guest
        DWORD saved = ::GetLastError();
        ~LastErrorKeeper() { ::SetLastError(saved); }
    } const keep_last_error{};
    const AddressWaitApi& api = address_wait_api();
    LockShard& s = lock_shard(lock);
    LockWaiter w{};
    w.lock = lock;
    w.shared = shared;
    lock_register(s, w);
    const ULONGLONG start = ::GetTickCount64();
    for (;;) {
        // Reset before the Try*: a signal from here on wakes the sleep below (the Try*'s locked instruction
        // orders this store before it).
        lock_signalled(w).store(0u, std::memory_order_relaxed);
        if (try_fn()) {
            lock_unregister(s, w, true);
            return;
        }
        if (owner_phase) {
            bool others_ended = false;
            if (exit_owner_cannot_proceed(::GetTickCount64() - start, &others_ended)) {
                lock_unregister(s, w, false);
                exit_owner_abandon(what, others_ended, false);
            }
        } else if (rt.exit_requested()) {
            lock_unregister(s, w, false);
            exit_thread_if_cancelled();
            lock_register(s, w);  // not cancelled (the thread is not ended by this exit): keep waiting
            continue;
        }
        if (api.wait != nullptr) {
            std::uint32_t unsignalled = 0u;
            (void)marked_wait_on_address(api.wait, &w.signalled, &unsignalled, sizeof(unsignalled), kLockSliceMs);
            if (lock_signalled(w).load(std::memory_order_acquire) != 0u && lock_spin(try_fn)) {
                lock_unregister(s, w, true);
                return;
            }
        } else {
            (void)marked_sleep(1u, FALSE);
        }
    }
}

template <typename TryFn, typename BlockFn>
void cancellable_acquire(const void* lock, bool shared, const char* what, TryFn&& try_fn, BlockFn&& block_fn) noexcept {
    GuestRuntime* const rt = current_runtime();
    // Every acquisition is a cancellation point, contended or not (V3B-8): a thread looping over
    // uncontended lock/unlock still ends at exit. Checked before taking, never while holding what was taken.
    if (rt != nullptr && rt->exit_requested()) {
        exit_thread_if_cancelled();
    }
    if (try_fn()) {
        return;
    }
    if (rt != nullptr && exit_owner_phase_active()) {
        // The exit owner in an anchored exit phase (V3B-2): a lock that can never be granted ends the guest.
        lock_wait(*rt, lock, shared, what, true, try_fn);
        return;
    }
    if (rt == nullptr || !kernel::GuestThreadManager::current_thread_has_exit_anchor()) {
        block_fn();
        return;
    }
    lock_wait(*rt, lock, shared, what, false, try_fn);
}

}  // namespace

void WINAPI p_EnterCriticalSection(LPCRITICAL_SECTION cs) noexcept {
    cancellable_acquire(cs, false, "a critical section",
                        [cs]() noexcept { return ::TryEnterCriticalSection(cs) != FALSE; },
                        [cs]() noexcept { ::EnterCriticalSection(cs); });
}

void WINAPI p_AcquireSRWLockExclusive(PSRWLOCK l) noexcept {
    cancellable_acquire(l, false, "an SRW lock (exclusive)",
                        [l]() noexcept { return ::TryAcquireSRWLockExclusive(l) != FALSE; },
                        [l]() noexcept { ::AcquireSRWLockExclusive(l); });
}

void WINAPI p_AcquireSRWLockShared(PSRWLOCK l) noexcept {
    cancellable_acquire(l, true, "an SRW lock (shared)",
                        [l]() noexcept { return ::TryAcquireSRWLockShared(l) != FALSE; },
                        [l]() noexcept { ::AcquireSRWLockShared(l); });
}

// A recursive LeaveCriticalSection that does not release the section still reads the count (and may signal a
// waiter, which re-tries and sleeps again): the section's storage is not read to tell the two apart.
void WINAPI p_LeaveCriticalSection(LPCRITICAL_SECTION cs) noexcept {
    ::LeaveCriticalSection(cs);
    lock_wake(cs, LockWake::Release);
}

void WINAPI p_ReleaseSRWLockExclusive(PSRWLOCK l) noexcept {
    ::ReleaseSRWLockExclusive(l);
    lock_wake(l, LockWake::Release);
}

void WINAPI p_ReleaseSRWLockShared(PSRWLOCK l) noexcept {
    ::ReleaseSRWLockShared(l);
    lock_wake(l, LockWake::Release);
}

void WINAPI p_InitializeCriticalSection(LPCRITICAL_SECTION cs) noexcept {
    ::InitializeCriticalSection(cs);
    lock_wake(cs, LockWake::All);
}

BOOL WINAPI p_InitializeCriticalSectionAndSpinCount(LPCRITICAL_SECTION cs, DWORD spin) noexcept {
    const BOOL ok = ::InitializeCriticalSectionAndSpinCount(cs, spin);
    lock_wake(cs, LockWake::All);
    return ok;
}

BOOL WINAPI p_InitializeCriticalSectionEx(LPCRITICAL_SECTION cs, DWORD spin, DWORD flags) noexcept {
    const BOOL ok = ::InitializeCriticalSectionEx(cs, spin, flags);
    lock_wake(cs, LockWake::All);
    return ok;
}

void WINAPI p_InitializeSRWLock(PSRWLOCK l) noexcept {
    ::InitializeSRWLock(l);
    lock_wake(l, LockWake::All);
}

std::size_t lock_waiters_registered() noexcept {
    std::size_t n = 0;
    for (LockShard& s : g_lock_shards) {
        n += s.waiters.load(std::memory_order_acquire);
    }
    return n;
}

// ---- Thread-pool objects that were never issued (V3A-1 / V3A-2) -----------------------------------------------
// The value is never dereferenced. Natively (measured on this machine, Windows 11, release /MD guest) the
// thread-pool functions raise in the calling thread: STATUS_INVALID_PARAMETER for a readable block that is not
// a live object of the right kind (forged in the process's own memory, closed, of another kind), and an
// access violation for an address the process cannot read (a value of another process); NULL raises
// STATUS_INVALID_PARAMETER in the work and timer functions and an access violation in the wait functions.

namespace {

void note_tp_refusal(std::string_view function, const void* value, std::uint32_t code) noexcept {
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        char why[192];
        (void)std::snprintf(why, sizeof(why),
                            "thread-pool object 0x%llX was not issued to this guest or is closed; "
                            "exception 0x%08X raised in the guest",
                            static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(value)), code);
        rt->record_refusal(function, why);
    }
}

}  // namespace

bool tp_work_value_known(const void* v) noexcept;  // below

[[noreturn]] void refuse_tp_object(std::string_view function, const void* value, bool null_faults,
                                   bool retired) noexcept {
    // A thread-pool object of this guest of another kind, or a closed one, is readable process memory.
    retired = retired || (value != nullptr && (tp_work_value_known(value) || tp_obj_value_known(value)));
    std::uint32_t code = kStatusInvalidParameter;
    if (value == nullptr) {
        code = null_faults ? kStatusAccessViolation : kStatusInvalidParameter;
    } else if (!retired && !guest_memory_range(value, sizeof(void*), GuestRangeUse::Query, nullptr, nullptr)) {
        code = kStatusAccessViolation;
    }
    note_tp_refusal(function, value, code);
    // Nothing with a destructor is live here: the guest's own handlers may unwind this frame.
    ULONG_PTR args[2] = {0u, reinterpret_cast<ULONG_PTR>(value)};
    for (;;) {
        ::RaiseException(code, EXCEPTION_NONCONTINUABLE, code == kStatusAccessViolation ? 2u : 0u,
                         code == kStatusAccessViolation ? args : nullptr);
    }
}

// ---- Persistent thread-pool workers (T4-1) -------------------------------------------------------------------------
// Natively a thread-pool thread outlives the callbacks it runs and is killed at process exit: it runs no
// thread_local destructor, no DLL_THREAD_DETACH and no FLS callback. Work, timer and wait callbacks therefore run
// on persistent guest worker threads. A worker gets DLL_THREAD_ATTACH once, when it is created; between tasks it
// idles in a cancellable wait, so the guest's exit ends it like a natively killed thread (hook_tls_exit: a thread
// still running when the process ended). When a task is submitted and no worker is idle another one is created,
// so a task that blocks on another task never starves the pool, up to kMaxPoolWorkers (the default maximum of the
// Windows thread pool); at the cap the task waits in the queue for a free worker and a refusal is recorded.
// The pool belongs to the active guest; release_private_sync_state resets it after every guest thread ended.

namespace {

constexpr std::size_t kMaxPoolWorkers = 500u;

struct PoolTask {
    TpTaskFn fn{nullptr};
    std::uint64_t arg{0};
    std::uint64_t arg2{0};
    // V3A-11: cancelled while queued (WaitForThreadpoolWorkCallbacks(fCancelPendingCallbacks=TRUE)). The entry
    // stays in the queue with the semaphore count released for it, so the worker that takes it does exactly
    // what it does after a task that ran: it runs nothing and becomes idle once. fn / arg are never used again.
    bool cancelled{false};
};

struct TpPool {
    std::mutex m;
    const GuestRuntime* owner{nullptr};
    std::deque<PoolTask> queue;
    std::size_t workers{0};   // created and not known to have ended
    std::size_t idle{0};      // workers waiting for a task that no submit has claimed yet
    HANDLE available{nullptr};  // semaphore: one count per queued task
};

TpPool& tp_pool() noexcept {
    static TpPool p;
    return p;
}

// The worker's loop. Not noexcept, and nothing with a destructor is live across the task (guest code): guest
// exceptions and the exit unwind pass through unchanged. Never returns normally while the guest runs.
std::uint64_t tp_pool_worker(std::uint64_t, std::uint64_t) {
    TpPool& p = tp_pool();
    for (;;) {
        void* h[1] = {nullptr};
        {
            std::lock_guard lock{p.m};
            h[0] = p.available;
        }
        if (cancellable_wait(h, 1u, false, INFINITE, false) != WAIT_OBJECT_0) {
            (void)marked_sleep(1u, FALSE);  // the wait failed (not expected): retry without spinning
            continue;
        }
        PoolTask t{};
        {
            std::lock_guard lock{p.m};
            if (!p.queue.empty()) {
                t = p.queue.front();
                p.queue.pop_front();
            }
        }
        if (t.fn == nullptr) {
            // The count this worker consumed belonged to a task tp_pool_submit took back (no worker could be
            // created for it). The worker's idle state is unchanged: counting it again would let a later submit
            // claim a worker that does not exist.
            continue;
        }
        if (!t.cancelled) {
            (void)t.fn(t.arg, t.arg2);
        }
        {
            std::lock_guard lock{p.m};
            ++p.idle;
        }
    }
}

}  // namespace

bool tp_pool_submit(GuestRuntime& rt, TpTaskFn fn, std::uint64_t arg, std::string_view what,
                    std::uint64_t arg2) noexcept {
    TpPool& p = tp_pool();
    bool create = false;
    bool capped = false;
    {
        std::lock_guard lock{p.m};
        if (p.owner == nullptr) {
            p.owner = &rt;
        }
        if (p.owner != &rt) {
            return false;  // the pool of an earlier guest was not released (quarantined host)
        }
        if (p.available == nullptr) {
            p.available = ::CreateSemaphoreW(nullptr, 0, LONG_MAX, nullptr);
            if (p.available == nullptr) {
                return false;
            }
        }
        try {
            p.queue.push_back(PoolTask{fn, arg, arg2, false});
        } catch (...) {
            return false;
        }
        if (p.idle > 0u) {
            --p.idle;  // claimed: that worker takes a task
        } else if (p.workers < kMaxPoolWorkers) {
            ++p.workers;
            create = true;
        } else {
            capped = true;
        }
        (void)::ReleaseSemaphore(p.available, 1, nullptr);
    }
    if (capped) {
        rt.record_refusal(what, "thread-pool worker cap (500) reached: the callback waits for a free worker");
        return true;
    }
    if (!create) {
        return true;
    }
    auto t = create_guest_thread(rt, reinterpret_cast<std::uintptr_t>(&tp_pool_worker), 0u, false,
                                 "guest thread-pool worker", 0u, false, /*host_trampoline=*/true);
    if (t.has_value()) {
        // A pool worker is not joinable by the guest; release the handle the runtime issued.
        {
            std::lock_guard lock{rt.handles_mutex};
            rt.issued_handles.erase(t->host_handle);
        }
        (void)::CloseHandle(static_cast<HANDLE>(t->host_handle));
        return true;
    }
    // No worker for this task: take it back unless another worker already took it (then that one runs it) or
    // it was cancelled meanwhile (then its entry stays, as every cancelled entry does, and the caller's count
    // was already given back by the cancellation).
    bool taken_back = false;
    {
        std::lock_guard lock{p.m};
        --p.workers;
        for (auto it = p.queue.begin(); it != p.queue.end(); ++it) {
            if (!it->cancelled && it->fn == fn && it->arg == arg && it->arg2 == arg2) {
                p.queue.erase(it);
                taken_back = true;
                break;
            }
        }
        if (taken_back) {
            // Consume the count released for it (a worker that wakes for it finds the queue short and idles).
            (void)::WaitForSingleObject(p.available, 0u);
        }
    }
    rt.record_refusal(what, "could not start a guest thread-pool worker");
    return !taken_back;
}

namespace {

// V3A-11: marks every queued (not started) task fn(arg, *) cancelled and returns how many. A task a worker
// already took is running or about to run and is not affected. The queue length, the semaphore count and the
// idle accounting are unchanged (see PoolTask::cancelled).
std::size_t tp_pool_cancel(TpTaskFn fn, std::uint64_t arg) noexcept {
    TpPool& p = tp_pool();
    std::size_t n = 0u;
    std::lock_guard lock{p.m};
    for (PoolTask& t : p.queue) {
        if (!t.cancelled && t.fn == fn && t.arg == arg) {
            t.cancelled = true;
            ++n;
        }
    }
    return n;
}

void release_tp_pool() noexcept {
    TpPool& p = tp_pool();
    std::lock_guard lock{p.m};
    p.queue.clear();
    p.workers = 0u;
    p.idle = 0u;
    p.owner = nullptr;
    if (p.available != nullptr) {
        (void)::CloseHandle(p.available);
        p.available = nullptr;
    }
}

}  // namespace

// ---- Thread-pool work items run on the pool's guest threads -------------------------------------------------------
// Every PzTpWork lives on the host heap and is a member of the guest's PrivateRuntimeState::tp_works from
// creation until it is destroyed (or until teardown releases it). st->mutex guards membership and every
// work object's pending / closed / waiters; a value is acted on only after the membership check, under that
// lock. A closed object is destroyed when its last callback and its last waiter have finished.

namespace {

// Values of destroyed work objects of the current guest (bounded; cleared with the guest's state): a value
// used after close raises STATUS_INVALID_PARAMETER as natively (its memory still belongs to the process).
struct RetiredValues {
    static constexpr std::size_t kMax = 4096u;
    std::mutex m;
    std::unordered_set<const void*> values;

    void add(const void* v) noexcept {
        std::lock_guard lock{m};
        if (values.size() >= kMax) {
            values.clear();
        }
        try {
            values.insert(v);
        } catch (...) {
        }
    }
    void remove(const void* v) noexcept {
        std::lock_guard lock{m};
        values.erase(v);
    }
    bool contains(const void* v) noexcept {
        std::lock_guard lock{m};
        return values.contains(v);
    }
    void clear() noexcept {
        std::lock_guard lock{m};
        values.clear();
    }
};

RetiredValues& retired_works() noexcept {
    static RetiredValues r;
    return r;
}

// After the object was removed from st->tp_works (under st->mutex).
void tp_finalize(PzTpWork* w) noexcept {
    if (w->idle != nullptr) {
        (void)::CloseHandle(w->idle);
    }
    retired_works().add(w);
    delete w;
}

// Under st.mutex: removes `w` when it is closed and nothing uses it any more. Returns true when the caller
// must finalize it (after unlocking).
bool tp_release_if_unused(PrivateRuntimeState& st, PzTpWork* w) noexcept {
    if (w->closed && w->pending == 0 && w->waiters == 0) {
        st.tp_works.erase(w);
        return true;
    }
    return false;
}

}  // namespace

bool tp_work_value_known(const void* v) noexcept {
    if (retired_works().contains(v)) {
        return true;
    }
    PrivateRuntimeState* const st = cur();
    if (st == nullptr) {
        return false;
    }
    std::lock_guard lock{st->mutex};
    return st->tp_works.contains(static_cast<PzTpWork*>(const_cast<void*>(v)));
}

namespace {

[[noreturn]] void refuse_work(std::string_view function, PTP_WORK pw) noexcept {
    refuse_tp_object(function, pw, /*null_faults=*/false, retired_works().contains(pw));
}

// Not noexcept, and nothing with a destructor is live around the guest call: guest exceptions and the
// exit unwind pass through this frame unchanged.
std::uint64_t tp_trampoline(std::uint64_t arg, std::uint64_t) {
    auto* const w = reinterpret_cast<PzTpWork*>(arg);
    w->cb(nullptr, w->ctx, reinterpret_cast<PTP_WORK>(w));
    PrivateRuntimeState* const st = cur();
    if (st == nullptr) {
        return 0u;  // released by teardown
    }
    bool del = false;
    {
        std::lock_guard lock{st->mutex};
        if (--w->pending == 0) {
            (void)::SetEvent(w->idle);
        }
        del = tp_release_if_unused(*st, w);
    }
    if (del) {
        tp_finalize(w);
    }
    return 0u;
}

}  // namespace

PTP_WORK WINAPI p_CreateThreadpoolWork(PTP_WORK_CALLBACK cb, PVOID ctx, PTP_CALLBACK_ENVIRON env) noexcept {
    PrivateRuntimeState* const st = cur();
    if (st == nullptr || cb == nullptr) {
        set_err(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    if (env != nullptr) {
        if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
            // Guest memory, never dereferenced.
            rt->record_refusal("CreateThreadpoolWork", "callback environment ignored (guest threads are used)");
        }
    }
    auto* const w = new (std::nothrow) PzTpWork{};
    if (w == nullptr) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    w->cb = cb;
    w->ctx = ctx;
    w->idle = ::CreateEventW(nullptr, TRUE, TRUE, nullptr);
    if (w->idle == nullptr) {
        delete w;
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    bool inserted = false;
    {
        std::lock_guard lock{st->mutex};
        try {
            inserted = st->tp_works.insert(w).second;
        } catch (...) {
        }
    }
    if (!inserted) {
        (void)::CloseHandle(w->idle);
        delete w;
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    retired_works().remove(w);
    return reinterpret_cast<PTP_WORK>(w);
}

void WINAPI p_SubmitThreadpoolWork(PTP_WORK pw) noexcept {
    GuestRuntime* const rt = current_runtime();
    PrivateRuntimeState* const st = state_of(rt);
    auto* const w = reinterpret_cast<PzTpWork*>(pw);
    bool member = false;
    bool saturated = false;
    if (st != nullptr) {
        std::lock_guard lock{st->mutex};
        if (st->tp_works.contains(w) && !w->closed) {
            member = true;
            if (w->pending == LONG_MAX) {
                saturated = true;
            } else if (w->pending++ == 0) {
                (void)::ResetEvent(w->idle);
            }
        }
    }
    if (!member) {
        refuse_work("SubmitThreadpoolWork", pw);
    }
    if (saturated) {
        rt->record_refusal("SubmitThreadpoolWork", "too many outstanding callbacks for one work object");
        return;
    }
    if (rt->priv != nullptr) {
        rt->priv->tp_items.fetch_add(1u, std::memory_order_relaxed);
    }
    if (!tp_pool_submit(*rt, &tp_trampoline, reinterpret_cast<std::uint64_t>(w), "SubmitThreadpoolWork")) {
        bool del = false;
        {
            std::lock_guard lock{st->mutex};
            if (--w->pending == 0) {
                (void)::SetEvent(w->idle);
            }
            del = tp_release_if_unused(*st, w);
        }
        if (del) {
            tp_finalize(w);
        }
    }
}

void WINAPI p_WaitForThreadpoolWorkCallbacks(PTP_WORK pw, BOOL cancel_pending) noexcept {
    PrivateRuntimeState* const st = cur();
    auto* const w = reinterpret_cast<PzTpWork*>(pw);
    HANDLE idle = nullptr;
    if (st != nullptr) {
        std::lock_guard lock{st->mutex};
        if (st->tp_works.contains(w) && !w->closed && w->waiters < LONG_MAX) {
            ++w->waiters;  // keeps the object (and its event) alive while this thread waits
            idle = w->idle;
            if (cancel_pending != FALSE) {
                // V3A-11 (public documentation; measured natively: none of the callbacks that had not started
                // runs after the wait returns): the queued callbacks of this object are cancelled under the lock
                // that guards `pending`, so no submit or completion interleaves; the running ones are waited for.
                // Lock order st->mutex -> pool lock (the pool never takes st->mutex).
                const std::size_t n = tp_pool_cancel(&tp_trampoline, reinterpret_cast<std::uint64_t>(w));
                if (n != 0u) {
                    w->pending -= static_cast<long>(n);
                    if (w->pending == 0) {
                        (void)::SetEvent(w->idle);
                    }
                }
            }
        }
    }
    if (idle == nullptr) {
        refuse_work("WaitForThreadpoolWorkCallbacks", pw);
    }
    void* h[1] = {idle};
    (void)cancellable_wait(h, 1u, false, INFINITE, false);  // a cancelled waiter leaves the object to teardown
    bool del = false;
    {
        std::lock_guard lock{st->mutex};
        --w->waiters;
        del = tp_release_if_unused(*st, w);
    }
    if (del) {
        tp_finalize(w);
    }
}

void WINAPI p_CloseThreadpoolWork(PTP_WORK pw) noexcept {
    PrivateRuntimeState* const st = cur();
    auto* const w = reinterpret_cast<PzTpWork*>(pw);
    bool member = false;
    bool del = false;
    if (st != nullptr) {
        std::lock_guard lock{st->mutex};
        if (st->tp_works.contains(w) && !w->closed) {
            member = true;
            w->closed = true;
            del = tp_release_if_unused(*st, w);
        }
    }
    if (!member) {
        refuse_work("CloseThreadpoolWork", pw);
    }
    if (del) {
        tp_finalize(w);
    }
}

// ---- TrySubmitThreadpoolCallback (V3B-15) ----------------------------------------------------------------------
// One callback(instance, context) on a worker of the guest's pool, as a work item that needs no object: nothing is
// allocated (the callback and its context travel in the pool task), so a task the guest's exit leaves queued
// leaks nothing. The environment is handled as the work functions handle theirs. Natively (measured on this
// machine) a NULL callback raises STATUS_INVALID_PARAMETER in the caller.

namespace {

// Not noexcept, and nothing with a destructor is live around the guest call.
std::uint64_t tp_simple_trampoline(std::uint64_t cb, std::uint64_t ctx) {
    reinterpret_cast<PTP_SIMPLE_CALLBACK>(cb)(nullptr, reinterpret_cast<PVOID>(ctx));
    return 0u;
}

}  // namespace

BOOL WINAPI p_TrySubmitThreadpoolCallback(PTP_SIMPLE_CALLBACK cb, PVOID ctx, PTP_CALLBACK_ENVIRON env) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (cb == nullptr) {
        rt->record_refusal("TrySubmitThreadpoolCallback",
                           "NULL callback: exception 0xC000000D raised in the guest (as natively)");
        for (;;) {
            ::RaiseException(kStatusInvalidParameter, EXCEPTION_NONCONTINUABLE, 0u, nullptr);
        }
    }
    if (env != nullptr) {
        // Guest memory, never dereferenced.
        rt->record_refusal("TrySubmitThreadpoolCallback", "callback environment ignored (guest threads are used)");
    }
    if (rt->priv != nullptr) {
        rt->priv->tp_items.fetch_add(1u, std::memory_order_relaxed);
    }
    if (!tp_pool_submit(*rt, &tp_simple_trampoline, reinterpret_cast<std::uint64_t>(cb), "TrySubmitThreadpoolCallback",
                        reinterpret_cast<std::uint64_t>(ctx))) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);  // no worker could be started (tp_pool_submit recorded the refusal)
        return FALSE;
    }
    return TRUE;
}

void WINAPI p_FreeLibraryWhenCallbackReturns(PTP_CALLBACK_INSTANCE inst, HMODULE) noexcept {
    // Callbacks receive no callback instance (nullptr is the only value issued); the module stays loaded
    // until teardown. Any other value is not an instance of this guest.
    if (inst != nullptr) {
        refuse_tp_object("FreeLibraryWhenCallbackReturns", inst, /*null_faults=*/false, false);
    }
}

// ---- INIT_ONCE (ADR-062 item 7, V3A-4) ---------------------------------------------------------------------------
// The INIT_ONCE is guest memory, touched only through these functions (the static initializer is all-zero).
// Its pointer-sized word: 0 = not started, 1 = synchronous initialization in progress, 3 = asynchronous
// initialization(s) in progress, (context | 2) = done; the context's INIT_ONCE_CTX_RESERVED_BITS low bits are
// zero. Waiting for a synchronous initialization is a cancellation point. Results and error codes follow the
// public documentation, measured natively (tests/m11/m11_x1_tests.cpp, mode "initonce").

namespace {

constexpr std::uintptr_t kOnceMask = (std::uintptr_t{1} << INIT_ONCE_CTX_RESERVED_BITS) - 1u;
constexpr std::uintptr_t kOnceSync = 1u;
constexpr std::uintptr_t kOnceDone = 2u;
constexpr std::uintptr_t kOnceAsync = 3u;
constexpr DWORD kOnceSliceMs = 50u;

std::atomic_ref<std::uintptr_t> once_word(PINIT_ONCE o) noexcept {
    return std::atomic_ref<std::uintptr_t>{*reinterpret_cast<std::uintptr_t*>(&o->Ptr)};
}

void once_wake(PINIT_ONCE o) noexcept {
    if (const auto& api = address_wait_api(); api.wake_all != nullptr) {
        api.wake_all(&o->Ptr);
    }
}

// Blocks while the word still holds `seen` (bounded slices), then lets the exit end a guest thread (or, on the
// exit owner, ends the guest when the initializing thread ended with the exit: V3B-2).
void once_wait(PINIT_ONCE o, std::uintptr_t seen, ULONGLONG start) noexcept {
    if (const auto& api = address_wait_api(); api.wait != nullptr) {
        (void)marked_wait_on_address(api.wait, &o->Ptr, &seen, sizeof(seen), kOnceSliceMs);
    } else {
        (void)marked_sleep(1u, FALSE);
    }
    exit_thread_if_cancelled();
    exit_owner_blocked("an INIT_ONCE initialization", ::GetTickCount64() - start, true);
}

enum class OnceBegin : std::uint8_t { Pending, Done, Failed };

// The shared begin step. Done: *ctx_out is the stored context. Failed: *error is the Win32 error.
OnceBegin once_begin(PINIT_ONCE o, DWORD flags, std::uintptr_t* ctx_out, DWORD* error) noexcept {
    constexpr DWORD kValid = INIT_ONCE_CHECK_ONLY | INIT_ONCE_ASYNC;
    if ((flags & ~kValid) != 0u || flags == kValid) {
        *error = ERROR_INVALID_PARAMETER;
        return OnceBegin::Failed;
    }
    const bool check_only = (flags & INIT_ONCE_CHECK_ONLY) != 0u;
    const bool async = (flags & INIT_ONCE_ASYNC) != 0u;
    auto word = once_word(o);
    const ULONGLONG start = ::GetTickCount64();
    for (;;) {
        std::uintptr_t v = word.load(std::memory_order_acquire);
        switch (v & kOnceMask) {
            case kOnceDone:
                *ctx_out = v & ~kOnceMask;
                return OnceBegin::Done;
            case kOnceAsync:
                if (check_only) {
                    *error = ERROR_GEN_FAILURE;
                    return OnceBegin::Failed;
                }
                if (async) {
                    return OnceBegin::Pending;  // asynchronous attempts run in parallel
                }
                *error = ERROR_INVALID_PARAMETER;
                return OnceBegin::Failed;
            case kOnceSync:
                if (check_only) {
                    *error = ERROR_GEN_FAILURE;
                    return OnceBegin::Failed;
                }
                if (async) {
                    *error = ERROR_INVALID_PARAMETER;
                    return OnceBegin::Failed;
                }
                once_wait(o, v, start);  // cancellation point
                break;
            default:  // not started
                if (check_only) {
                    *error = ERROR_GEN_FAILURE;
                    return OnceBegin::Failed;
                }
                if (word.compare_exchange_strong(v, async ? kOnceAsync : kOnceSync, std::memory_order_acq_rel)) {
                    return OnceBegin::Pending;
                }
                break;
        }
    }
}

// The guest process ends as natively when the condition ends a native process (not catchable by the
// guest's frame handlers); the condition is recorded.
[[noreturn]] void once_fatal(std::string_view function, std::uint32_t status, const char* why) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr) {
        char buf[160];
        (void)std::snprintf(buf, sizeof(buf), "%s: the process ends with 0x%08X (as natively)", why, status);
        rt->record_refusal(function, buf);
        if (kernel::GuestThreadManager::current_thread_has_exit_anchor()) {
            end_guest_thread_for_fault(*rt, status, status);
        }
    }
    for (;;) {
        ::RaiseException(status, EXCEPTION_NONCONTINUABLE, 0u, nullptr);
    }
}

}  // namespace

void WINAPI p_InitOnceInitialize(PINIT_ONCE o) noexcept {
    once_word(o).store(0u, std::memory_order_release);
}

BOOL WINAPI p_InitOnceBeginInitialize(PINIT_ONCE o, DWORD flags, PBOOL pending, LPVOID* ctx) noexcept {
    std::uintptr_t c = 0u;
    DWORD error = 0u;
    switch (once_begin(o, flags, &c, &error)) {
        case OnceBegin::Pending:
            *pending = TRUE;
            return TRUE;
        case OnceBegin::Done:
            *pending = FALSE;
            if (ctx != nullptr) {
                *ctx = reinterpret_cast<LPVOID>(c);
            }
            return TRUE;
        case OnceBegin::Failed:
            break;
    }
    set_err(error);
    return FALSE;
}

BOOL WINAPI p_InitOnceComplete(PINIT_ONCE o, DWORD flags, LPVOID ctx) noexcept {
    constexpr DWORD kValid = INIT_ONCE_ASYNC | INIT_ONCE_INIT_FAILED;
    const auto c = reinterpret_cast<std::uintptr_t>(ctx);
    const bool async = (flags & INIT_ONCE_ASYNC) != 0u;
    const bool failed = (flags & INIT_ONCE_INIT_FAILED) != 0u;
    if ((flags & ~kValid) != 0u || (async && failed) || (c & kOnceMask) != 0u || (failed && c != 0u)) {
        set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    auto word = once_word(o);
    for (;;) {
        std::uintptr_t v = word.load(std::memory_order_acquire);
        const std::uintptr_t state = v & kOnceMask;
        if (state == (async ? kOnceSync : kOnceAsync) && v == state) {
            set_err(ERROR_INVALID_PARAMETER);  // completing in the other mode
            return FALSE;
        }
        if (v != (async ? kOnceAsync : kOnceSync)) {
            set_err(ERROR_GEN_FAILURE);  // not started, or already completed
            return FALSE;
        }
        const std::uintptr_t next = failed ? 0u : (c | kOnceDone);
        if (word.compare_exchange_strong(v, next, std::memory_order_acq_rel)) {
            once_wake(o);
            return TRUE;
        }
    }
}

// Not noexcept, and nothing with a destructor is live around the guest callback.
BOOL WINAPI p_InitOnceExecuteOnce(PINIT_ONCE o, PINIT_ONCE_FN fn, PVOID param, LPVOID* ctx) {
    note_service_call(ServiceKind::Other);
    std::uintptr_t c = 0u;
    DWORD error = 0u;
    switch (once_begin(o, 0u, &c, &error)) {
        case OnceBegin::Done:
            if (ctx != nullptr) {
                *ctx = reinterpret_cast<LPVOID>(c);
            }
            return TRUE;
        case OnceBegin::Failed:
            once_fatal("InitOnceExecuteOnce", kStatusInvalidParameter2, "asynchronous initialization in progress");
        case OnceBegin::Pending:
            break;
    }
    // The callback receives the caller's context pointer (natively too: it writes the caller's variable).
    if (fn(o, param, ctx) == FALSE) {
        once_word(o).store(0u, std::memory_order_release);  // failed: the next caller initializes
        once_wake(o);
        return FALSE;  // the callback's last error is left as it is
    }
    const auto done = (ctx != nullptr) ? reinterpret_cast<std::uintptr_t>(*ctx) : std::uintptr_t{0};
    if ((done & kOnceMask) != 0u) {
        once_fatal("InitOnceExecuteOnce", kStatusInvalidParameter3, "context with reserved low bits set");
    }
    once_word(o).store(done | kOnceDone, std::memory_order_release);
    once_wake(o);
    return TRUE;
}

// ---- Condition variables (ADR-062 item 7, V3B-1) ---------------------------------------------------------------
// The earlier implementation called the native SleepConditionVariable* in 100 ms slices and re-entered the wait
// after a timed-out slice without returning. Between two slices the waiter was not on the native queue (it was
// re-acquiring the caller's lock), so a wake by a thread that held the lock across the slice point was lost and
// the waiter slept forever (V3B-1; also in the default runtime mode).
//
// Design: each waiter is a CvWaiter on its own stack, queued (FIFO, per address) in a host-side table sharded by
// the CONDITION_VARIABLE's address. It is queued BEFORE it releases the caller's lock and stays queued until a
// wake takes it off (under the shard lock, setting `woken`), its timeout expires or the guest exits. Between
// cancellation slices it waits on its own `woken` word (WaitOnAddress), never leaving the queue, so every wake
// issued after the waiter released the lock reaches it - the native guarantee. Wake takes the oldest queued
// waiter (all of them for WakeAll) and so wakes exactly the waiters queued at the time. Spurious returns: none
// are added - WaitOnAddress returns that are not a wake are absorbed by the loop; the caller sees TRUE only for a
// wake and FALSE/ERROR_TIMEOUT only when its own timeout expired. The guest's CONDITION_VARIABLE storage is
// never dereferenced (a forged or stale address is just a key).

namespace {

constexpr DWORD kCvSliceMs = 100u;
constexpr std::size_t kCvShards = 64u;

struct CvWaiter {
    const void* cv{nullptr};
    CvWaiter* prev{nullptr};
    CvWaiter* next{nullptr};
    std::uint32_t woken{0};  // 0 queued, 1 taken off the queue by a wake (written under the shard lock)
};

struct CvShard {
    SRWLOCK lock = SRWLOCK_INIT;
    CvWaiter* head{nullptr};
    CvWaiter* tail{nullptr};
    std::byte pad[40]{};  // one cache line per shard
};
static_assert(sizeof(CvShard) == 64u);

CvShard g_cv_shards[kCvShards];

CvShard& cv_shard(const void* cv) noexcept {
    const auto v = reinterpret_cast<std::uintptr_t>(cv);
    return g_cv_shards[((v >> 3u) ^ (v >> 12u)) % kCvShards];
}

std::atomic_ref<std::uint32_t> cv_woken(CvWaiter& w) noexcept {
    return std::atomic_ref<std::uint32_t>{w.woken};
}

// Under s.lock.
void cv_append(CvShard& s, CvWaiter& w) noexcept {
    w.prev = s.tail;
    w.next = nullptr;
    if (s.tail != nullptr) {
        s.tail->next = &w;
    } else {
        s.head = &w;
    }
    s.tail = &w;
}

// Under s.lock; `w` is queued.
void cv_unlink(CvShard& s, CvWaiter& w) noexcept {
    (w.prev != nullptr ? w.prev->next : s.head) = w.next;
    (w.next != nullptr ? w.next->prev : s.tail) = w.prev;
    w.prev = nullptr;
    w.next = nullptr;
}

// Leaves the queue unless a wake already took the waiter off it. Returns true when it was woken.
bool cv_leave(CvShard& s, CvWaiter& w) noexcept {
    ::AcquireSRWLockExclusive(&s.lock);
    const bool woken = cv_woken(w).load(std::memory_order_acquire) != 0u;
    if (!woken) {
        cv_unlink(s, w);
    }
    ::ReleaseSRWLockExclusive(&s.lock);
    return woken;
}

void cv_release_lock(CvLock kind, void* lock) noexcept {
    // Through the release wrappers: a thread waiting in the contended-lock table for this lock is woken (X8).
    switch (kind) {
        case CvLock::CriticalSection:
            p_LeaveCriticalSection(static_cast<LPCRITICAL_SECTION>(lock));  // once, as natively (measured)
            break;
        case CvLock::SrwExclusive:
            p_ReleaseSRWLockExclusive(static_cast<PSRWLOCK>(lock));
            break;
        case CvLock::SrwShared:
            p_ReleaseSRWLockShared(static_cast<PSRWLOCK>(lock));
            break;
    }
}

// A cancellation point like every other acquisition (and subject to the exit owner's rule, V3B-2).
void cv_reacquire_lock(CvLock kind, void* lock) noexcept {
    switch (kind) {
        case CvLock::CriticalSection:
            p_EnterCriticalSection(static_cast<LPCRITICAL_SECTION>(lock));
            break;
        case CvLock::SrwExclusive:
            p_AcquireSRWLockExclusive(static_cast<PSRWLOCK>(lock));
            break;
        case CvLock::SrwShared:
            p_AcquireSRWLockShared(static_cast<PSRWLOCK>(lock));
            break;
    }
}

}  // namespace

BOOL cv_sleep(PCONDITION_VARIABLE cv, CvLock kind, void* lock, DWORD ms) noexcept {
    GuestRuntime* const rt = current_runtime();
    const bool cancellable = anchored_guest_thread();
    const AddressWaitApi& api = address_wait_api();
    CvShard& s = cv_shard(cv);
    CvWaiter w{};
    w.cv = cv;
    ::AcquireSRWLockExclusive(&s.lock);
    cv_append(s, w);
    ::ReleaseSRWLockExclusive(&s.lock);
    cv_release_lock(kind, lock);  // queued first: a wake from here on reaches this waiter

    const ULONGLONG start = ::GetTickCount64();
    bool woken = false;
    for (;;) {
        if (cv_woken(w).load(std::memory_order_acquire) != 0u) {
            woken = true;
            break;
        }
        DWORD slice = INFINITE;
        if (ms != INFINITE) {
            const ULONGLONG elapsed = ::GetTickCount64() - start;
            if (elapsed >= ms) {
                break;  // the caller's timeout; decided under the shard lock below
            }
            slice = static_cast<DWORD>(std::min<ULONGLONG>(ms - elapsed, 0xFFFFFFFEull));
        }
        const bool owner_phase = !cancellable && ms == INFINITE && exit_owner_phase_active();
        if (cancellable || owner_phase) {
            slice = std::min(slice, kCvSliceMs);
        }
        if (api.wait != nullptr) {
            std::uint32_t queued = 0u;
            (void)marked_wait_on_address(api.wait, &w.woken, &queued, sizeof(queued), slice);
        } else {
            (void)marked_sleep(std::min<DWORD>(slice, 1u), FALSE);
        }
        if (cancellable && rt->exit_requested()) {
            // Natively the thread dies inside the wait, without the caller's lock.
            (void)cv_leave(s, w);
            exit_thread_if_cancelled();
            woken = true;  // not reached (an anchored guest thread ends above)
            break;
        }
        bool others_ended = false;
        if (owner_phase && exit_owner_cannot_proceed(::GetTickCount64() - start, &others_ended)) {
            // The exit owner waits without a time limit for a wake no living thread can issue (V3B-2).
            if (cv_leave(s, w)) {
                woken = true;
                break;
            }
            exit_owner_abandon("a condition variable", others_ended, true);
        }
    }
    if (woken) {
        // The waker set `woken` under the shard lock and may still be waking this address: wait until it left.
        ::AcquireSRWLockExclusive(&s.lock);
        ::ReleaseSRWLockExclusive(&s.lock);
    } else {
        woken = cv_leave(s, w);  // a wake that raced the timeout still counts
    }
    cv_reacquire_lock(kind, lock);
    if (!woken) {
        ::SetLastError(ERROR_TIMEOUT);
        return FALSE;
    }
    ::SetLastError(ERROR_SUCCESS);  // measured natively: a woken wait leaves the last error 0
    return TRUE;
}

void cv_wake(PCONDITION_VARIABLE cv, bool all) noexcept {
    const DWORD saved_error = ::GetLastError();
    const AddressWaitApi& api = address_wait_api();
    CvShard& s = cv_shard(cv);
    ::AcquireSRWLockExclusive(&s.lock);
    for (CvWaiter* w = s.head; w != nullptr;) {
        CvWaiter* const next = w->next;
        if (w->cv == cv) {
            cv_unlink(s, *w);
            cv_woken(*w).store(1u, std::memory_order_release);
            if (api.wake_single != nullptr) {
                api.wake_single(&w->woken);  // the waiter cannot return before the shard lock is released
            }
            if (!all) {
                break;
            }
        }
        w = next;
    }
    ::ReleaseSRWLockExclusive(&s.lock);
    ::SetLastError(saved_error);
}

std::size_t cv_waiters_queued() noexcept {
    std::size_t n = 0;
    for (CvShard& s : g_cv_shards) {
        ::AcquireSRWLockShared(&s.lock);
        for (const CvWaiter* w = s.head; w != nullptr; w = w->next) {
            ++n;
        }
        ::ReleaseSRWLockShared(&s.lock);
    }
    return n;
}

// ---- Blocking I/O as a cancellation point (ADR-062 item 7, V3A-4) ---------------------------------------------
// A synchronous read, write or flush on a pipe or character device (console, NUL, serial) can block
// indefinitely. While a guest thread is inside one, it is registered with the guest's I/O canceller: once the
// guest process exits, the canceller cancels the registered threads' synchronous I/O (CancelSynchronousIo)
// until teardown, and the thread then ends at the cancellation point. Nothing changes for a call that
// completes: the guest never sees a cancelled call.

namespace {

struct IoCanceller {
    std::mutex m;
    std::unordered_map<std::uint64_t, HANDLE> blocked;  // ticket -> thread handle (THREAD_TERMINATE)
    std::uint64_t next_ticket{0};
    HANDLE thread{nullptr};
    HANDLE stop{nullptr};
    HANDLE exit_event{nullptr};  // duplicate of the guest's exit event
};

IoCanceller& io_canceller() noexcept {
    static IoCanceller c;
    return c;
}

DWORD WINAPI io_canceller_main(LPVOID) noexcept {
    IoCanceller& c = io_canceller();
    HANDLE hs[2] = {c.stop, c.exit_event};
    if (::WaitForMultipleObjects(2u, hs, FALSE, INFINITE) != WAIT_OBJECT_0 + 1u) {
        return 0u;  // stopped (teardown) or the wait failed
    }
    // The guest is exiting: cancel every registered thread's synchronous I/O until teardown (a thread may
    // register between its exit check and its call).
    do {
        std::lock_guard lock{c.m};
        for (const auto& [ticket, thread] : c.blocked) {
            (void)ticket;
            (void)::CancelSynchronousIo(thread);
        }
    } while (::WaitForSingleObject(c.stop, 5u) == WAIT_TIMEOUT);
    return 0u;
}

// Under c.m.
bool io_canceller_start_unlocked(IoCanceller& c, GuestRuntime& rt) noexcept {
    if (c.thread != nullptr) {
        return true;
    }
    HANDLE ev = nullptr;
    if (::DuplicateHandle(::GetCurrentProcess(), static_cast<HANDLE>(rt.exit_event), ::GetCurrentProcess(), &ev,
                          SYNCHRONIZE, FALSE, 0u) == FALSE) {
        return false;
    }
    HANDLE stop = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop == nullptr) {
        (void)::CloseHandle(ev);
        return false;
    }
    c.exit_event = ev;
    c.stop = stop;
    c.thread = ::CreateThread(nullptr, 64u * 1024u, &io_canceller_main, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION,
                              nullptr);
    if (c.thread == nullptr) {
        (void)::CloseHandle(c.stop);
        (void)::CloseHandle(c.exit_event);
        c.stop = nullptr;
        c.exit_event = nullptr;
        return false;
    }
    return true;
}

}  // namespace

std::uint64_t io_cancel_begin(HANDLE h) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || rt->exit_event == nullptr || !kernel::GuestThreadManager::current_thread_has_exit_anchor()) {
        return 0u;
    }
    const DWORD saved = ::GetLastError();
    const DWORD type = ::GetFileType(h);
    ::SetLastError(saved);
    if (type != FILE_TYPE_PIPE && type != FILE_TYPE_CHAR) {
        return 0u;  // disk files complete
    }
    HANDLE self = nullptr;
    if (::DuplicateHandle(::GetCurrentProcess(), ::GetCurrentThread(), ::GetCurrentProcess(), &self, THREAD_TERMINATE,
                          FALSE, 0u) == FALSE) {
        ::SetLastError(saved);
        return 0u;
    }
    IoCanceller& c = io_canceller();
    std::uint64_t ticket = 0u;
    {
        std::lock_guard lock{c.m};
        if (io_canceller_start_unlocked(c, *rt) && c.next_ticket < UINT64_MAX) {
            ticket = ++c.next_ticket;
            try {
                c.blocked.emplace(ticket, self);
            } catch (...) {
                ticket = 0u;
            }
        }
    }
    if (ticket == 0u) {
        (void)::CloseHandle(self);
        rt->record_refusal("blocking I/O", "could not register a cancellable call (it stays a plain blocking call)");
        ::SetLastError(saved);
        return 0u;
    }
    ::SetLastError(saved);
    if (rt->exit_requested()) {
        io_cancel_end(ticket);  // ends this thread
    }
    return ticket;
}

void io_cancel_end(std::uint64_t ticket) noexcept {
    if (ticket == 0u) {
        return;
    }
    const DWORD saved = ::GetLastError();
    IoCanceller& c = io_canceller();
    HANDLE self = nullptr;
    {
        std::lock_guard lock{c.m};
        if (const auto it = c.blocked.find(ticket); it != c.blocked.end()) {
            self = it->second;
            c.blocked.erase(it);
        }
    }
    if (self != nullptr) {
        (void)::CloseHandle(self);
    }
    ::SetLastError(saved);
    exit_thread_if_cancelled();  // a call the exit cancelled never returns to the guest
}

// ---- Per-guest state --------------------------------------------------------------------------------------------

void release_private_sync_state() noexcept {
    retired_works().clear();
    release_tp_pool();
    IoCanceller& c = io_canceller();
    HANDLE thread = nullptr;
    {
        std::lock_guard lock{c.m};
        thread = c.thread;
        if (c.stop != nullptr) {
            (void)::SetEvent(c.stop);
        }
    }
    if (thread != nullptr) {
        (void)::WaitForSingleObject(thread, INFINITE);
    }
    std::lock_guard lock{c.m};
    for (const auto& [ticket, self] : c.blocked) {  // threads that left their call by an exception
        (void)ticket;
        (void)::CloseHandle(self);
    }
    c.blocked.clear();
    for (HANDLE* h : {&c.thread, &c.stop, &c.exit_event}) {
        if (*h != nullptr) {
            (void)::CloseHandle(*h);
            *h = nullptr;
        }
    }
}

}  // namespace pz::abi::detail::priv

namespace pz::abi {

std::size_t private_lock_waiters_registered() noexcept {
    return detail::priv::lock_waiters_registered();
}

std::size_t private_cv_waiters_queued() noexcept {
    return detail::priv::cv_waiters_queued();
}

}  // namespace pz::abi
