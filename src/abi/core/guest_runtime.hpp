// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Internal guest-process runtime state shared by GuestProcess, the KERNEL32 process/startup set
// and the guest-private C/C++ runtime (ADR-055, ADR-062). Not installed; not part of the public API.
//
// Threading model: exactly one GuestRuntime may be *running* in a host process at a time (the
// interposed C entry points carry no context argument). The runtime is reached through a
// thread-local binding set by every guest thread's on_start hook, with a process-wide fallback
// for host threads that execute guest callbacks (e.g. TLS callbacks during load).
//
// Lock levels: GuestRuntime::mutex is Level 5.65 (leaf below ImportLedger 5.66 and
// CompatibilityDiagnostics 5.80). It is never held across guest code, host blocking waits, or
// calls into the HostImportRegistry / ModuleLoader / GuestThreadManager.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "pz/abi/abi_provider.hpp"
#include "pz/abi/import_ledger.hpp"
#include "pz/core/error.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/kernel/guest_thread.hpp"

namespace pz::exec {
class Win32ShimContext;
}  // namespace pz::exec

namespace pz::kernel {
class SandboxedFileSystem;
class GuestHandleTable;
}  // namespace pz::kernel

namespace pz::abi::detail {

inline constexpr std::string_view kImportDiagSubsystem = "pz_abi::ImportResolution";
inline constexpr std::string_view kRuntimeDiagSubsystem = "pz_abi::GuestProcess";
inline constexpr std::string_view kProviderShim = "win32_shim";
inline constexpr std::string_view kProviderKernel32 = "pz_kernel32";

// How the guest process ended (mirrors the public GuestExitReason).
enum class ExitCause : std::uint8_t {
    None = 0,
    ReturnedFromEntry,
    ExitRequested,
    AbortOrTerminate,
    UnhandledFault,
    RejectedImportCalled,
    Timeout,
};

// What a process-terminating request does before the calling thread leaves (spec 2.2). exit() and
// quick_exit() of the guest's private runtime run their handlers and destructors themselves and end
// through ExitProcess (Immediate); see begin_private_runtime_exit.
enum class ExitFlavor : std::uint8_t {
    Immediate,      // ExitProcess (also the end of exit/_exit/quick_exit), abort without _CALL_REPORTFAULT.
    Abort,          // Fatal (WP-E3): abort/terminate with _CALL_REPORTFAULT (__fastfail),
                    // TerminateProcess(self), CRT fail-fast paths. Afterwards no guest code runs on
                    // any thread (no FLS callback, TLS callback or atexit handler).
};

inline constexpr std::uint32_t kAbortExitCode = 3u;          // _exit(3): abort without _CALL_REPORTFAULT
// V3A-23: capacity of GuestRuntime::issued_handles (real host handles issued to the guest and not yet closed by
// it: threads, semaphores, mutexes, find handles). Bounds host memory against a guest that never closes
// handles (~100 bytes per entry); natively the per-process handle limit is ~16M. Reaching it is a recorded
// refusal (ERROR_NOT_ENOUGH_MEMORY) in every function that issues such a handle. An embedder may lower it
// (GuestProcessConfig::issued_handle_limit).
inline constexpr std::size_t kMaxIssuedHandles = 1048576u;
inline constexpr std::size_t kMaxFlsSlots = 128u;
inline constexpr std::size_t kMaxDebugLogLines = 256u;
inline constexpr std::size_t kMaxHostModules = 64u;
inline constexpr std::size_t kMaxEnvironmentEntries = 1024u;

// Kinds of real host handles the runtime hands to the guest.
enum class IssuedKind : std::uint8_t { Thread, Semaphore, Mutex, FindFile };

struct IssuedHandle {
    IssuedKind kind{IssuedKind::Thread};
    kernel::GuestThreadId thread_id{};
    kernel::GuestHandle guest_handle{};
};

struct HostModuleRef {
    std::string name;  // normalized (lower case, no ".dll")
    void* hmodule{nullptr};
    bool owned{false};  // true: acquired with LoadLibraryExW and released at teardown.
    // true: a console runtime module (is_provider_only_module). No host DLL stands behind it;
    // `hmodule` is the address of a zero-filled tag the runtime owns, never a mapped image.
    bool provider_only{false};
};

struct FlsSlot {
    bool in_use{false};
    void (*callback)(void*) noexcept {nullptr};
    bool freeing{false};  // X13: FlsFree runs the slot's callback (free_fls_slot); still in use until it returns
    std::uint32_t generation{0};  // X13: bumped when the slot is freed (a thread's older value reads as NULL)
};

// ---- Run facts (gate evidence, ADR-059) --------------------------------------------------------
// Categories of runtime services counted for gate G4.
enum class ServiceKind : std::uint8_t { Heap = 0, File, Thread, Other };
inline constexpr std::size_t kServiceKindCount = 4u;
inline constexpr std::size_t kMaxRefusalRecords = 64u;

// One call-time refusal (bounded list kept for gate G4).
struct RefusalRecord {
    std::string module;  // DLL the guest called into (e.g. "KERNEL32.dll", "ucrtbase.dll")
    std::string what;    // entry point / operation
    std::string detail;
};

// First unhandled SEH fault on any guest thread, captured in the guest thread's top-level filter.
// Written once by the faulting thread (fault_state 0 -> 1 -> 2) and read only when fault_state == 2,
// so the filter never takes a lock.
struct FaultCapture {
    std::uint32_t code{0};
    std::uint64_t address{0};           // ExceptionAddress (faulting instruction)
    std::uint32_t parameter_count{0};
    std::uint64_t parameters[2]{0, 0};  // ExceptionInformation[0..1] (access kind / target for AVs)
    std::uint32_t host_thread_id{0};
    bool on_main_thread{false};
};

// The recorded exit status of a guest process (cause, exit code, fault code).
struct ExitStatus {
    ExitCause cause{ExitCause::None};
    std::uint32_t code{0};
    std::uint32_t fault{0};
};

// X12 (V3B-28): one exit status in a single 16-byte word updated with a 128-bit compare-exchange - lock-free, so
// no writer or reader ever waits (on a lock a guest thread may hold or keep busy), and a reader always sees the
// three values of one write. The unset value is all zero (ExitCause::None); every recorded cause is non-zero.
struct alignas(16) ExitStatusCell {
    // Records `s` only if nothing is recorded yet; false when a status was recorded first.
    bool store_if_unset(const ExitStatus& s) noexcept;
    // Records `s` whatever was recorded.
    void store(const ExitStatus& s) noexcept;
    [[nodiscard]] ExitStatus load() const noexcept;

