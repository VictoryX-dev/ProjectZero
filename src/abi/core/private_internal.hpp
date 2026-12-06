// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// SPIKE R / R1: declarations shared by the private-runtime translation units. Ownership:
//  - private_runtime.cpp: closure discovery, loading, the DllMain lifecycle, teardown, inventory;
//  - private_win32.cpp:   the KERNEL32/KERNELBASE/ntdll overrides and their table;
//  - private_heap.cpp:    the per-guest tracked heap;
//  - private_sync.cpp:    cancellable lock acquisition and thread-pool work.
// Not part of the public API.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>
#include <tuple>
#include <string_view>
#include <vector>

#include "blocking_mark.hpp"
#include "private_runtime.hpp"

namespace pz::abi::detail {

// A thread-pool work object handed to the guest (private_sync.cpp; released by teardown). A member of
// PrivateRuntimeState::tp_works from creation until it is destroyed; pending / closed / waiters are guarded
// by PrivateRuntimeState::mutex.
struct PzTpWork {
    PTP_WORK_CALLBACK cb{nullptr};
    PVOID ctx{nullptr};
    long pending{0};  // submitted callbacks not yet finished
    long waiters{0};  // threads inside WaitForThreadpoolWorkCallbacks
    bool closed{false};
    HANDLE idle{nullptr};
};

namespace priv {

// ---- Small helpers (private_runtime.cpp) ----------------------------------------------------------------
PrivateRuntimeState* state_of(GuestRuntime* rt) noexcept;
PrivateRuntimeState* cur() noexcept;
void set_err(DWORD e) noexcept;
// Private-runtime module a DLL name binds to ("" when it is not a runtime DLL).
std::string runtime_target(std::string_view dll);
std::string leaf_of(std::wstring_view p);
const PrivateModule* by_norm_name(const PrivateRuntimeState& st, std::string_view norm) noexcept;
PrivateModule* by_base(PrivateRuntimeState& st, const void* h) noexcept;
bool caller_is_private(const void* ret) noexcept;
void log_dynamic(std::string_view kind, std::string_view module, std::string_view symbol, bool ok) noexcept;

// ---- Previous bindings the overrides delegate to (pz_kernel32 / win32_shim) ---------------------------
// Per guest (PrivateRuntimeState::prev_bindings), resolved from the KERNEL32 registry entries the
// overrides replace.
enum class PrevFn : std::size_t {
    GetModuleHandleW,
    GetModuleHandleExW,
    GetModuleFileNameW,
    GetModuleFileNameA,
    LoadLibraryExW,
    FreeLibrary,
    GetProcAddress,
    CloseHandle,
    WriteFile,
    ReadFile,
    GetFileType,
    CreateFileW,
    UnhandledExceptionFilter,
    TerminateProcess,
    SetUnhandledExceptionFilter,
    Count,
};
inline constexpr std::string_view kPrevNames[] = {
    "GetModuleHandleW", "GetModuleHandleExW", "GetModuleFileNameW",       "GetModuleFileNameA",
    "LoadLibraryExW",   "FreeLibrary",        "GetProcAddress",           "CloseHandle",
    "WriteFile",        "ReadFile",           "GetFileType",              "CreateFileW",
    "UnhandledExceptionFilter", "TerminateProcess", "SetUnhandledExceptionFilter",
};
static_assert(std::size(kPrevNames) == static_cast<std::size_t>(PrevFn::Count));
static_assert(std::tuple_size_v<decltype(PrivateRuntimeState::prev_bindings)> == static_cast<std::size_t>(PrevFn::Count));

// The calling guest's previous binding of `f` as Fn (nullptr outside a private-mode guest).
template <typename Fn>
Fn prev_fn(PrevFn f) noexcept {
    const PrivateRuntimeState* const st = cur();
    return (st != nullptr) ? reinterpret_cast<Fn>(st->prev_bindings[static_cast<std::size_t>(f)]) : nullptr;
}

// ---- Override table (private_win32.cpp) -----------------------------------------------------------------
struct Override {
    std::string_view name;
    std::uintptr_t fn;
};

template <typename F>
std::uintptr_t fp(F f) noexcept {
    return reinterpret_cast<std::uintptr_t>(f);
}

const std::vector<Override>& overrides();
PVOID NTAPI p_RtlPcToFileHeader(PVOID pc, PVOID* base) noexcept;

// ---- Heap (private_heap.cpp) ----------------------------------------------------------------------------
HANDLE WINAPI p_GetProcessHeap() noexcept;
LPVOID WINAPI p_HeapAlloc(HANDLE h, DWORD f, SIZE_T n) noexcept;
LPVOID WINAPI p_HeapReAlloc(HANDLE h, DWORD f, LPVOID p, SIZE_T n) noexcept;
BOOL WINAPI p_HeapFree(HANDLE h, DWORD f, LPVOID p) noexcept;
SIZE_T WINAPI p_HeapSize(HANDLE h, DWORD f, LPCVOID p) noexcept;
BOOL WINAPI p_HeapValidate(HANDLE h, DWORD f, LPCVOID p) noexcept;
SIZE_T WINAPI p_HeapCompact(HANDLE h, DWORD f) noexcept;
BOOL WINAPI p_HeapWalk(HANDLE h, LPPROCESS_HEAP_ENTRY e) noexcept;
BOOL WINAPI p_HeapQueryInformation(HANDLE h, HEAP_INFORMATION_CLASS c, PVOID info, SIZE_T len, PSIZE_T ret) noexcept;

// ---- Locks and thread-pool work (private_sync.cpp) ------------------------------------------------------
// Acquisitions are cancellation points; a contended acquisition by a guest thread waits in a host-side table
// keyed by the lock's address and is woken by the release wrappers below (X8). The lock's native storage is
// used as it is natively and is never read for bookkeeping.
void WINAPI p_EnterCriticalSection(LPCRITICAL_SECTION cs) noexcept;
void WINAPI p_AcquireSRWLockExclusive(PSRWLOCK l) noexcept;
void WINAPI p_AcquireSRWLockShared(PSRWLOCK l) noexcept;
// The native release, then a wake of the waiters registered for the lock (one atomic read when there are none).
void WINAPI p_LeaveCriticalSection(LPCRITICAL_SECTION cs) noexcept;
void WINAPI p_ReleaseSRWLockExclusive(PSRWLOCK l) noexcept;
void WINAPI p_ReleaseSRWLockShared(PSRWLOCK l) noexcept;
// The native function, then every waiter registered for that address re-tries (re-initialised storage).
// DeleteCriticalSection stays native: a waiter of a deleted section is not woken (natively it is not either).
void WINAPI p_InitializeCriticalSection(LPCRITICAL_SECTION cs) noexcept;
BOOL WINAPI p_InitializeCriticalSectionAndSpinCount(LPCRITICAL_SECTION cs, DWORD spin) noexcept;
BOOL WINAPI p_InitializeCriticalSectionEx(LPCRITICAL_SECTION cs, DWORD spin, DWORD flags) noexcept;
void WINAPI p_InitializeSRWLock(PSRWLOCK l) noexcept;
// Registered contended-lock waiters and queued condition-variable waiters, over all shards (host-process-wide
// tables; both are empty whenever no guest thread is inside an acquisition or a condition-variable wait).
[[nodiscard]] std::size_t lock_waiters_registered() noexcept;
[[nodiscard]] std::size_t cv_waiters_queued() noexcept;
PTP_WORK WINAPI p_CreateThreadpoolWork(PTP_WORK_CALLBACK cb, PVOID ctx, PTP_CALLBACK_ENVIRON env) noexcept;
void WINAPI p_SubmitThreadpoolWork(PTP_WORK pw) noexcept;
// fCancelPendingCallbacks: the queued callbacks of the object that have not started are cancelled (V3A-11).
void WINAPI p_WaitForThreadpoolWorkCallbacks(PTP_WORK pw, BOOL cancel_pending) noexcept;
void WINAPI p_CloseThreadpoolWork(PTP_WORK pw) noexcept;
void WINAPI p_FreeLibraryWhenCallbackReturns(PTP_CALLBACK_INSTANCE, HMODULE) noexcept;
BOOL WINAPI p_TrySubmitThreadpoolCallback(PTP_SIMPLE_CALLBACK cb, PVOID ctx, PTP_CALLBACK_ENVIRON env) noexcept;

// Persistent thread-pool workers (private_sync.cpp; T4-1). Runs fn(arg, arg2) on a guest worker thread of the
// active guest's pool: an idle worker, else a new one (DLL_THREAD_ATTACH once per worker), up to 500 workers
// (then the task waits for a free worker and a refusal is recorded). Workers live until the guest process ends
// and end there like natively killed threads (no thread_local destructor, DLL_THREAD_DETACH or FLS callback).
// fn runs guest code: it is not noexcept-wrapped. Returns false (refusal recorded) when the task cannot run.
using TpTaskFn = std::uint64_t (*)(std::uint64_t, std::uint64_t);
[[nodiscard]] bool tp_pool_submit(GuestRuntime& rt, TpTaskFn fn, std::uint64_t arg, std::string_view what,
                                  std::uint64_t arg2 = 0u) noexcept;

// A pointer-valued thread-pool object (work, timer, wait, callback instance) the guest passed was never issued
// to it, or is closed (V3A-1 / V3A-2). The value is never dereferenced: the refusal is recorded (function and
// value) and the exception the native function raises in the caller is raised in the guest's context -
// STATUS_INVALID_PARAMETER for NULL (an access violation instead when `null_faults`), for a value in the
// guest's own memory and for a `retired` (closed) object of this guest; an access violation for any other
// address. Call with no live object that has a destructor and no lock held.
[[noreturn]] void refuse_tp_object(std::string_view function, const void* value, bool null_faults,
                                   bool retired) noexcept;
// Is `v` a live or recently closed thread-pool timer / wait of this guest (private_win32.cpp)?
[[nodiscard]] bool tp_obj_value_known(const void* v) noexcept;

// ---- The exit owner's phases after its guest frames (private_sync.cpp; V3B-2) ------------------------------
// Runs fn(arg) - the FLS callbacks or the DLL_PROCESS_DETACH notifications of the thread that ends the guest
// process - under an unwind anchor of its own. Inside it, a blocking acquisition (critical section, SRW lock,
// condition-variable wait without a time limit, INIT_ONCE) that cannot be satisfied once the exit was signalled
// and every other guest thread ended (or after a 250 ms grace bound for a thread that never reaches a
// cancellation point) never can be: natively the lock's owner was killed and the process ends at once. The
// phase is then abandoned: fatal_end is set (no further guest callback, destructor or module entry point runs),
// the recorded exit status is unchanged, a diagnostic names the primitive and the phase, and this returns true.
// `phase` must be a string literal. Nothing with a destructor may be live in fn's frames across guest calls.
bool run_exit_owner_phase(GuestRuntime& rt, const char* phase, void (*fn)(void*) noexcept, void* arg) noexcept;
// X11: true while such a phase runs on the calling thread.
[[nodiscard]] bool exit_owner_phase_running() noexcept;
// X11: an exit path taken by the exit owner inside that phase (exit, _exit, quick_exit, ExitProcess,
// TerminateProcess, ExitThread): natively the process ends at once. Sets fatal_end (nothing further runs), writes
// a diagnostic and abandons the phase through its anchor (run_exit_owner_phase returns true). The caller records
// the exit status first. Precondition: exit_owner_phase_running(). X13: `cause` (a string literal) names what
// ended the phase in the diagnostic when it was not an exit path (FlsFree of the slot whose callback runs).
[[noreturn]] void end_exit_owner_phase(const char* cause = nullptr) noexcept;

// ---- Condition variables (private_sync.cpp; V3B-1) --------------------------------------------------------
// Served in both runtime modes (pz_kernel32's KERNEL32 table). Waiters are queued in a host-side table keyed by
// the CONDITION_VARIABLE's address (the guest's storage is never dereferenced); a waiter stays queued from
// before it releases the caller's lock until a wake takes it off the queue, its timeout expires or the guest
// process cancels it, so no wake-up is lost between cancellation slices. A wake wakes exactly the waiter(s)
// queued at the time (WakeConditionVariable: the oldest one). No spurious return is added.
enum class CvLock : std::uint8_t { CriticalSection, SrwExclusive, SrwShared };
// The caller holds `lock` (of kind `kind`). Returns TRUE after a wake; FALSE with ERROR_TIMEOUT after `ms`;
// in both cases with the lock re-acquired (cancellably). A guest thread cancelled while waiting ends there,
// without the lock (natively it dies inside the wait).
BOOL cv_sleep(PCONDITION_VARIABLE cv, CvLock kind, void* lock, DWORD ms) noexcept;
void cv_wake(PCONDITION_VARIABLE cv, bool all) noexcept;

// ---- INIT_ONCE (private_sync.cpp; V3A-4) ----------------------------------------------------------------
void WINAPI p_InitOnceInitialize(PINIT_ONCE o) noexcept;
BOOL WINAPI p_InitOnceBeginInitialize(PINIT_ONCE o, DWORD flags, PBOOL pending, LPVOID* ctx) noexcept;
BOOL WINAPI p_InitOnceComplete(PINIT_ONCE o, DWORD flags, LPVOID ctx) noexcept;
// Runs a guest callback: not noexcept (guest exceptions pass through).
BOOL WINAPI p_InitOnceExecuteOnce(PINIT_ONCE o, PINIT_ONCE_FN fn, PVOID param, LPVOID* ctx);

// ---- Blocking I/O as a cancellation point (private_sync.cpp; V3A-4) ---------------------------------------
// Bracket a synchronous call on `h` that may block indefinitely (pipe or character device): begin returns a
// ticket (0: nothing registered - not a guest thread with an exit anchor, or a disk file); end releases it
// and ends the calling guest thread when the guest process is exiting (a call the exit cancelled never
// returns to the guest). Both preserve the last error.
[[nodiscard]] std::uint64_t io_cancel_begin(HANDLE h) noexcept;
void io_cancel_end(std::uint64_t ticket) noexcept;
// Releases this file's per-guest state (called by release_private_win32_state).
void release_private_sync_state() noexcept;

// ---- The default data stream suffix (private_win32.cpp; V3A-6 ruling) ---------------------------------------
// Does the last component of `path`, after the Win32 end-of-path normalization (trailing dots and spaces),
// end with the exact default-data-stream suffix "::$DATA" (ASCII case-insensitive)? Such a name is served as
// the file itself: resolve_guest_read_path strips the suffix and applies every check to the remaining name;
// natively it names no directory (ERROR_ACCESS_DENIED) and is not a valid search pattern (ERROR_INVALID_NAME).
// Every other ':' in a component stays a recorded refusal.
[[nodiscard]] bool has_default_stream_suffix(std::wstring_view path) noexcept;
inline constexpr std::size_t kDefaultStreamSuffixLength = 7u;  // "::$DATA"

// ---- The NUL device (private_win32.cpp; V3A-10 ruling, V3A-16) -----------------------------------------------
// Is `name` a form that natively opens the NUL device - a last component starting with "nul" that Win32 path
// translation names as the device ("nul", "NUL:", "nul :", "nul. :", "nul::" ...; measured), alone or after an
// existing directory or file of the package, or "\\.\nul" / "\\?\nul"? Serve:
// *host_name is the name the host opens / queries (the device itself). Missing: the path before it does not exist
// (ERROR_PATH_NOT_FOUND). NotNul: anything else - every other DOS device name, a NUL name with an extension or
// a stream, and a NUL name after a directory outside the package, which the caller's resolution refuses.
enum class NulForm : std::uint8_t { NotNul, Serve, Missing };
[[nodiscard]] NulForm nul_device_form(GuestRuntime& rt, std::wstring_view name, std::wstring* host_name) noexcept;

// ---- Guest memory (private_win32.cpp; V3A-5, V3A-8) --------------------------------------------------------
// Does [p, p + n) lie inside ONE region of the calling guest's memory (a guest thread stack, a guest image,
// the committed, accessible pages of a guest VirtualAlloc reservation, a guest heap segment)? On success
// *base / *size (when non-null) receive that region. `use`: Query when the caller only asks; Read / Write when the
// runtime is about to read or write the range for the title - the guest memory observer's prepare_cpu_access is
// called first (it may make no-access pages of the range accessible). Call with no runtime lock held.
enum class GuestRangeUse : std::uint8_t { Query, Read, Write };
[[nodiscard]] bool guest_memory_range(const void* p, std::size_t n, GuestRangeUse use, const void** base,
                                      std::size_t* size) noexcept;

// ---- R2: handle provenance and the private-mode import policy (private_win32.cpp) -----------------------
// Owner: R2. Used by private_runtime.cpp (install) and kernel32_provider.cpp (waits, close, teardown).

// What a handle value the guest passes in is, from the guest's point of view. Only values this guest
// was issued (by a provider, or duplicated from one it was issued) are anything but Foreign.
enum class GuestHandleKind : std::uint8_t {
    Foreign,        // not issued to this guest: refused with ERROR_INVALID_HANDLE and recorded
    PseudoProcess,  // GetCurrentProcess()
    PseudoThread,   // GetCurrentThread()
    Owned,          // real handle owned by the guest (standard-handle duplicates, opened files, DuplicateHandle)
    IssuedThread,   // real thread handle issued by CreateThread
    IssuedSync,     // real semaphore / mutex handle issued by pz_kernel32
    FindFile,       // FindFirstFile* search handle (only the Find* functions accept it)
    ShimEvent,      // event issued by the Win32 shim (its value is the real host event handle)
    ShimFile,       // synthetic asset-file handle of the Win32 shim (only the shim's file functions accept it)
};

// Classification for the active guest runtime (Foreign when no guest is active).
[[nodiscard]] GuestHandleKind classify_guest_handle(HANDLE h) noexcept;
// True for kinds that name a real host object the guest owns (real API calls may act on them).
[[nodiscard]] constexpr bool is_real_guest_handle(GuestHandleKind k) noexcept {
    return k == GuestHandleKind::PseudoProcess || k == GuestHandleKind::PseudoThread || k == GuestHandleKind::Owned ||
           k == GuestHandleKind::IssuedThread || k == GuestHandleKind::IssuedSync || k == GuestHandleKind::ShimEvent;
}
// Records the attempt (runtime refusal) and sets ERROR_INVALID_HANDLE.
void refuse_foreign_handle(std::string_view function, HANDLE h) noexcept;

// ---- The writable mounted drive (private_win32.cpp; GuestProcessServices::mount_writable_drive) -------------
// CreateFileW / CreateFileA / CreateFile2 of a path on the writable mounted drive (rt.names_writable_drive),
// shared by both layers that serve CreateFile to guests (pz_kernel32 and the private runtime). The path is
// resolved by the package drive's normalization against the mounted root; reparse points are refused and never
// followed (see the definition). The handle is a real host handle the guest owns (closed with the guest) and is
// marked writable. `what` names the entry point in refusal records.
[[nodiscard]] HANDLE open_on_writable_drive(GuestRuntime& rt, std::string_view what, LPCWSTR name, DWORD access,
                                            DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition, DWORD flags,
                                            HANDLE templ) noexcept;

// Installs the private-mode import policy (called once by private_runtime_prepare, after the overrides):
// explicit Interposed / HostForwarded / Rejected dispositions for every import the blanket fallback used to
// bind, the guest-private ADVAPI32 registry view, and the handle-provenance wrappers. Resets this file's
// per-guest state.
[[nodiscard]] bool install_private_import_policy(GuestRuntime& rt, exec::HostImportRegistry& reg) noexcept;
// Releases this file's per-guest state (thread-pool timers/waits, FormatMessage buffers, registry keys,
// virtual-module references). Called after every guest thread stopped (pz_kernel32 process exit).
void release_private_win32_state() noexcept;
// CreateThread(CREATE_SUSPENDED) in private mode (called by pz_kernel32's CreateThread): a guest thread
// whose entry first waits - cancellably - until ResumeThread brings its suspend count to zero, so a
// thread that is never resumed ends with the guest process instead of being stranded.
[[nodiscard]] HANDLE create_suspended_guest_thread(GuestRuntime& rt, LPTHREAD_START_ROUTINE start, LPVOID param,
                                                   std::uint64_t stack_size, bool is_reservation, LPDWORD tid) noexcept;
// V3B-13: GuestRuntime::on_exit_signalled of a private-mode guest (installed by install_private_import_policy).
// Resumes every guest thread the guest suspended until its suspend count is zero, so it ends at its next
// cancellation point; from then on SuspendThread no longer suspends. Idempotent. Records nothing (X12).
void resume_guest_threads_at_exit(GuestRuntime& rt) noexcept;
// X12: writes the suspension notes of the guest (threads the exit resumed, fallback suspensions) to its debug log.
// Called at teardown once every guest thread has ended (pz_kernel32 process exit), before
// release_private_win32_state; a quarantined guest never gets there and its notes are not written.
void write_suspension_debug_log(GuestRuntime& rt) noexcept;
// Does the mapped host module `h` export `name` natively (kernel32_provider.cpp; export-directory read)?
// nullopt: undecidable.
[[nodiscard]] std::optional<bool> host_module_exports_name(HMODULE h, const char* name) noexcept;
// ---- end R2 ----------------------------------------------------------------------------------------------

}  // namespace priv

}  // namespace pz::abi::detail