    mutable volatile long long words[2]{0, 0};  // [0] = code | cause << 32, [1] = fault
};

// X12 (V3B-25): true while the calling thread holds the guest-suspension table's leaf lock (private_win32.cpp,
// SuspendLock). Nothing that allocates, logs, records or takes another lock may run then; debug builds fail fast
// when a refusal or a debug-log line is recorded with it set.
inline thread_local bool t_suspend_leaf_held = false;

class GuestRuntime;
struct PrivateRuntimeState;  // private_runtime.hpp

struct ThreadHookContext {
    GuestRuntime* rt{nullptr};
    bool is_main{false};
};

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class GuestRuntime {
public:
    GuestRuntime() = default;
    ~GuestRuntime() = default;
    GuestRuntime(const GuestRuntime&) = delete;
    GuestRuntime& operator=(const GuestRuntime&) = delete;

    // ---- Wiring (set by GuestProcess before attach; immutable afterwards) --------------------
    exec::HostImportRegistry* registry{nullptr};
    ImportLedger* ledger{nullptr};
    exec::ModuleLoader* loader{nullptr};
    kernel::GuestThreadManager* threads{nullptr};
    kernel::GuestHandleTable* guest_handles{nullptr};
    exec::Win32ShimContext* shim{nullptr};
    kernel::SandboxedFileSystem* asset_fs{nullptr};
    GuestProcessServices* services{nullptr};
    void* exit_event{nullptr};  // manual-reset host event, owned by GuestProcess

    // ---- Identity -----------------------------------------------------------------------------
    std::wstring guest_root;      // e.g. L"G:\\" (always ends with a backslash)
    std::wstring exe_guest_path;  // e.g. L"G:\\m11_md_console_app.exe"
    std::wstring exe_name;        // e.g. L"m11_md_console_app.exe"
    std::string exe_guest_path_a;
    std::uintptr_t image_base{0};
    std::uint64_t image_size{0};
    std::uint64_t image_stack_reserve{0};  // PE SizeOfStackReserve of the guest EXE (ADR-061 item 6)
    std::uint64_t image_stack_commit{0};   // PE SizeOfStackCommit (informational)
    exec::ModuleHandle exe_module{};

    // ---- Startup state (built once by prepare_startup_state) ---------------------------------
    // The guest's command line (GetCommandLineA/W; the private runtime derives argv from it).
    std::string cmdline_a;
    std::wstring cmdline_w;
    char* acmdln{nullptr};
    wchar_t* wcmdln{nullptr};

    // Environment (mutable through SetEnvironmentVariable*; guarded by mutex).
    std::vector<std::pair<std::wstring, std::wstring>> environment;
    std::wstring env_block_w;         // double-NUL terminated
    std::string env_block_a;

    // SetUnhandledExceptionFilter of the guest (pz_kernel32; applied by the guest fault filter).
    std::atomic<void*> unhandled_exception_filter{nullptr};

    // ---- Exit state -----------------------------------------------------------------------------
    // Exit phases (ADR-061 item 5): exit_claimed = the process exit status is recorded (first claim
    // wins); between the claim by an exit path and cancellation_signalled the exiting thread
    // (exit_owner_tid) runs its atexit handlers / static and thread_local destructors while every
    // other guest thread keeps running, as natively. Guest threads are cancelled only once
    // cancellation_signalled is set (signal_exit()).
    std::atomic<bool> exit_claimed{false};
    std::atomic<bool> cancellation_signalled{false};
    std::atomic<std::uint32_t> exit_owner_tid{0};
    // X12 (V3B-28): the recorded exit status - cause, exit code and fault code - is one lock-free cell, so that
    // claiming the exit, replacing the status and reading it never wait on `mutex`, which a guest thread may hold
    // or keep busy (the host's end of the guest claims and signals before anything else). Readers always see the
    // three values of one write.
    ExitStatusCell exit_status;
    // WP-E3 (W2A-9): the guest process ended fatally (unhandled fault, __fastfail abort/terminate,
    // TerminateProcess(self), heap corruption, CRT fail-fast). Set before cancellation is signalled;
    // from then on no guest code runs on any guest thread (FLS callbacks, TLS callbacks).
    std::atomic<bool> fatal_end{false};
    // V3B-9 (ADR-062 item 6): return address of the innermost guest-module frame (EXE or private
    // runtime module) on the stack of the thread that ended the guest through the fast-fail
    // emulation; 0 when unknown. Written once (first emulated fast-fail).
    std::atomic<std::uintptr_t> fast_fail_caller{0};
    kernel::GuestThreadId main_thread_id{};
    std::atomic<std::uint64_t> threads_created{0};

    // X12 (V3B-28): guarded by handles_mutex (a leaf), not by `mutex`: every handle-taking service classifies its
    // handle here, and a guest thread that keeps `mutex` busy (an environment loop) must not starve it.
    std::unordered_map<void*, IssuedHandle> issued_handles;
    std::size_t issued_handle_limit{kMaxIssuedHandles};  // capacity of issued_handles (fixed before guest code runs)
    // The guest's virtual-memory limit in bytes (private_win32.cpp, V3A-8): 0 is the default, the Series S
    // title-accessible budget; a console runtime provider sets its profile's budget while it attaches
    // (GuestProcessServices::set_title_memory_limit). Fixed before guest code runs.
    std::uint64_t guest_virtual_limit{0};
    mutable std::mutex handles_mutex;
    // ---- Handles, files, FLS, host modules, logs (guarded by mutex) ----------------------------
    std::vector<kernel::GuestHandle> guest_thread_handles;  // closed at teardown
    std::array<FlsSlot, kMaxFlsSlots> fls_slots{};
    std::vector<HostModuleRef> host_modules;
    std::vector<std::unique_ptr<std::array<std::byte, 64>>> provider_module_tags;  // handles of provider-only modules
    std::vector<std::string> debug_log;
    std::uint64_t debug_log_dropped{0};
    std::vector<std::pair<std::string, std::string>> rejected_imports;  // (module, symbol) of this load
    std::unordered_map<std::uintptr_t, std::pair<ImportDisposition, std::string>> address_dispositions;
    std::uint64_t runtime_rejections{0};  // call-time refusals (write/spawn/escape)
    std::vector<RefusalRecord> refusal_records;  // first kMaxRefusalRecords refusals
    std::uint64_t refusal_records_dropped{0};

    // ---- Run facts (lock-free; read through GuestProcess::run_facts) -----------------------------
    mutable std::array<std::atomic<std::uint64_t>, kServiceKindCount> service_calls{};
    mutable std::atomic<bool> first_service_event{false};
    std::atomic<bool> main_thread_started{false};
    std::atomic<std::uint32_t> main_host_thread_id{0};
    mutable std::atomic<bool> main_thread_import_activity{false};  // an interposed import ran on the main thread
    std::atomic<bool> main_thread_fault_filtered{false};   // an SEH exception reached the main thread's filter
    std::atomic<bool> main_thread_finished{false};
    std::atomic<bool> main_thread_finish_faulted{false};
    std::atomic<std::uint32_t> initializer_tables_started{0};
    std::atomic<std::uint32_t> initializer_tables_completed{0};
    std::atomic<std::uint64_t> initializer_entries_run{0};
    std::atomic<int> fault_state{0};  // 0 none, 1 being written, 2 complete
    FaultCapture first_fault{};

    // Counts one runtime-service call for gate G4 (and the first service event for G3). Cheap: two
    // relaxed atomic operations and a thread-local read.
    void note_service(ServiceKind kind) const noexcept;
    // Marks that guest code reached an interposed import on the guest main thread.
    void note_main_thread_activity() const noexcept;

    // Providers told when a guest thread ends (AbiProvider::on_guest_thread_exit). Written by
    // GuestProcess before the first guest thread exists; thread_exit_notifications is cleared at
    // teardown before the providers release their per-guest state, so a stranded thread that
    // finishes later never reaches a provider that was already detached.
    std::vector<AbiProvider*> thread_exit_providers;
    std::atomic<bool> thread_exit_notifications{false};
    // Held shared around every provider notification made from a guest thread and exclusively by
    // teardown while it clears thread_exit_notifications: a notification is either finished or
    // never made by the time providers detach (a stranded thread cannot be inside one).
    mutable std::shared_mutex provider_notify_mutex;
    // Notifies providers that the guest began to exit (AbiProvider::on_guest_exit_begin). At most
    // once per guest process: every exit path calls it before any atexit handler, static or
    // thread_local destructor runs, and the first call wins.
    void notify_exit_begin() const noexcept;
    mutable std::atomic<bool> exit_begin_notified{false};
    // Notifies providers that the calling guest thread ended (AbiProvider::on_guest_thread_exit).
    void notify_thread_exit() const noexcept;

    ThreadHookContext hook_main{};
    ThreadHookContext hook_worker{};

    // The guest's private C/C++ runtime instance (ADR-062; the only runtime mode). Set by
    // GuestProcess::resolve_imports before the first guest thread; nullptr only before that.
    PrivateRuntimeState* priv{nullptr};

    mutable std::mutex mutex;  // Level 5.65 leaf.

    // ---- Helpers ------------------------------------------------------------------------------
    // First caller wins: records cause/code and (optionally) signals exit_event. Returns true for
    // the winner. Lock-free (X12): it never waits, so the host's end of the guest can always claim and signal.
    bool claim_exit(ExitCause cause, std::uint32_t code, std::uint32_t fault = 0u, bool signal = true) noexcept;
    // Overwrites the recorded exit status (claiming it if nobody has). Used while the exit phase is
    // still in progress: a fault or a process-terminating call during the exit callbacks decides
    // how the process ends, as natively.
    void replace_exit_status(ExitCause cause, std::uint32_t code, std::uint32_t fault) noexcept;
    // Requests cancellation of every guest thread (sets cancellation_signalled, signals exit_event, then
    // calls on_exit_signalled).
    void signal_exit() noexcept;
    // Private runtime (V3B-13): called by every signal_exit() after cancellation is signalled - it resumes the
    // guest threads the guest left suspended so they reach a cancellation point. Must be idempotent, must
    // not call guest code and must not wait on anything a guest thread can hold or keep busy - `mutex`
    // included: it logs nothing (X12; its lines are written at teardown). Set before the first guest thread
    // starts; nullptr otherwise.
    void (*on_exit_signalled)(GuestRuntime&) noexcept {nullptr};
    [[nodiscard]] std::uint32_t exit_code_snapshot() const noexcept { return exit_status.load().code; }
    // True once guest threads are to be cancelled (NOT merely once an exit was claimed: the exit
    // callbacks run before cancellation).
    [[nodiscard]] bool exit_requested() const noexcept {
        return cancellation_signalled.load(std::memory_order_acquire);
    }
    // True while an exit path has claimed the exit and its callbacks have not finished.
    [[nodiscard]] bool exit_phase_in_progress() const noexcept {
        return exit_claimed.load(std::memory_order_acquire) && !exit_requested();
    }

    // Guest path (absolute under guest_root, or relative to it) -> sandbox-relative path.
    // Records a diagnostic and fails with PermissionDenied for anything else (a path on the writable
    // mounted drive included: it is not a package path).
    [[nodiscard]] core::Result<std::filesystem::path> resolve_guest_read_path(
        std::wstring_view guest_path) const noexcept;
    // Same, returning the host path (sandbox root joined, containment re-checked).
    [[nodiscard]] core::Result<std::filesystem::path> resolve_guest_host_path(
        std::wstring_view guest_path) const noexcept;
    std::filesystem::path sandbox_root;  // canonical host root of the guest package

    // ---- The writable mounted drive (GuestProcessServices::mount_writable_drive) -------------------
    // At most one per guest process. `writable_root` is written once, before `writable_letter` is
    // published (release); both stay unchanged until the GuestRuntime is destroyed with its process.
    // Paths on that letter go through the SAME Win32 normalization and escape checks as package paths
    // (resolve_guest_path); only the root differs.
    enum class GuestArea : std::uint8_t { Package, Writable };
    struct GuestPathRef {
        GuestArea area{GuestArea::Package};
        std::filesystem::path rel;  // relative to the area's root (empty: the root itself)
    };
    // Upper-case letter of the writable mounted drive, 0 when none is mounted.
    [[nodiscard]] wchar_t writable_drive_letter() const noexcept {
        return writable_letter.load(std::memory_order_acquire);
    }
    // Does `guest_path` name the writable mounted drive ("Z:..." after '/' -> '\'; lexical, no resolution)?
    [[nodiscard]] bool names_writable_drive(std::wstring_view guest_path) const noexcept;
    // Either area: the guest path normalized and escape-checked against the root of the drive it names
    // (relative and rooted paths name the package). Fails like resolve_guest_read_path.
    [[nodiscard]] core::Result<GuestPathRef> resolve_guest_path(std::wstring_view guest_path) const noexcept;
    // Host path of `rel` in `area`: root joined, canonicalized (reparse points resolved), and still inside
    // the root afterwards (PermissionDenied otherwise).
    [[nodiscard]] core::Result<std::filesystem::path> area_host_path(GuestArea area,
                                                                     const std::filesystem::path& rel) const noexcept;
    // resolve_guest_path + area_host_path: the host path of a guest path on either drive.
    [[nodiscard]] core::Result<std::filesystem::path> resolve_guest_any_host_path(
        std::wstring_view guest_path) const noexcept;
    std::atomic<wchar_t> writable_letter{0};
    std::filesystem::path writable_root;  // canonical host directory of the mounted drive
    std::mutex mount_mutex;               // serializes mount_writable_drive (leaf)

    // Host module directory (allow-listed names only; System32 search only).
    // `load` = false only looks up modules already acquired (GetModuleHandle semantics).
    [[nodiscard]] void* host_module(std::string_view dll_name, bool load = true) noexcept;
    [[nodiscard]] std::optional<std::string> host_module_name(void* hmodule) const;
    void release_host_modules() noexcept;
    // Handle of a console runtime module (normalized name, see is_provider_only_module): created on
    // first use, stable until teardown. nullptr when the name is not such a module.
    [[nodiscard]] void* provider_module(std::string_view normalized_name) noexcept;
    [[nodiscard]] bool is_provider_module(void* hmodule) const noexcept;

    // Ledger helpers.
    void record_import(std::string_view provider, std::string_view module, std::string_view symbol,
                       std::uint16_t ordinal, bool by_ordinal, ImportDisposition d,
                       std::uintptr_t address, std::string_view reason = {}) noexcept;
    void note_rejected_import(std::string_view module, std::string_view symbol) noexcept;

    // Records a call-time refusal (write/create/delete/spawn/escape) as a diagnostic and, bounded,
    // as a RefusalRecord. The two-argument form attributes the refusal to KERNEL32.dll.
    void record_refusal(std::string_view what, std::string_view detail) noexcept;
    void record_refusal(std::string_view module, std::string_view what, std::string_view detail) noexcept;
    void append_debug_log(std::string line) noexcept;

    // Builds the command lines and the environment blocks from configuration.
    [[nodiscard]] core::Status prepare_startup_state(
        const std::vector<std::wstring>& arguments,
        const std::vector<std::pair<std::wstring, std::wstring>>& environment_in) noexcept;
    // Rebuilds the environment blocks after a mutation. Caller holds `mutex`.
    void rebuild_environment_views_unlocked();

    // Address of a guest module containing `p`, or 0.
    [[nodiscard]] std::uintptr_t guest_module_base_for(const void* p) const noexcept;
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

// ---- Current-runtime binding -------------------------------------------------------------------
[[nodiscard]] GuestRuntime* current_runtime() noexcept;
// True on the guest main thread (set by its on_start hook).
[[nodiscard]] bool on_guest_main_thread() noexcept;
// Counts one service call on the current runtime (no-op without one).
void note_service_call(ServiceKind kind) noexcept;
void bind_thread_runtime(GuestRuntime* rt) noexcept;
// Process-wide active runtime. Fails (returns false) if another runtime is already active.
[[nodiscard]] bool activate_runtime(GuestRuntime* rt) noexcept;
void deactivate_runtime(GuestRuntime* rt) noexcept;

// ---- Guest threads ------------------------------------------------------------------------------
// Creates an anchored guest thread running `entry(arg)` (entry must lie inside the guest EXE).
// Returns a real, waitable host thread handle that the runtime tracks (closed through the
// interposed CloseHandle or at teardown) and the host thread id.
struct CreatedGuestThread {
    void* host_handle{nullptr};
    std::uint32_t host_thread_id{0};
    kernel::GuestThreadId guest_id{};
};
// `stack_size`/`stack_is_reservation` are the guest's CreateThread/_beginthreadex arguments
// (0 = the guest image's SizeOfStackReserve, as natively); see guest_stack_reserve.
// With a private runtime the entry may also lie inside a private runtime module;
// `host_trampoline` marks `entry` as a host function of the runtime itself (thread-pool work).
// `suspended` (CREATE_SUSPENDED): the thread starts when the guest resumes it through the returned
// handle; natively the C runtime's _beginthread creates its threads that way.
[[nodiscard]] core::Result<CreatedGuestThread> create_guest_thread(
    GuestRuntime& rt, std::uintptr_t entry, std::uint64_t arg, bool is_main, std::string_view debug_name,
    std::uint64_t stack_size = 0u, bool stack_is_reservation = false, bool host_trampoline = false,
    bool suspended = false) noexcept;
// Host stack reservation for a guest thread (ADR-061 item 6), computed as Windows does from the
// requested size, STACK_SIZE_PARAM_IS_A_RESERVATION and the guest image's SizeOfStackReserve.
// Returns 0 when that equals the host default (the unchanged std::thread path); fails with
// ERROR_NOT_ENOUGH_MEMORY above kernel::kMaxGuestStackReserve.
[[nodiscard]] core::Result<std::uint64_t> guest_stack_reserve(const GuestRuntime& rt, std::uint64_t size,
                                                              bool is_reservation) noexcept;

// Hooks shared by every guest thread (`is_main` selects main-thread exit semantics).
[[nodiscard]] kernel::GuestThreadHooks make_guest_thread_hooks(GuestRuntime& rt, bool is_main) noexcept;

// ---- Exit path (ADR-055) --------------------------------------------------------------------------
// Ends the calling guest thread without unwinding guest frames. Never returns.
[[noreturn]] void end_current_guest_thread(std::uint32_t code) noexcept;
// Process-terminating request from guest code (ExitProcess - which the private runtime's exit,
// _exit and quick_exit end in -, abort/terminate, TerminateProcess(self), fail-fast). Claims the
// exit (first wins), notifies the providers, signals cancellation and ends the calling thread.
// Never returns.
[[noreturn]] void terminate_guest_process(ExitCause cause, std::uint32_t code, ExitFlavor flavor) noexcept;
// The guest called exit() or quick_exit() of its private runtime, which is about to run the atexit
// handlers and the static and thread_local destructors itself and then call ExitProcess. Claims the
// exit for the calling thread (first wins) and notifies the providers (exit begin) before any of
// those runs, then returns so the runtime's own function proceeds. Returns as well for a nested call
// from the exiting thread's own callbacks (the runtime handles it). A call on another thread while
// the exit callbacks run blocks until the process ends, and one after the exit was signalled ends
// the calling thread.
void begin_private_runtime_exit(GuestRuntime& rt, std::uint32_t code) noexcept;
// abort() or terminate() of the guest's private runtime was entered on the calling thread. Without
// _CALL_REPORTFAULT the runtime ends the process with _exit(3); the exit that follows on this thread
// is then reported as an abort (AbortOrTerminate, code 3).
void note_private_runtime_abort() noexcept;
// D-5 (W2B-14): a guest fault about to leave a window procedure across a user-mode callback
// boundary (natively the process ends with STATUS_FATAL_USER_CALLBACK_EXCEPTION). Both run on the
// faulting guest thread inside an SEH filter of the window provider's trampoline.
// Applies the guest fault filter exactly as the thread's base frame does (hook_fault_filter: the
// guest's SetUnhandledExceptionFilter filter, then the first-fault capture with the ORIGINAL
// exception record). No locks, no allocation. Returns the filter's verdict.
[[nodiscard]] std::int32_t apply_guest_fault_filter(GuestRuntime& rt, void* exception_pointers) noexcept;
// Ends the calling guest thread - and the guest process - because of an unhandled fault: claims
// the exit as UnhandledFault with `exit_status` and `fault_code` (as hook_on_finish does for a
// fault that reached the base frame), signals the exit and leaves through the ADR-055 anchored
// exit path. Precondition: the calling thread is an anchored guest thread of `rt`.
[[noreturn]] void end_guest_thread_for_fault(GuestRuntime& rt, std::uint32_t exit_status,
                                             std::uint32_t fault_code) noexcept;
// If cancellation was requested, ends the calling guest thread (call from blocking interposers).
void exit_thread_if_cancelled() noexcept;
// Waits on `handles` plus the exit event (if the caller is a guest thread). Returns the
// WaitForMultipleObjectsEx result; ends the calling guest thread when the exit event fires.
[[nodiscard]] std::uint32_t cancellable_wait(
    void* const* handles, std::uint32_t count, bool wait_all, std::uint32_t timeout_ms, bool alertable) noexcept;

// ---- FLS ------------------------------------------------------------------------------------------
// The calling thread's FLS value array (kMaxFlsSlots entries).
[[nodiscard]] void** thread_fls_values() noexcept;
// FlsFree of slot `i` (< kMaxFlsSlots) on the calling thread (X13, V3B-24; see the definition). False when the
// slot is not allocated (or another thread is freeing it).
[[nodiscard]] bool free_fls_slot(GuestRuntime& rt, std::size_t i) noexcept;
// FlsGetValue / FlsSetValue of slot `i` (< kMaxFlsSlots) on the calling thread. False when the slot is not
// allocated. A value set before the slot was last freed reads as NULL (X13).
[[nodiscard]] bool thread_fls_get(GuestRuntime& rt, std::size_t i, void** value) noexcept;
[[nodiscard]] bool thread_fls_set(GuestRuntime& rt, std::size_t i, void* value) noexcept;

// ---- Small utilities -----------------------------------------------------------------------------
[[nodiscard]] std::wstring widen_acp(std::string_view s);
[[nodiscard]] std::string narrow_acp(std::wstring_view s);
[[nodiscard]] std::string narrow_utf8(std::wstring_view s);
[[nodiscard]] bool iequals_ascii(std::string_view a, std::string_view b) noexcept;
[[nodiscard]] bool istarts_with_ascii(std::string_view s, std::string_view prefix) noexcept;
[[nodiscard]] std::string normalize_dll_name(std::string_view name);
// True for module names the spec allows to be bound to host DLLs (section 2.1 / 3).
[[nodiscard]] bool is_allow_listed_host_module(std::string_view normalized_name) noexcept;
// Console runtime modules (ADR-063): DLLs that exist on the console only, served by an ABI provider.
[[nodiscard]] bool is_provider_only_module(std::string_view normalized_name) noexcept;

}  // namespace pz::abi::detail
