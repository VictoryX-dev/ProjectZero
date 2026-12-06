// SPDX-License-Identifier: GPL-3.0-or-later
// SPIKE R / R1: the private runtime's KERNEL32/KERNELBASE/ntdll overrides and their table.
// R2: handle provenance and the explicit private-mode import policy (no blanket fallback).
#include "private_internal.hpp"

#include "guest_memory_observation.hpp"
#include "guest_physical_memory.hpp"

#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "pz/exec/module_loader.hpp"
#include "pz/exec/win32_shim_internal.hpp"
#include "pz/kernel/filesystem.hpp"
#include "pz/kernel/guest_thread.hpp"
#include "pz/memory/memory_budget.hpp"

namespace pz::abi::detail::priv {

// ---- Handle provenance (R2) ------------------------------------------------------------------------------
// Every handle-taking function served to guest modules in private mode classifies the value first:
// only handles this guest was issued (by a provider, or duplicated from one it was issued) and its own
// pseudo handles reach a real API; any other value fails with ERROR_INVALID_HANDLE and the attempt is
// recorded as a runtime refusal. Classification precedes every delegation, so a foreign value never
// reaches a pz_kernel32 / shim path that serves host objects.

GuestHandleKind classify_guest_handle(HANDLE h) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        return GuestHandleKind::Foreign;
    }
    if (h == ::GetCurrentProcess()) {
        return GuestHandleKind::PseudoProcess;
    }
    if (h == ::GetCurrentThread()) {
        return GuestHandleKind::PseudoThread;
    }
    if (h == nullptr) {
        return GuestHandleKind::Foreign;
    }
    if (PrivateRuntimeState* const st = rt->priv; st != nullptr) {
        std::lock_guard lock{st->mutex};
        if (st->owned_handles.contains(h)) {
            return GuestHandleKind::Owned;
        }
    }
    {
        std::lock_guard lock{rt->handles_mutex};
        if (const auto it = rt->issued_handles.find(h); it != rt->issued_handles.end()) {
            switch (it->second.kind) {
                case IssuedKind::Thread:
                    return GuestHandleKind::IssuedThread;
                case IssuedKind::FindFile:
                    return GuestHandleKind::FindFile;
                default:
                    return GuestHandleKind::IssuedSync;
            }
        }
    }
    if (rt->shim != nullptr) {
        if (exec::shim_internal::host_event_for(*rt->shim, h) != nullptr) {
            return GuestHandleKind::ShimEvent;
        }
        if (exec::shim_internal::is_file_handle(*rt->shim, h)) {
            return GuestHandleKind::ShimFile;
        }
    }
    return GuestHandleKind::Foreign;
}

void refuse_foreign_handle(std::string_view function, HANDLE h) noexcept {
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        char why[96];
        (void)std::snprintf(why, sizeof(why), "handle 0x%llX was not issued to this guest",
                            static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(h)));
        rt->record_refusal(function, why);
    }
    set_err(ERROR_INVALID_HANDLE);
}

namespace {

// Kind of `h`; a foreign value is refused (recorded, ERROR_INVALID_HANDLE) and reported as Foreign.
GuestHandleKind admit(std::string_view function, HANDLE h) noexcept {
    const GuestHandleKind k = classify_guest_handle(h);
    if (k == GuestHandleKind::Foreign) {
        refuse_foreign_handle(function, h);
    }
    return k;
}

// Real-object functions: the guest's own real handles reach the host API, nothing else does.
template <typename R, typename F>
R if_real(std::string_view function, HANDLE h, R fail, F&& f) noexcept {
    const GuestHandleKind k = admit(function, h);
    if (!is_real_guest_handle(k)) {
        if (k != GuestHandleKind::Foreign) {
            set_err(ERROR_INVALID_HANDLE);  // the guest's own handle of a kind this function does not take
        }
        return fail;
    }
    return f();
}

void own_handle(HANDLE h) noexcept {
    if (PrivateRuntimeState* const st = cur(); st != nullptr && h != nullptr && h != INVALID_HANDLE_VALUE) {
        std::lock_guard lock{st->mutex};
        try {
            st->owned_handles.insert(h);
        } catch (...) {
        }
    }
}

// A guest-owned handle opened on the writable mounted drive (or a duplicate of one): its file may be changed
// through the handle. Every other owned handle (package files, standard handles, NUL) stays read-only there.
void mark_writable(HANDLE h) noexcept {
    if (PrivateRuntimeState* const st = cur(); st != nullptr && h != nullptr && h != INVALID_HANDLE_VALUE) {
        std::lock_guard lock{st->mutex};
        try {
            st->writable_handles.insert(h);
        } catch (...) {
            // Out of memory: the handle stays usable for I/O; only the by-handle changes are refused.
        }
    }
}

bool is_writable_handle(HANDLE h) noexcept {
    PrivateRuntimeState* const st = cur();
    if (st == nullptr) {
        return false;
    }
    std::lock_guard lock{st->mutex};
    return st->writable_handles.contains(h);
}

int std_index(DWORD which) noexcept {
    switch (which) {
        case STD_INPUT_HANDLE:
            return 0;
        case STD_OUTPUT_HANDLE:
            return 1;
        case STD_ERROR_HANDLE:
            return 2;
        default:
            return -1;
    }
}

}  // namespace

HANDLE WINAPI p_GetStdHandle(DWORD which) noexcept {
    PrivateRuntimeState* const st = cur();
    const int i = std_index(which);
    if (st == nullptr || i < 0) {
        set_err(ERROR_INVALID_HANDLE);
        return INVALID_HANDLE_VALUE;
    }
    std::lock_guard lock{st->mutex};
    return st->std_handles[i];
}

BOOL WINAPI p_SetStdHandle(DWORD which, HANDLE h) noexcept {
    PrivateRuntimeState* const st = cur();
    const int i = std_index(which);
    if (st == nullptr || i < 0) {
        set_err(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    std::lock_guard lock{st->mutex};
    st->std_handles[i] = h;  // per guest; the host's standard handles are never changed
    return TRUE;
}

BOOL WINAPI p_WriteFile(HANDLE h, LPCVOID b, DWORD n, LPDWORD w, LPOVERLAPPED ov) noexcept {
    const GuestHandleKind k = admit("WriteFile", h);
    if (k == GuestHandleKind::ShimFile) {
        const auto f = prev_fn<decltype(&::WriteFile)>(PrevFn::WriteFile);  // pz_kernel32's: tells the observer
        return (f != nullptr) ? f(h, b, n, w, ov) : FALSE;
    }
    if (!is_real_guest_handle(k)) {
        if (k != GuestHandleKind::Foreign) {
            set_err(ERROR_INVALID_HANDLE);
        }
        return FALSE;
    }
    (void)prepare_guest_access(b, n, GuestMemoryAccess::Read);  // the host kernel reads the title's buffer
    const std::uint64_t t = io_cancel_begin(h);
    const BOOL ok = ::WriteFile(h, b, n, w, ov);
    io_cancel_end(t);
    return ok;
}

BOOL WINAPI p_ReadFile(HANDLE h, LPVOID b, DWORD n, LPDWORD r, LPOVERLAPPED ov) noexcept {
    const GuestHandleKind k = admit("ReadFile", h);
    if (k == GuestHandleKind::ShimFile) {
        const auto f = prev_fn<decltype(&::ReadFile)>(PrevFn::ReadFile);  // pz_kernel32's: tells the observer
        return (f != nullptr) ? f(h, b, n, r, ov) : FALSE;
    }
    if (!is_real_guest_handle(k)) {
        if (k != GuestHandleKind::Foreign) {
            set_err(ERROR_INVALID_HANDLE);
        }
        return FALSE;
    }
    (void)prepare_guest_access(b, n, GuestMemoryAccess::Write);  // the host kernel writes the title's buffer
    const std::uint64_t t = io_cancel_begin(h);  // blocking reads of pipes and consoles are cancellation points
    const BOOL ok = marked_read_file(h, b, n, r, ov);
    io_cancel_end(t);
    return ok;
}

DWORD WINAPI p_GetFileType(HANDLE h) noexcept {
    const GuestHandleKind k = admit("GetFileType", h);
    if (k == GuestHandleKind::ShimFile) {
        const auto f = prev_fn<decltype(&::GetFileType)>(PrevFn::GetFileType);
        return (f != nullptr) ? f(h) : FILE_TYPE_UNKNOWN;
    }
    if (!is_real_guest_handle(k)) {
        if (k != GuestHandleKind::Foreign) {
            set_err(ERROR_INVALID_HANDLE);
        }
        return FILE_TYPE_UNKNOWN;
    }
    return ::GetFileType(h);
}

BOOL WINAPI p_CloseHandle(HANDLE h) noexcept {
    switch (admit("CloseHandle", h)) {
        case GuestHandleKind::Foreign:
            return FALSE;
        case GuestHandleKind::PseudoProcess:
        case GuestHandleKind::PseudoThread:
            return TRUE;  // closing a pseudo handle has no effect (natively too)
        case GuestHandleKind::Owned: {
            bool mine = false;
            if (PrivateRuntimeState* const st = cur(); st != nullptr) {
                std::lock_guard lock{st->mutex};
                mine = st->owned_handles.erase(h) != 0u;
                if (mine) {
                    (void)st->writable_handles.erase(h);
                }
            }
            if (mine) {
                return ::CloseHandle(h);
            }
            set_err(ERROR_INVALID_HANDLE);  // closed concurrently by another guest thread
            return FALSE;
        }
        default: {
            // Issued sync objects / threads, find handles (refused there) and shim objects: the
            // provider that issued the value closes it and drops its record.
            const auto f = prev_fn<decltype(&::CloseHandle)>(PrevFn::CloseHandle);
            return (f != nullptr) ? f(h) : FALSE;
        }
    }
}

BOOL WINAPI p_DuplicateHandle(HANDLE sp, HANDLE src, HANDLE tp, LPHANDLE out, DWORD access, BOOL, DWORD opt) noexcept {
    PrivateRuntimeState* const st = cur();
    // Both process handles must name the guest's own process (only the pseudo handle does).
    if (admit("DuplicateHandle", sp) != GuestHandleKind::PseudoProcess ||
        admit("DuplicateHandle", tp) != GuestHandleKind::PseudoProcess) {
        set_err(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    const GuestHandleKind k = admit("DuplicateHandle", src);
    if (k == GuestHandleKind::Foreign) {
        return FALSE;
    }
    if (st == nullptr || out == nullptr) {
        set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!is_real_guest_handle(k)) {
        // Find handles and the shim's synthetic file handles are not kernel handles.
        set_err(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    // The source is closed through the guest's CloseHandle (so the provider that issued it drops its
    // record), never by DUPLICATE_CLOSE_SOURCE behind that provider's back.
    const DWORD real_opt = opt & ~static_cast<DWORD>(DUPLICATE_CLOSE_SOURCE);
    const bool src_writable = is_writable_handle(src);
    const BOOL ok = ::DuplicateHandle(sp, src, tp, out, access, FALSE, real_opt);
    if (ok) {
        own_handle(*out);
        if (src_writable) {
            mark_writable(*out);
        }
    }
    if ((opt & DUPLICATE_CLOSE_SOURCE) != 0u && k != GuestHandleKind::PseudoProcess &&
        k != GuestHandleKind::PseudoThread) {
        (void)p_CloseHandle(src);  // natively the source is closed even when the duplication fails
    }
    return ok;
}

BOOL WINAPI p_GetConsoleMode(HANDLE h, LPDWORD m) noexcept {
    return if_real<BOOL>("GetConsoleMode", h, FALSE, [&] { return ::GetConsoleMode(h, m); });
}
BOOL WINAPI p_SetConsoleMode(HANDLE h, DWORD m) noexcept {
    return if_real<BOOL>("SetConsoleMode", h, FALSE, [&] { return ::SetConsoleMode(h, m); });
}
BOOL WINAPI p_WriteConsoleW(HANDLE h, const VOID* b, DWORD n, LPDWORD w, LPVOID r) noexcept {
    return if_real<BOOL>("WriteConsoleW", h, FALSE, [&] {
        (void)prepare_guest_access(b, std::size_t{n} * sizeof(wchar_t), GuestMemoryAccess::Read);
        const std::uint64_t t = io_cancel_begin(h);
        const BOOL ok = ::WriteConsoleW(h, b, n, w, r);
        io_cancel_end(t);
        return ok;
    });
}
BOOL WINAPI p_ReadConsoleW(HANDLE h, LPVOID b, DWORD n, LPDWORD r, PCONSOLE_READCONSOLE_CONTROL c) noexcept {
    return if_real<BOOL>("ReadConsoleW", h, FALSE, [&] {
        (void)prepare_guest_access(b, std::size_t{n} * sizeof(wchar_t), GuestMemoryAccess::Write);
        const std::uint64_t t = io_cancel_begin(h);
        const BOOL ok = marked_read_console_w(h, b, n, r, c);
        io_cancel_end(t);
        return ok;
    });
}
BOOL WINAPI p_ReadConsoleInputW(HANDLE h, PINPUT_RECORD b, DWORD n, LPDWORD r) noexcept {
    return if_real<BOOL>("ReadConsoleInputW", h, FALSE, [&] {
        (void)prepare_guest_access(b, std::size_t{n} * sizeof(INPUT_RECORD), GuestMemoryAccess::Write);
        const std::uint64_t t = io_cancel_begin(h);
        const BOOL ok = marked_read_console_input_w(h, b, n, r);
        io_cancel_end(t);
        return ok;
    });
}
BOOL WINAPI p_PeekConsoleInputA(HANDLE h, PINPUT_RECORD b, DWORD n, LPDWORD r) noexcept {
    return if_real<BOOL>("PeekConsoleInputA", h, FALSE, [&] {
        (void)prepare_guest_access(b, std::size_t{n} * sizeof(INPUT_RECORD), GuestMemoryAccess::Write);
        return ::PeekConsoleInputA(h, b, n, r);
    });
}
BOOL WINAPI p_GetNumberOfConsoleInputEvents(HANDLE h, LPDWORD n) noexcept {
    return if_real<BOOL>("GetNumberOfConsoleInputEvents", h, FALSE, [&] { return ::GetNumberOfConsoleInputEvents(h, n); });
}
BOOL WINAPI p_FlushFileBuffers(HANDLE h) noexcept {
    return if_real<BOOL>("FlushFileBuffers", h, FALSE, [&] {
        const std::uint64_t t = io_cancel_begin(h);  // a flush of a pipe waits for the reader
        const BOOL ok = ::FlushFileBuffers(h);
        io_cancel_end(t);
        return ok;
    });
}
BOOL WINAPI p_GetFileInformationByHandle(HANDLE h, LPBY_HANDLE_FILE_INFORMATION i) noexcept {
    return if_real<BOOL>("GetFileInformationByHandle", h, FALSE, [&] {
        (void)prepare_guest_access(i, sizeof(*i), GuestMemoryAccess::Write);
        return ::GetFileInformationByHandle(h, i);
    });
}
BOOL WINAPI p_GetFileInformationByHandleEx(HANDLE h, FILE_INFO_BY_HANDLE_CLASS c, LPVOID b, DWORD n) noexcept {
    return if_real<BOOL>("GetFileInformationByHandleEx", h, FALSE, [&]() -> BOOL {
        // A file of the writable drive never names its host path to the guest (FileNameInfo,
        // FileNormalizedNameInfo = 24 give the path on the host volume).
        if ((c == FileNameInfo || static_cast<int>(c) == 24) && is_writable_handle(h)) {
            if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
                rt->record_refusal("GetFileInformationByHandleEx", "file name classes of a writable-drive file (host path)");
            }
            set_err(ERROR_ACCESS_DENIED);
            return FALSE;
        }
        (void)prepare_guest_access(b, n, GuestMemoryAccess::Write);
        return ::GetFileInformationByHandleEx(h, c, b, n);
    });
}

BOOL WINAPI p_SetConsoleCtrlHandler(PHANDLER_ROUTINE fn, BOOL add) noexcept {
    PrivateRuntimeState* const st = cur();
    GuestRuntime* const rt = current_runtime();
    if (st == nullptr || fn == nullptr) {
        if (rt != nullptr) {
            rt->record_refusal("SetConsoleCtrlHandler", "changing the process-wide Ctrl+C disposition");
        }
        set_err(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    std::lock_guard lock{st->mutex};
    if (add && st->quarantined.load(std::memory_order_acquire)) {
        // V3B-5: quarantine removed this guest's handlers from the host process; a stranded guest thread
        // must not register one again (the host's console control events would enter guest code).
        if (rt != nullptr) {
            rt->record_refusal("SetConsoleCtrlHandler", "the guest is quarantined: no console control handler is registered");
        }
        set_err(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    const BOOL ok = ::SetConsoleCtrlHandler(fn, add);
    if (ok) {
        try {
            if (add) {
                st->ctrl_handlers.push_back(reinterpret_cast<void*>(fn));
            } else if (auto it = std::find(st->ctrl_handlers.begin(), st->ctrl_handlers.end(), reinterpret_cast<void*>(fn));
                       it != st->ctrl_handlers.end()) {
                st->ctrl_handlers.erase(it);
            }
        } catch (...) {
        }
    }
    return ok;
}

UINT WINAPI p_SetErrorMode(UINT mode) noexcept {
    PrivateRuntimeState* const st = cur();
    if (st == nullptr) {
        return 0u;
    }
    std::lock_guard lock{st->mutex};
    const UINT prev = st->error_mode;
    st->error_mode = mode;  // per guest; the host's error mode is never changed
    return prev;
}

// ---- CPU features and the fast-fail fallback --------------------------------------------------------------
// __fastfail (int 29h) ends the whole host process and cannot be intercepted in-process, so
// PF_FASTFAIL_AVAILABLE is reported absent to guest modules. Every runtime path that checks it first
// (abort with _CALL_REPORTFAULT, hence terminate; _invoke_watson; __report_gsfailure;
// __scrt_fastfail) then takes its documented fallback: UnhandledExceptionFilter, then
// TerminateProcess(self) or _exit. Natively those paths fast-fail: the process ends with
// STATUS_STACK_BUFFER_OVERRUN and no guest code runs again. The fallback is recognised by where it
// is reached from - a private runtime module, on a thread that was just told fast-fail is absent -
// and the guest ends as a fast-fail is reported (AbortOrTerminate, 0xC0000409),
// keeping the condition the fallback reported (exception or exit code). No application heuristic.
//
// The guest EXE's own image carries runtime code that takes the same fallback (V3B-9): the /GS check
// (__report_gsfailure, __report_rangecheckfailure, __report_securityfailure: one shared fallback) and
// __scrt_fastfail. Measured natively (X4, a /MD release EXE that patches its own import table to report
// PF_FASTFAIL_AVAILABLE absent and log the calls), every one of them does, on the failing thread and from
// its own image:
//   1. IsProcessorFeaturePresent(PF_FASTFAIL_AVAILABLE)   -> FALSE
//   2. SetUnhandledExceptionFilter(NULL)
//   3. UnhandledExceptionFilter(&{record, context}) with a record built in place: ExceptionFlags exactly
//      EXCEPTION_NONCONTINUABLE, no chained record, ExceptionAddress == ContextRecord->Rip inside the image,
//      and either code STATUS_STACK_BUFFER_OVERRUN with one parameter (the FAST_FAIL_* code: 2 for /GS, 8 for
//      the range check, the caller's code for __report_securityfailure) or code STATUS_FATAL_APP_EXIT with
//      none (__scrt_fastfail);
//   4. whatever UnhandledExceptionFilter returned: TerminateProcess(self, STATUS_STACK_BUFFER_OVERRUN) for the
//      /GS family; __scrt_fastfail returns to its caller.
// The rule for a caller in the EXE image is that whole sequence: UnhandledExceptionFilter called from the
// image whose PF_FASTFAIL_AVAILABLE probe and SetUnhandledExceptionFilter(NULL) preceded it on this thread,
// with a record of exactly that shape. An application that probes the feature itself (crash reporters do)
// and later passes a real exception to UnhandledExceptionFilter from its own __except filter does not match
// (no SetUnhandledExceptionFilter(NULL) after the probe, a continuable record of another code) and reaches
// the filter as natively. The /GS family's TerminateProcess is never reached once its UnhandledExceptionFilter
// call was recognised, so TerminateProcess is recognised for private callers only.

namespace {

constexpr std::uint32_t kStatusStackBufferOverrun = 0xC0000409u;
constexpr std::uint32_t kStatusFatalAppExit = 0x40000015u;

// Set when a private runtime module asked for PF_FASTFAIL_AVAILABLE on this thread.
thread_local bool t_fastfail_denied = false;
// The EXE-image sequence (see above): the image whose code probed PF_FASTFAIL_AVAILABLE on this thread last,
// and whether that image then cleared the top-level filter.
thread_local std::uintptr_t t_exe_fastfail_probe = 0u;
thread_local bool t_exe_filter_cleared = false;

// The guest EXE's image base when `p` lies inside the EXE image (0 otherwise).
[[nodiscard]] std::uintptr_t exe_image_of(const void* p) noexcept {
    const GuestRuntime* const rt = current_runtime();
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    if (rt == nullptr || rt->priv == nullptr || rt->image_base == 0u || a < rt->image_base ||
        a - rt->image_base >= rt->image_size) {
        return 0u;
    }
    return rt->image_base;
}

[[noreturn]] void emulate_fastfail(std::uint32_t condition, const char* via) noexcept {
    if (PrivateRuntimeState* const st = cur(); st != nullptr) {
        std::uint32_t expected = 0u;
        if (st->fastfail_condition.compare_exchange_strong(expected, condition, std::memory_order_acq_rel)) {
            st->fastfail_via.store(via, std::memory_order_release);
        }
    }
    terminate_guest_process(ExitCause::AbortOrTerminate, kStatusStackBufferOverrun, ExitFlavor::Abort);
}

[[nodiscard]] bool fastfail_fallback(const void* ret) noexcept {
    return t_fastfail_denied && caller_is_private(ret);
}

// The EXE image's fallback (the measured sequence above, steps 1-3).
[[nodiscard]] bool exe_fastfail_fallback(const void* ret, const EXCEPTION_POINTERS* ep) noexcept {
    const std::uintptr_t image = exe_image_of(ret);
    if (image == 0u || image != t_exe_fastfail_probe || !t_exe_filter_cleared || ep == nullptr ||
        ep->ExceptionRecord == nullptr || ep->ContextRecord == nullptr) {
        return false;
    }
    const EXCEPTION_RECORD& r = *ep->ExceptionRecord;
    const auto code = static_cast<std::uint32_t>(r.ExceptionCode);
    const bool shape = (code == kStatusStackBufferOverrun && r.NumberParameters == 1u) ||
                       (code == kStatusFatalAppExit && r.NumberParameters == 0u);
    return shape && r.ExceptionFlags == EXCEPTION_NONCONTINUABLE && r.ExceptionRecord == nullptr &&
           reinterpret_cast<std::uintptr_t>(r.ExceptionAddress) == ep->ContextRecord->Rip &&
           exe_image_of(r.ExceptionAddress) == image;
}

}  // namespace

BOOL WINAPI p_IsProcessorFeaturePresent(DWORD feature) noexcept {
    if (feature == PF_FASTFAIL_AVAILABLE) {
        // Absent for every caller: __fastfail would end the whole host process. (Natively the feature is
        // present: an application that prints the answer sees a difference; nothing else depends on it.)
        if (caller_is_private(_ReturnAddress())) {
            t_fastfail_denied = true;
        } else if (const std::uintptr_t image = exe_image_of(_ReturnAddress()); image != 0u) {
            t_exe_fastfail_probe = image;
            t_exe_filter_cleared = false;
        }
        return FALSE;
    }
    return ::IsProcessorFeaturePresent(feature);
}

LPTOP_LEVEL_EXCEPTION_FILTER WINAPI p_SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER f) noexcept {
    if (const std::uintptr_t image = exe_image_of(_ReturnAddress());
        image != 0u && image == t_exe_fastfail_probe) {
        t_exe_filter_cleared = f == nullptr;  // step 2 of the EXE image's fallback (any other filter undoes it)
    }
    const auto prev = prev_fn<decltype(&::SetUnhandledExceptionFilter)>(PrevFn::SetUnhandledExceptionFilter);
    return (prev != nullptr) ? prev(f) : nullptr;
}

LONG WINAPI p_UnhandledExceptionFilter(EXCEPTION_POINTERS* ep) noexcept {
    if (exe_fastfail_fallback(_ReturnAddress(), ep)) {
        // The EXE image's /GS family (STATUS_STACK_BUFFER_OVERRUN) or __scrt_fastfail (STATUS_FATAL_APP_EXIT).
        emulate_fastfail(static_cast<std::uint32_t>(ep->ExceptionRecord->ExceptionCode), "UnhandledExceptionFilter");
    }
    if (fastfail_fallback(_ReturnAddress())) {
        // __acrt_call_reportfault / __raise_securityfailure: the record carries the condition
        // (STATUS_FATAL_APP_EXIT for abort, STATUS_INVALID_CRUNTIME_PARAMETER for watson, ...).
        const std::uint32_t condition = (ep != nullptr && ep->ExceptionRecord != nullptr)
                                            ? static_cast<std::uint32_t>(ep->ExceptionRecord->ExceptionCode)
                                            : 0u;
        emulate_fastfail(condition, "UnhandledExceptionFilter");
    }
    const auto f = prev_fn<decltype(&::UnhandledExceptionFilter)>(PrevFn::UnhandledExceptionFilter);
    return (f != nullptr) ? f(ep) : EXCEPTION_EXECUTE_HANDLER;
}

BOOL WINAPI p_TerminateProcess(HANDLE process, UINT code) noexcept {
    const GuestHandleKind k = admit("TerminateProcess", process);
    if (k == GuestHandleKind::Foreign) {
        return FALSE;
    }
    const bool self = k == GuestHandleKind::PseudoProcess ||
                      (k == GuestHandleKind::Owned && ::GetProcessId(process) == ::GetCurrentProcessId());
    if (self && fastfail_fallback(_ReturnAddress())) {
        emulate_fastfail(code, "TerminateProcess");
    }
    const auto f = prev_fn<decltype(&::TerminateProcess)>(PrevFn::TerminateProcess);
    if (f == nullptr) {
        set_err(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    return f(process, code);
}

PVOID NTAPI p_RtlPcToFileHeader(PVOID pc, PVOID* base) noexcept {
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        std::uintptr_t b = rt->guest_module_base_for(pc);
        if (b == 0u) {
            if (const PrivateModule* m = initializer_loops_owner(*rt, pc); m != nullptr) {
                b = m->base;  // V3A-22 (c): the EXE's _initterm / _initterm_e are code of the private ucrtbase
            }
        }
        if (b != 0u) {
            if (base != nullptr) {
                *base = reinterpret_cast<PVOID>(b);
            }
            return reinterpret_cast<PVOID>(b);
        }
    }
    return ::RtlPcToFileHeader(pc, base);
}

// ---- Process and thread exit -------------------------------------------------------------------------------
// ExitProcess is pz_kernel32's: the private runtime's DLL_PROCESS_DETACH runs from the exiting
// thread's finish hook (private_on_process_exit).

[[noreturn]] void WINAPI p_FreeLibraryAndExitThread(HMODULE, DWORD code) noexcept {
    end_current_guest_thread(code);
}

BOOL WINAPI p_DisableThreadLibraryCalls(HMODULE h) noexcept {
    PrivateRuntimeState* const st = cur();
    if (st != nullptr) {
        if (PrivateModule* const m = by_base(*st, h); m != nullptr) {
            m->thread_calls = false;
        }
    }
    return TRUE;
}

// ---- Per-guest state of the R2 policy (one active guest per host process) ---------------------------------

struct PzTpObj;  // thread-pool timer / wait object (below)

namespace {

// Modules a private runtime module loads at run time that are not runtime DLLs. LoadLibrary returns
// the real System32 module (mapped into the host, reference held per guest); GetProcAddress on it
// serves only what the import policy registered under `registry_dll` (measured on this machine:
// advapi32 and the security api-set are ADVAPI32.dll, the appmodel api-set is kernel.appcore.dll).
struct VirtualModule {
    std::string_view name;   // normalized, as the guest names it
    const wchar_t* host_name;
    std::string_view registry_dll;
};
constexpr VirtualModule kVirtualModules[] = {
    {"advapi32", L"advapi32.dll", "ADVAPI32.dll"},
    {"api-ms-win-security-systemfunctions-l1-1-0", L"api-ms-win-security-systemfunctions-l1-1-0.dll", "ADVAPI32.dll"},
    {"api-ms-win-appmodel-runtime-l1-1-2", L"api-ms-win-appmodel-runtime-l1-1-2.dll",
     "api-ms-win-appmodel-runtime-l1-1-2.dll"},
};
constexpr std::size_t kVirtualModuleCount = std::size(kVirtualModules);

// Modules deliberately not served to private runtime modules (Rejected: ledger entry naming the
// importing module, plus a refusal - the module exists natively, so the load fails visibly).
struct RejectedModule {
    std::string_view name;
    std::string_view reason;
};
constexpr RejectedModule kRejectedModules[] = {
    {"icu", "ICU (time-zone database of std::chrono::tzdb) is a host system library outside the allow-list"},
    // V3B-4 (measured natively with m11_x2_concrt_probe): concrt140 resolves combase!RoInitialize and
    // RoUninitialize and calls RoInitialize on its scheduler threads, which initializes COM/WinRT
    // apartment state of the whole host process. Not served; scheduler creation then fails visibly.
    {"combase", "COM/WinRT runtime: concrt140 calls RoInitialize on its scheduler threads, which creates "
                "process-wide COM apartment state in the host"},
};

// A thread created with CREATE_SUSPENDED that has not started its guest entry yet (below).
struct PzSuspendedStart {
    LPTHREAD_START_ROUTINE start{nullptr};
    LPVOID param{nullptr};
    HANDLE go{nullptr};  // manual-reset: the suspend count reached zero
    DWORD count{1};      // guarded by susp().m
};

// A suspension left at a point the safepoint rule could not confirm (V3B-20 fallbacks), for the debug log.
struct SafepointNote {
    DWORD tid{0};
    std::uintptr_t rip{0};
    std::uintptr_t ret{0};  // the system-call stub's return address (fallback (c))
    bool cap{false};        // fallback (d): still in host code after the bound
};

// Guest thread suspension (V3B-13). SuspendThread / ResumeThread act on the real thread, so their results are
// the native ones; this table remembers every guest thread the guest suspended so the exit can resume it.
// `m` is a leaf taken only by SuspendThread / ResumeThread, the CREATE_SUSPENDED start and the exit hook - never
// by any other service - and ::SuspendThread on another thread is called only with `m` held, so a thread the
// guest suspended can never hold it (a thread suspending itself does so after releasing it). Resuming at exit
// therefore never waits for a suspended thread, whatever other runtime lock that thread holds.
// X12 (V3B-25): `m` is a strict leaf. While it is held nothing allocates, logs or records, no other lock is taken
// and nothing waits (only non-blocking kernel calls on thread handles are made). The tables are therefore fixed
// arrays (kSuspendTableSlots each, scanned linearly, removal by swapping in the last entry); a table that is full
// refuses the call that needed a new entry - decided under `m`, recorded (record_refusal) after releasing it.
// t_suspend_leaf_held marks the holder (debug builds fail fast on a refusal or debug-log line recorded under it).
constexpr std::size_t kSuspendTableSlots = 4096u;
constexpr const char* kSuspendTableFull =
    "4096 guest threads are already recorded as suspended by the guest: no record for another, so it is not "
    "suspended (it could not be resumed at exit)";

struct NotStartedRecord {
    DWORD tid{0};                 // 0: reserved before its thread exists
    PzSuspendedStart* rec{nullptr};
};
struct RememberedThread {
    DWORD tid{0};
    HANDLE h{nullptr};            // the runtime's handle (kSuspendRecordAccess, owned)
};
struct SelfPendingRecord {
    DWORD tid{0};
    unsigned n{0};
};

struct SuspendState {
    std::mutex m;
    std::array<NotStartedRecord, kSuspendTableSlots> not_started{};  // CREATE_SUSPENDED threads not started yet
    std::size_t not_started_count{0};
    std::array<RememberedThread, kSuspendTableSlots> threads{};  // every thread the guest suspended (by thread id)
    std::size_t thread_count{0};
    std::array<SelfPendingRecord, kSuspendTableSlots> self_pending{};  // between deciding to suspend itself and resuming
    std::size_t self_pending_count{0};
    bool exit_resumed{false};  // the guest's exit was signalled: nothing is suspended any more
    unsigned exit_resumed_threads{0};  // threads the exit resumed (debug-log line written at teardown)
    // Safepoint fallbacks (fixed storage: written while a thread may be stopped at an unchecked point).
    std::array<SafepointNote, 64> notes{};
    std::size_t note_count{0};
    std::uint64_t notes_dropped{0};
    std::array<DWORD, 256> noted{};  // threads already named in a note
    std::size_t noted_count{0};
    std::uint64_t kernel_fallbacks{0};
    std::uint64_t cap_hits{0};
};

SuspendState& susp() noexcept {
    static SuspendState s;
    return s;
}

constexpr std::size_t kNoEntry = static_cast<std::size_t>(-1);

// Under SuspendLock: the index of `tid`'s entry among the first `n` of `a`, or kNoEntry.
template <typename T, std::size_t N>
std::size_t find_entry(const std::array<T, N>& a, std::size_t n, DWORD tid) noexcept {
    for (std::size_t i = 0; i < n; ++i) {
        if (a[i].tid == tid) {
            return i;
        }
    }
    return kNoEntry;
}

// Under SuspendLock: removes entry `i` (the last entry takes its place).
template <typename T, std::size_t N>
void remove_entry(std::array<T, N>& a, std::size_t& n, std::size_t i) noexcept {
    a[i] = a[n - 1u];
    a[n - 1u] = T{};
    --n;
}

struct Win32State {
    std::mutex m;  // guards everything below (leaf; never held while calling guest code)
    std::array<HMODULE, kVirtualModuleCount> vmods{};
    std::unordered_set<void*> fm_buffers;        // FormatMessage(ALLOCATE_BUFFER) results not yet freed
    std::unordered_set<std::uintptr_t> reg_keys;  // open guest-private registry keys
    std::uintptr_t next_key{0};
    std::unordered_set<PzTpObj*> tp_objs;         // live thread-pool timers / waits
    // The guest's VirtualAlloc reservations (V3A-8): allocation base -> reserved size (page-rounded, as the
    // allocation spans it). Real host reservations made for the guest; released at guest teardown.
    std::map<std::uintptr_t, std::size_t> vregions;
    std::uint64_t vreserved{0};  // address space the vregions hold (held_bytes; checked against the limit)
    std::mutex vm;               // serializes a lookup in vregions with the host call it admits (taken before m)
    // The guest's console physical pages (ADR-064, guest_physical_memory.hpp; under vm, their charges in
    // vreserved under m as well): reservations of 64 KiB pages (base -> size and the protection of the pages
    // mapped there), kept apart from vregions - a host placeholder each, cut into one placeholder or one view
    // per page as pages are mapped, so the host's allocation bases do not describe them; the physical pages by
    // number (pagefile-backed sections, one per allocation) and the sections with the count of their pages
    // not yet freed. Released at guest teardown.
    struct PhysRange {
        std::size_t size;
        DWORD protect;
    };
    struct PhysPage {
        std::uint64_t section;
        std::uint64_t index;
    };
    struct PhysSection {
        HANDLE handle;
        std::size_t live;
        std::size_t pages;  // 64 KiB pages of the section
    };
    std::map<std::uintptr_t, PhysRange> pranges;
    std::map<std::uint64_t, PhysPage> ppages;
    std::map<std::uint64_t, PhysSection> psections;
    std::uint64_t next_section{0};
    std::uint64_t next_page{0};
    // The guest memory observer a provider registered (GuestProcessServices::set_guest_memory_observer;
    // guest_memory_observation.hpp), nullptr when none. Called with no lock of this file held.
    std::atomic<GuestMemoryObserver*> observer{nullptr};
    // Claimed pages (GuestProcessServices::claim_guest_memory): runs [start, end) of 4 KiB pages of the guest's
    // reservations an observer took over (it sets their host protection, e.g. no-access), each with the protection
    // the title sees there - the guest's VirtualQuery reports it, its VirtualProtect changes only it. Guarded by
    // cm, a leaf taken after vm (and never while guest memory is touched: an observer's fault path takes it);
    // claim_runs mirrors claims.size() for the lock-free check of the paths that have nothing claimed.
    struct ClaimRun {
        std::uintptr_t end;
        DWORD protect;
    };
    std::map<std::uintptr_t, ClaimRun> claims;
    std::atomic<std::size_t> claim_runs{0};
    std::mutex cm;
    // The views of physical pages in the guest's reservations of 64 KiB pages (guest_memory_views), under cm and
    // changed with vm held as well: view address -> (section, index), and (section, index) -> view addresses. The
    // host-only views of physical pages a provider mapped (map_guest_host_view), under cm: the address handed out
    // -> the base of the host view. Section identities are never reused within a guest process.
    std::map<std::uintptr_t, PhysPage> pviews;
    std::multimap<std::pair<std::uint64_t, std::uint64_t>, std::uintptr_t> pview_of;
    std::map<std::uintptr_t, void*> hviews;
    // The pages of each guest image that hold unwind data (V3A-14): image base -> sorted page numbers (RVA / 4096)
    // of its exception directory and of every UNWIND_INFO it references. Computed once per image; cleared with
    // the guest.
    std::map<std::uintptr_t, std::vector<std::uint32_t>> unwind_pages;
    // Snapshots taken when the guest starts (the guest's view of process-global state).
    UINT console_cp{0};
    UINT console_output_cp{0};
    DWORD_PTR process_affinity{0};
    DWORD_PTR system_affinity{0};
    // Bindings the R2 wrappers delegate to (pz_kernel32 / win32_shim), captured at install.
    std::uintptr_t prev_create_file_w{0};
    std::uintptr_t prev_set_event{0};
    std::uintptr_t prev_reset_event{0};
    std::uintptr_t prev_set_file_pointer_ex{0};
    std::uintptr_t prev_get_file_size_ex{0};
};

Win32State& w32() noexcept {
    static Win32State s;
    return s;
}

template <typename Fn>
Fn prev_of(std::uintptr_t Win32State::*field) noexcept {
    std::lock_guard lock{w32().m};
    return reinterpret_cast<Fn>(w32().*field);
}

std::string norm_module(std::wstring_view name) {
    std::string n = leaf_of(name);
    for (char& c : n) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    if (n.size() > 4u && n.ends_with(".dll")) {
        n.resize(n.size() - 4u);
    }
    return n;
}

// Index of the virtual module `h` (loaded by this guest), or -1.
int virtual_module_of(HMODULE h) noexcept {
    if (h == nullptr) {
        return -1;
    }
    std::lock_guard lock{w32().m};
    for (std::size_t i = 0; i < kVirtualModuleCount; ++i) {
        if (w32().vmods[i] == h) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// Name of the module that made the call at `ret` (for ledger entries).
std::string importer_of(const void* ret) {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        return "?";
    }
    if (const PrivateModule* m = private_module_for(*rt, ret); m != nullptr) {
        return m->file_name;
    }
    const auto a = reinterpret_cast<std::uintptr_t>(ret);
    if (a >= rt->image_base && a - rt->image_base < rt->image_size) {
        return "<exe>" + narrow_acp(rt->exe_name);
    }
    return "?";
}

std::string provider_for(const void* ret) {
    return std::string{kProviderPrivate} + " <- " + importer_of(ret);
}

bool policy_module(LPCWSTR name, const void* ret, bool load, HMODULE* out) noexcept;

}  // namespace

// ---- Module identity -----------------------------------------------------------------------------------------
namespace {

// ---- Runtime DLL names (V3A-22 (a), (b)) ----
// Which names reach a runtime DLL, measured natively per function and per form (tests/m11/m11_x14_tests.cpp holds
// the table). GetModuleHandle / GetModuleHandleEx (W and A) and LoadLibrary / LoadLibraryEx (W and A) differ:
//  1. LoadLibrary* first removes trailing spaces from the whole name (not tabs). GetModuleHandle* does not.
//  2. An api-set contract name: the name has at most one '.', and the part before it is
//     "api-ms-win-crt-<contract>-l1-1-<digits>" (any case; one of the 15 UCRT contracts; any version digits).
//     What follows the dot is ignored ("x.dl", "x.dll/", "x.dll::$DATA", "x. " all resolve). Resolves to ucrtbase.
//  3. Otherwise a file name. Its last component (after '\\' or '/') loses its trailing dots - and, with
//     LoadLibrary* or when the name has a directory part, its trailing spaces too (Win32 path normalization; never
//     after a "\\?\" prefix); LoadLibrary* also opens "<file>::$DATA" (the default stream) as the file. A
//     component with no '.' at all gets ".dll". The result names the runtime DLL when it is "<runtime>.dll" (any
//     case) - so "ucrtbase.dll.", "ucrtbase.dll..", "UCRTBASE " (LoadLibrary) do and "ucrtbase.", "ucrtbase.dl",
//     "ucrtbase.dll.dll", "ucrtbase .dll", " ucrtbase.dll" do not. A file named like an api-set contract
//     ("api-ms-win-crt-runtime-l1-1-0.dll.") is the contract's forwarder DLL, which natively loads from the DLL
//     search path when one is there (an SDK or IDE directory on PATH) and is never served.
// The directory of a path form is not compared (as before: any directory answers the private module; it is never
// looked at on the host).
//  4. Any other DLL of the runtime's families (ucrtbase*, vcruntime*, msvcp*, concrt*, api-ms-win-crt-*: ucrtbased,
//     msvcp140d, vcruntime140_threads, msvcp140_9, concrt141 ...) and any other form of a runtime DLL name (other
//     trailing dots, spaces, separators, stream or extension) fails as missing (ERROR_MOD_NOT_FOUND) and never
//     reaches the host's modules.
// LoadLibrary* of a name that is the file name of a runtime-family DLL ("<family stem>.dll" after the
// normalization of 3., the stem letters, digits, '_' and '-' only) and is not served is always a recorded refusal
// (refuse_runtime_load) - decided from the name alone: the host's file system is never probed with guest-supplied
// text (a path form would make the host open a guest-chosen directory, a UNC path a network connection, and the
// record would depend on what the host has installed). A form that names no runtime DLL file at all ("ucrtbase.",
// "ucrtbase.dl", "ucrtbase.dll.dll", " ucrtbase.dll") fails as missing without one.
constexpr std::string_view kCrtContracts[] = {
    "conio", "convert", "environment", "filesystem", "heap", "locale", "math", "multibyte",
    "private", "process", "runtime", "stdio", "string", "time", "utility",
};

enum class NameApi : std::uint8_t { GetModuleHandle, LoadLibrary };

enum class RuntimeFile : std::uint8_t { None, RuntimeDll, Forwarder, FamilyDll };

struct RuntimeName {
    bool runtime{false};      // a runtime DLL name in some form: never passed on to the host's module functions
    std::string target;       // normalized private module it resolves to natively ("" when this form resolves to none)
    RuntimeFile kind{RuntimeFile::None};
    std::string file;         // the file this form names ("msvcp140_1.dll"), for the refusal record
};

constexpr std::string_view kRuntimeFamilies[] = {"ucrtbase", "vcruntime", "msvcp", "concrt", "api-ms-win-crt-"};

wchar_t wlower(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
}

std::string lower_ascii_narrow(std::wstring_view w) {
    std::string out;
    out.reserve(w.size());
    for (const wchar_t c : w) {
        out.push_back((c < 0x80) ? static_cast<char>(wlower(c)) : '?');
    }
    return out;
}

// "api-ms-win-crt-<contract>-l1-1-<digits>" (lower case).
bool crt_contract_name(std::string_view s) noexcept {
    constexpr std::string_view kPrefix = "api-ms-win-crt-";
    if (!s.starts_with(kPrefix)) {
        return false;
    }
    s.remove_prefix(kPrefix.size());
    for (const auto c : kCrtContracts) {
        if (s.size() > c.size() && s.starts_with(c) && s.substr(c.size()).starts_with("-l1-1-")) {
            const std::string_view v = s.substr(c.size() + 6u);
            return !v.empty() && std::all_of(v.begin(), v.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
        }
    }
    return false;
}

bool known_runtime(std::string_view stem) noexcept {
    for (const auto r : {"ucrtbase", "vcruntime140", "vcruntime140_1", "msvcp140", "msvcp140_1", "msvcp140_2",
                         "msvcp140_atomic_wait", "msvcp140_codecvt_ids", "concrt140"}) {
        if (stem == r) {
            return true;
        }
    }
    return false;
}

// The name with every decoration a runtime DLL name could carry removed (trailing dots, white space, separators,
// "::$DATA", ".dll" / ".dl" extensions, leading white space), lower case: does it name a runtime DLL at all?
bool resembles_runtime_name(std::wstring_view name) {
    std::string s = lower_ascii_narrow(name);
    for (bool changed = true; changed;) {
        changed = false;
        while (!s.empty() && (s.back() == '.' || s.back() == '\\' || s.back() == '/' ||
                              std::isspace(static_cast<unsigned char>(s.back())) != 0)) {
            s.pop_back();
            changed = true;
        }
        for (const std::string_view sfx : {std::string_view{"::$data"}, std::string_view{":$data"},
                                           std::string_view{".dll"}, std::string_view{".dl"}}) {
            if (s.size() > sfx.size() && s.ends_with(sfx)) {
                s.resize(s.size() - sfx.size());
                changed = true;
            }
        }
    }
    const std::size_t sep = s.find_last_of("\\/");
    std::string_view leaf = (sep == std::string::npos) ? std::string_view{s} : std::string_view{s}.substr(sep + 1u);
    while (!leaf.empty() && std::isspace(static_cast<unsigned char>(leaf.front())) != 0) {
        leaf.remove_prefix(1u);
    }
    return known_runtime(leaf) || leaf.starts_with("api-ms-win-crt-");
}

RuntimeName match_runtime_name(std::wstring_view name, NameApi api) {
    RuntimeName r;
    std::wstring n{name};
    if (api == NameApi::LoadLibrary) {
        while (!n.empty() && n.back() == L' ') {
            n.pop_back();
        }
    }
    // 2. api-set contract name.
    if (std::count(n.begin(), n.end(), L'.') <= 1) {
        const std::size_t dot = n.find(L'.');
        if (crt_contract_name(lower_ascii_narrow(std::wstring_view{n}.substr(0, dot)))) {
            r.runtime = true;
            r.target = "ucrtbase";
            return r;
        }
    }
    // 3. File name.
    const std::size_t sep = n.find_last_of(L"\\/");
    const bool has_dir = sep != std::wstring::npos;
    std::wstring leaf = has_dir ? n.substr(sep + 1u) : n;
    const bool verbatim = n.starts_with(L"\\\\?\\");
    const bool had_dot = leaf.find(L'.') != std::wstring::npos;
    if (api == NameApi::LoadLibrary && leaf.size() > kDefaultStreamSuffixLength &&
        lower_ascii_narrow(std::wstring_view{leaf}.substr(leaf.size() - kDefaultStreamSuffixLength)) == "::$data") {
        leaf.resize(leaf.size() - kDefaultStreamSuffixLength);
    }
    if (!verbatim) {
        const bool spaces = api == NameApi::LoadLibrary || has_dir;
        while (!leaf.empty() && (leaf.back() == L'.' || (spaces && leaf.back() == L' '))) {
            leaf.pop_back();
        }
    }
    if (!had_dot && !leaf.empty()) {
        leaf += L".dll";
    }
    const std::string fl = lower_ascii_narrow(leaf);
    if (fl.size() > 4u && fl.ends_with(".dll")) {
        const std::string stem = fl.substr(0, fl.size() - 4u);
        const bool rt_dll = known_runtime(stem);
        const bool fwd = !rt_dll && crt_contract_name(stem);
        if (rt_dll || fwd) {
            r.runtime = true;
            r.target = rt_dll ? stem : std::string{};
            r.kind = rt_dll ? RuntimeFile::RuntimeDll : RuntimeFile::Forwarder;
            r.file = fl;
            return r;
        }
    }
    // 4. Another DLL of the runtime's families, or any other form of a runtime DLL name.
    const bool family = std::any_of(std::begin(kRuntimeFamilies), std::end(kRuntimeFamilies),
                                    [&](std::string_view f) { return fl.starts_with(f); });
    r.runtime = family || resembles_runtime_name(name);
    if (r.runtime && !fl.empty()) {
        r.kind = RuntimeFile::FamilyDll;
        r.file = fl;
    }
    return r;
}

// Is `rn` the file name of a runtime-family DLL ("<stem>.dll", the stem letters, digits, '_' and '-' only)? From
// the name alone (see "Runtime DLL names" above): a served or unserved runtime DLL, an api-set forwarder DLL, or
// another DLL of the families (ucrtbased.dll, msvcp140_9.dll ...) - not a leftover form such as "ucrtbase",
// "ucrtbase.dl" or "ucrtbase.dll.dll".
bool runtime_dll_file_name(const RuntimeName& rn) noexcept {
    if (rn.kind == RuntimeFile::None || rn.file.size() <= 4u || !rn.file.ends_with(".dll")) {
        return false;
    }
    const std::string_view stem = std::string_view{rn.file}.substr(0, rn.file.size() - 4u);
    return std::all_of(stem.begin(), stem.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
}

// Private module for a DLL name as `api` resolves it; *runtime_name is set when the name is a runtime DLL name in
// any form (the caller then fails it as missing instead of passing it on).
const PrivateModule* private_by_name(LPCWSTR name, NameApi api, bool* runtime_name,
                                    RuntimeName* info = nullptr) noexcept {
    *runtime_name = false;
    PrivateRuntimeState* const st = cur();
    if (st == nullptr || name == nullptr) {
        return nullptr;
    }
    try {
        RuntimeName rn = match_runtime_name(name, api);
        *runtime_name = rn.runtime;
        const PrivateModule* const m = rn.target.empty() ? nullptr : by_norm_name(*st, rn.target);
        if (info != nullptr) {
            *info = std::move(rn);
        }
        return m;
    } catch (...) {
        return nullptr;
    }
}

std::string module_label(HMODULE h) {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        return "?";
    }
    if (reinterpret_cast<std::uintptr_t>(h) == rt->image_base) {
        return "<guest exe>";
    }
    if (rt->priv != nullptr) {
        if (const PrivateModule* m = by_base(*rt->priv, h); m != nullptr) {
            return m->file_name;
        }
    }
    if (auto n = rt->host_module_name(h); n.has_value()) {
        return *n + " (host)";
    }
    return "<unknown module>";
}

}  // namespace

HMODULE WINAPI p_GetModuleHandleW(LPCWSTR name) noexcept {
    bool rt_name = false;
    if (const PrivateModule* m = private_by_name(name, NameApi::GetModuleHandle, &rt_name); m != nullptr) {
        return reinterpret_cast<HMODULE>(m->base);
    }
    if (rt_name) {
        set_err(ERROR_MOD_NOT_FOUND);
        return nullptr;
    }
    if (HMODULE v = nullptr; policy_module(name, nullptr, false, &v)) {
        return v;  // R2: a virtual module once the guest loaded it
    }
    const auto f = prev_fn<decltype(&::GetModuleHandleW)>(PrevFn::GetModuleHandleW);
    return (f != nullptr) ? f(name) : nullptr;
}

HMODULE WINAPI p_GetModuleHandleA(LPCSTR name) noexcept {
    if (name == nullptr) {
        return p_GetModuleHandleW(nullptr);
    }
    try {
        const std::wstring w = widen_acp(name);
        return p_GetModuleHandleW(w.c_str());
    } catch (...) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
}

BOOL WINAPI p_GetModuleHandleExW(DWORD flags, LPCWSTR name, HMODULE* out) noexcept {
    if (out == nullptr) {
        set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if ((flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) != 0u) {
        if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
            // The initializer loops the EXE's _initterm / _initterm_e imports are bound to answer as the private
            // ucrtbase (V3A-22 (c)), like every other address in a private module.
            const PrivateModule* m = private_module_for(*rt, name);
            if (m == nullptr) {
                m = initializer_loops_owner(*rt, name);
            }
            if (m != nullptr) {
                *out = reinterpret_cast<HMODULE>(m->base);
                return TRUE;
            }
        }
        const auto f = prev_fn<decltype(&::GetModuleHandleExW)>(PrevFn::GetModuleHandleExW);
        return (f != nullptr) ? f(flags, name, out) : FALSE;
    }
    bool rt_name = false;
    if (const PrivateModule* m = private_by_name(name, NameApi::GetModuleHandle, &rt_name); m != nullptr) {
        *out = reinterpret_cast<HMODULE>(m->base);
        return TRUE;
    }
    if (rt_name) {
        *out = nullptr;
        set_err(ERROR_MOD_NOT_FOUND);
        return FALSE;
    }
    const auto f = prev_fn<decltype(&::GetModuleHandleExW)>(PrevFn::GetModuleHandleExW);
    return (f != nullptr) ? f(flags, name, out) : FALSE;
}

BOOL WINAPI p_GetModuleHandleExA(DWORD flags, LPCSTR name, HMODULE* out) noexcept {
    if ((flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) != 0u || name == nullptr) {
        return p_GetModuleHandleExW(flags, reinterpret_cast<LPCWSTR>(name), out);
    }
    try {
        const std::wstring w = widen_acp(name);
        return p_GetModuleHandleExW(flags, w.c_str(), out);
    } catch (...) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
}

DWORD WINAPI p_GetModuleFileNameW(HMODULE h, LPWSTR buf, DWORD size) noexcept {
    PrivateRuntimeState* const st = cur();
    if (st != nullptr && h != nullptr) {
        if (const PrivateModule* m = by_base(*st, h); m != nullptr) {
            if (buf == nullptr || size == 0u) {
                set_err(ERROR_INSUFFICIENT_BUFFER);
                return 0u;
            }
            const std::wstring& p = m->guest_path;
            const DWORD n = static_cast<DWORD>(std::min<std::size_t>(p.size(), size - 1u));
            std::memcpy(buf, p.data(), n * sizeof(wchar_t));
            buf[n] = L'\0';
            set_err(n < p.size() ? ERROR_INSUFFICIENT_BUFFER : ERROR_SUCCESS);
            return (n < p.size()) ? size : n;
        }
    }
    const auto f = prev_fn<decltype(&::GetModuleFileNameW)>(PrevFn::GetModuleFileNameW);
    return (f != nullptr) ? f(h, buf, size) : 0u;
}

DWORD WINAPI p_GetModuleFileNameA(HMODULE h, LPSTR buf, DWORD size) noexcept {
    PrivateRuntimeState* const st = cur();
    if (st != nullptr && h != nullptr && by_base(*st, h) != nullptr) {
        wchar_t w[MAX_PATH] = {};
        const DWORD n = p_GetModuleFileNameW(h, w, MAX_PATH);
        if (n == 0u || buf == nullptr || size == 0u) {
            return 0u;
        }
        const int k = ::WideCharToMultiByte(CP_ACP, 0, w, static_cast<int>(n), buf, static_cast<int>(size - 1u), nullptr, nullptr);
        buf[k] = '\0';
        return static_cast<DWORD>(k);
    }
    const auto f = prev_fn<decltype(&::GetModuleFileNameA)>(PrevFn::GetModuleFileNameA);
    return (f != nullptr) ? f(h, buf, size) : 0u;
}

namespace {

// R2: virtual and rejected modules (see kVirtualModules / kRejectedModules). Returns true when `name`
// is one of them (`out` is then the result).
bool policy_module(LPCWSTR name, const void* ret, bool load, HMODULE* out) noexcept {
    *out = nullptr;
    if (name == nullptr) {
        return false;
    }
    try {
        const std::string n = norm_module(name);
        for (const auto& r : kRejectedModules) {
            if (n == r.name) {
                if (load) {
                    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
                        rt->record_import(provider_for(ret), std::string{n} + ".dll", "(LoadLibrary)", 0u, false,
                                          ImportDisposition::Rejected, 0u);
                        rt->record_refusal("LoadLibrary", std::string{n} + ".dll: " + std::string{r.reason});
                    }
                }
                set_err(ERROR_MOD_NOT_FOUND);
                return true;
            }
        }
        for (std::size_t i = 0; i < kVirtualModuleCount; ++i) {
            if (n != kVirtualModules[i].name) {
                continue;
            }
            std::lock_guard lock{w32().m};
            if (w32().vmods[i] == nullptr && load) {
                w32().vmods[i] = ::LoadLibraryExW(kVirtualModules[i].host_name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            }
            *out = w32().vmods[i];
            if (*out == nullptr) {
                set_err(ERROR_MOD_NOT_FOUND);
            }
            return true;
        }
    } catch (...) {
    }
    return false;
}

// V3A-22 (b): LoadLibrary of the file name of a runtime-family DLL that the private runtime does not serve (a
// runtime DLL outside the guest's closure, an api-set forwarder DLL, another DLL of the families) is always a
// recorded refusal naming the module, the caller and the rule - decided from the name alone, never by probing the
// host's file system. A form that names no runtime DLL file fails without one.
void refuse_runtime_load(const RuntimeName& rn, LPCWSTR name, const void* ret) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || !runtime_dll_file_name(rn)) {
        return;
    }
    try {
        const std::string caller = importer_of(ret);
        const std::string given = narrow_acp(name);
        rt->record_import(provider_for(ret), rn.file, "(LoadLibrary)", 0u, false, ImportDisposition::Rejected, 0u);
        rt->record_refusal("LoadLibrary",
                           rn.file + (given != rn.file ? " (as \"" + given + "\")" : std::string{}) + " from " + caller + ": " +
                               (rn.kind == RuntimeFile::Forwarder
                                    ? "an api-set forwarder DLL (this form of the name is no api-set contract name); "
                                      "the private runtime serves the contract names only"
                                    : rn.kind == RuntimeFile::RuntimeDll
                                          ? "a runtime DLL outside the guest's private runtime closure (ADR-062: a "
                                            "runtime module not served fails as missing)"
                                          : "a DLL of the C/C++ runtime's families that the private runtime does not "
                                            "serve (ADR-062: fails as missing)") +
                               "; natively the load succeeds only where a file of this name is found");
    } catch (...) {
    }
}

HMODULE load_library_ex_w(LPCWSTR name, HANDLE file, DWORD flags, const void* ret) noexcept {
    bool rt_name = false;
    HMODULE out = nullptr;
    RuntimeName rn;
    if (const PrivateModule* m = private_by_name(name, NameApi::LoadLibrary, &rt_name, &rn); m != nullptr) {
        out = reinterpret_cast<HMODULE>(m->base);
    } else if (rt_name) {
        refuse_runtime_load(rn, name, ret);
        set_err(ERROR_MOD_NOT_FOUND);
    } else if (file == nullptr && policy_module(name, ret, true, &out)) {
        // virtual or rejected module (R2)
    } else if (const auto f = prev_fn<decltype(&::LoadLibraryExW)>(PrevFn::LoadLibraryExW); f != nullptr) {
        out = f(name, file, flags);
    }
    if (caller_is_private(ret) && name != nullptr) {
        try {
            log_dynamic("LoadLibrary", leaf_of(name), "", out != nullptr);
        } catch (...) {
        }
    }
    return out;
}

}  // namespace

HMODULE WINAPI p_LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags) noexcept {
    return load_library_ex_w(name, file, flags, _ReturnAddress());
}

HMODULE WINAPI p_LoadLibraryW(LPCWSTR name) noexcept {
    return load_library_ex_w(name, nullptr, 0u, _ReturnAddress());
}

HMODULE WINAPI p_LoadLibraryExA(LPCSTR name, HANDLE file, DWORD flags) noexcept {
    const void* const ret = _ReturnAddress();
    if (name == nullptr) {
        set_err(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    try {
        const std::wstring w = widen_acp(name);
        return load_library_ex_w(w.c_str(), file, flags, ret);
    } catch (...) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
}

HMODULE WINAPI p_LoadLibraryA(LPCSTR name) noexcept {
    const void* const ret = _ReturnAddress();
    if (name == nullptr) {
        set_err(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    try {
        const std::wstring w = widen_acp(name);
        return load_library_ex_w(w.c_str(), nullptr, 0u, ret);
    } catch (...) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
}

BOOL WINAPI p_FreeLibrary(HMODULE h) noexcept {
    PrivateRuntimeState* const st = cur();
    if (st != nullptr && by_base(*st, h) != nullptr) {
        return TRUE;  // private modules live until the guest process is torn down
    }
    if (virtual_module_of(h) >= 0) {
        return TRUE;  // R2: the guest's reference is released with its state
    }
    const auto f = prev_fn<decltype(&::FreeLibrary)>(PrevFn::FreeLibrary);
    return (f != nullptr) ? f(h) : FALSE;
}

FARPROC WINAPI p_GetProcAddress(HMODULE h, LPCSTR name) noexcept {
    const void* const ret = _ReturnAddress();
    GuestRuntime* const rt = current_runtime();
    PrivateRuntimeState* const st = state_of(rt);
    FARPROC out = nullptr;
    const auto raw = reinterpret_cast<std::uintptr_t>(name);
    const bool by_ordinal = raw <= 0xFFFFu;
    if (st != nullptr && name != nullptr) {
        if (const PrivateModule* m = by_base(*st, h); m != nullptr) {
            auto r = by_ordinal ? rt->loader->resolve_export_by_ordinal(m->handle, static_cast<std::uint16_t>(raw))
                                : rt->loader->resolve_export_with_forwarding(m->handle, name, *rt->registry);
            if (r.has_value()) {
                out = reinterpret_cast<FARPROC>(static_cast<std::uintptr_t>(r->value()));
            } else {
                set_err(ERROR_PROC_NOT_FOUND);
            }
            if (caller_is_private(ret)) {
                try {
                    log_dynamic("GetProcAddress", m->file_name, by_ordinal ? "#" + std::to_string(raw) : name,
                                out != nullptr);
                } catch (...) {
                }
            }
            return out;
        }
    }
    if (const int vi = virtual_module_of(h); vi >= 0 && rt != nullptr && name != nullptr) {
        // R2: only what the import policy registered for this module; a natively exported name that
        // is not served is a refusal (Rejected, with the importing module in the ledger).
        const VirtualModule& vm = kVirtualModules[static_cast<std::size_t>(vi)];
        try {
            const std::string label = by_ordinal ? "#" + std::to_string(raw) : std::string{name};
            if (!by_ordinal) {
                if (auto r = rt->registry->resolve(vm.registry_dll, name); r.has_value()) {
                    out = reinterpret_cast<FARPROC>(static_cast<std::uintptr_t>(r->value()));
                }
            }
            if (out == nullptr) {
                const std::optional<bool> native = by_ordinal ? std::optional<bool>{} : host_module_exports_name(h, name);
                if (!native.has_value() || *native) {
                    rt->record_import(provider_for(ret), vm.registry_dll, label, 0u, false, ImportDisposition::Rejected, 0u);
                    rt->record_refusal(vm.registry_dll, "GetProcAddress",
                                       label + ": exported natively but not provided to guests");
                }
                set_err(ERROR_PROC_NOT_FOUND);
            }
            if (caller_is_private(ret)) {
                log_dynamic("GetProcAddress", vm.registry_dll, label, out != nullptr);
            }
        } catch (...) {
        }
        return out;
    }
    if (const auto f = prev_fn<decltype(&::GetProcAddress)>(PrevFn::GetProcAddress); f != nullptr) {
        out = f(h, name);
    }
    if (caller_is_private(ret) && name != nullptr) {
        try {
            log_dynamic("GetProcAddress", module_label(h), by_ordinal ? "#" + std::to_string(raw) : name, out != nullptr);
        } catch (...) {
        }
    }
    return out;
}

// ---- Refused / virtualized process-global and file-system operations ---------------------------------------

namespace {

BOOL refuse(std::string_view what, std::string_view why = "file-system write / process-global change") noexcept {
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        rt->record_refusal(what, why);
    }
    set_err(ERROR_ACCESS_DENIED);
    return FALSE;
}

// ---- The writable mounted drive ---------------------------------------------------------------------------------
// Confinement (GuestProcessServices::mount_writable_drive):
//  1. the guest path goes through the package drive's normalization and escape checks (GuestRuntime::
//     resolve_guest_path: dot segments, trailing periods and spaces, DOS device names, streams, UNC and device
//     prefixes), with the mounted directory as the root;
//  2. the host path is canonicalized - every reparse point on the way is resolved - and must still lie inside the
//     mounted root (GuestRuntime::area_host_path): a junction or symbolic link that leads out is refused BEFORE
//     anything is created, opened, renamed or deleted;
//  3. the last component itself must not be a reparse point (its own attributes, not its target's); and
//  4. files are opened with FILE_FLAG_OPEN_REPARSE_POINT (a link that appears between the check and the open is
//     opened as itself, never followed), then the handle is verified: no reparse point, and its final path lies
//     inside the mounted root. A handle that fails 4 is closed and refused (a file created by that open stays: only
//     a host-side swap between steps 2 and 4 can cause it - the guest creates no links).
// Every refusal is recorded (GuestRunFacts::refusals) and answered with an explicit Win32 error.

BOOL host_result(BOOL ok) noexcept {
    if (!ok) {
        set_err(::GetLastError());
    }
    return ok;
}

// Host path of `name`, a path on the writable mounted drive, for the operation `what` (steps 1-3 above). False: the
// guest's last error is set (a name that does not exist keeps its native code; a refusal is recorded and answered
// with ERROR_ACCESS_DENIED). `allow_root`: the drive's root itself may be named.
bool writable_host_path(GuestRuntime& rt, std::string_view what, LPCWSTR name, bool allow_root,
                        std::filesystem::path* host) noexcept {
    try {
        const auto refused = [&](std::string_view why) {
            rt.record_refusal(what, std::string{why} + ": " + narrow_utf8(name));
            set_err(ERROR_ACCESS_DENIED);
            return false;
        };
        auto ref = rt.resolve_guest_path(name);
        if (!ref.has_value()) {
            const core::Error& e = ref.error();
            if (e.category == core::ErrorCategory::PlatformWin32 && e.os_code != 0u) {
                set_err(static_cast<DWORD>(e.os_code));  // a name that does not exist (not an escape)
                return false;
            }
            if (e.category == core::ErrorCategory::OutOfMemory) {
                set_err(ERROR_NOT_ENOUGH_MEMORY);
                return false;
            }
            return refused("path refused on the writable drive");
        }
        if (ref->area != GuestRuntime::GuestArea::Writable) {
            return refused("not a path of the writable drive");
        }
        if (ref->rel.empty() && !allow_root) {
            return refused("the root of the writable drive");
        }
        auto canon = rt.area_host_path(GuestRuntime::GuestArea::Writable, ref->rel);
        if (!canon.has_value()) {
            if (canon.error().category == core::ErrorCategory::PermissionDenied) {
                return refused("path leads out of the writable drive (reparse point)");
            }
            set_err(canon.error().category == core::ErrorCategory::OutOfMemory ? ERROR_NOT_ENOUGH_MEMORY
                                                                               : ERROR_PATH_NOT_FOUND);
            return false;
        }
        if (!ref->rel.empty()) {
            const std::filesystem::path lexical = rt.writable_root / ref->rel;
            const DWORD a = ::GetFileAttributesW(lexical.c_str());  // does not follow the last component
            if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
                return refused("reparse point (link, junction or mount point) on the writable drive");
            }
        }
        *host = std::move(*canon);
        return true;
    } catch (...) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
}

// Does the object behind `h` lie inside the mounted root (its final, normalized path)?
bool handle_inside_writable_root(const GuestRuntime& rt, HANDLE h) noexcept {
    try {
        std::wstring buf(32768u, L'\0');
        const DWORD n = ::GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()),
                                                    FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n == 0u || n >= buf.size()) {
            return false;
        }
        std::wstring_view got{buf.data(), n};
        if (got.starts_with(L"\\\\?\\UNC\\")) {
            return false;
        }
        if (got.starts_with(L"\\\\?\\")) {
            got.remove_prefix(4);
        }
        const std::wstring root_s = rt.writable_root.wstring();
        std::wstring_view root{root_s};
        if (root.starts_with(L"\\\\?\\")) {
            root.remove_prefix(4);
        }
        while (root.size() > 3u && root.back() == L'\\') {
            root.remove_suffix(1);
        }
        if (root.empty() || got.size() < root.size() ||
            ::CompareStringOrdinal(got.data(), static_cast<int>(root.size()), root.data(), static_cast<int>(root.size()),
                                   TRUE) != CSTR_EQUAL) {
            return false;
        }
        return got.size() == root.size() || got[root.size()] == L'\\' || root.back() == L'\\';
    } catch (...) {
        return false;
    }
}

}  // namespace

HANDLE open_on_writable_drive(GuestRuntime& rt, std::string_view what, LPCWSTR name, DWORD access, DWORD share,
                              LPSECURITY_ATTRIBUTES sa, DWORD disposition, DWORD flags, HANDLE templ) noexcept {
    try {
        const auto refuse_open = [&](std::string_view why, DWORD err) {
            rt.record_refusal(what, std::string{why} + ": " + narrow_utf8(name));
            set_err(err);
            return INVALID_HANDLE_VALUE;
        };
        constexpr DWORD kSecurityAccess = WRITE_DAC | WRITE_OWNER | ACCESS_SYSTEM_SECURITY;
        constexpr DWORD kAllowedFlags =
            FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE |
            FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_FLAG_WRITE_THROUGH |
            FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING | FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_SEQUENTIAL_SCAN |
            FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;
        if (cur() == nullptr) {
            return refuse_open("the writable drive is served to private-runtime guests only", ERROR_ACCESS_DENIED);
        }
        if ((access & kSecurityAccess) != 0u) {
            return refuse_open("security changes (WRITE_DAC, WRITE_OWNER, ACCESS_SYSTEM_SECURITY) on the writable drive",
                               ERROR_ACCESS_DENIED);
        }
        if (sa != nullptr && sa->lpSecurityDescriptor != nullptr) {
            return refuse_open("security descriptors on the writable drive", ERROR_ACCESS_DENIED);
        }
        if (templ != nullptr) {
            return refuse_open("template files on the writable drive", ERROR_INVALID_PARAMETER);
        }
        if ((flags & ~kAllowedFlags) != 0u) {
            return refuse_open("flags or attributes not supported on the writable drive (encryption, POSIX semantics, "
                               "pipe / session / recall flags)",
                               ERROR_INVALID_PARAMETER);
        }
        if (disposition < CREATE_NEW || disposition > TRUNCATE_EXISTING) {
            set_err(ERROR_INVALID_PARAMETER);
            return INVALID_HANDLE_VALUE;
        }
        std::filesystem::path host;
        if (!writable_host_path(rt, what, name, /*allow_root=*/true, &host)) {
            return INVALID_HANDLE_VALUE;
        }
        std::wstring host_name = host.wstring();
        const std::wstring_view n{name};
        if (!n.empty() && (n.back() == L'\\' || n.back() == L'/') && !host_name.empty() && host_name.back() != L'\\') {
            host_name.push_back(L'\\');  // the file system answers a trailing separator natively
        }
        // FILE_READ_ATTRIBUTES is added for the verification below (it conflicts with no share mode).
        const HANDLE h = ::CreateFileW(host_name.c_str(), access | FILE_READ_ATTRIBUTES, share, nullptr, disposition,
                                       flags | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        const DWORD err = ::GetLastError();
        if (h == INVALID_HANDLE_VALUE) {
            set_err(err);
            return INVALID_HANDLE_VALUE;
        }
        FILE_ATTRIBUTE_TAG_INFO tag{};
        const bool tag_ok = ::GetFileInformationByHandleEx(h, FileAttributeTagInfo, &tag, sizeof(tag)) != FALSE;
        if (!tag_ok || (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u || !handle_inside_writable_root(rt, h)) {
            (void)::CloseHandle(h);
            return refuse_open("the opened object is a reparse point or lies outside the writable drive",
                               ERROR_ACCESS_DENIED);
        }
        own_handle(h);
        mark_writable(h);
        set_err(err);  // ERROR_ALREADY_EXISTS after CREATE_ALWAYS / OPEN_ALWAYS of an existing file, as natively
        return h;
    } catch (...) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
}

BOOL WINAPI p_CreateDirectoryW(LPCWSTR name, LPSECURITY_ATTRIBUTES sa) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr && name != nullptr && rt->names_writable_drive(name)) {
        if (sa != nullptr && sa->lpSecurityDescriptor != nullptr) {
            return refuse("CreateDirectoryW", "security descriptors on the writable drive");
        }
        std::filesystem::path host;
        if (!writable_host_path(*rt, "CreateDirectoryW", name, /*allow_root=*/true, &host)) {
            return FALSE;
        }
        return host_result(::CreateDirectoryW(host.c_str(), nullptr));
    }
    return refuse("CreateDirectoryW");
}
BOOL WINAPI p_RemoveDirectoryW(LPCWSTR name) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr && name != nullptr && rt->names_writable_drive(name)) {
        std::filesystem::path host;
        if (!writable_host_path(*rt, "RemoveDirectoryW", name, /*allow_root=*/false, &host)) {
            return FALSE;
        }
        return host_result(::RemoveDirectoryW(host.c_str()));
    }
    return refuse("RemoveDirectoryW");
}
BOOL WINAPI p_DeleteFileW(LPCWSTR name) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr && name != nullptr && rt->names_writable_drive(name)) {
        std::filesystem::path host;
        if (!writable_host_path(*rt, "DeleteFileW", name, /*allow_root=*/false, &host)) {
            return FALSE;
        }
        return host_result(::DeleteFileW(host.c_str()));
    }
    return refuse("DeleteFileW");
}
// A rename stays on the writable drive: from it to any other drive (the package included) or back is refused in
// one call, as are delayed (reboot) moves, hard-link creation and tracked moves. MOVEFILE_COPY_ALLOWED is accepted
// and has no effect (both names lie in one directory tree).
BOOL WINAPI p_MoveFileExW(LPCWSTR from, LPCWSTR to, DWORD flags) noexcept {
    GuestRuntime* const rt = current_runtime();
    const bool from_w = rt != nullptr && from != nullptr && rt->names_writable_drive(from);
    const bool to_w = rt != nullptr && to != nullptr && rt->names_writable_drive(to);
    if (!from_w && !to_w) {
        return refuse("MoveFileExW");
    }
    if (!from_w || !to_w) {
        return refuse("MoveFileExW", "a rename between the writable drive and another drive (the package drive included)");
    }
    constexpr DWORD kAllowed = MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH;
    if ((flags & ~kAllowed) != 0u) {
        return refuse("MoveFileExW", "delayed, hard-link or tracked moves on the writable drive");
    }
    std::filesystem::path src;
    std::filesystem::path dst;
    if (!writable_host_path(*rt, "MoveFileExW", from, /*allow_root=*/false, &src) ||
        !writable_host_path(*rt, "MoveFileExW", to, /*allow_root=*/false, &dst)) {
        return FALSE;
    }
    return host_result(::MoveFileExW(src.c_str(), dst.c_str(), flags & (MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)));
}
BOOL WINAPI p_SetFileAttributesW(LPCWSTR name, DWORD attributes) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr && name != nullptr && rt->names_writable_drive(name)) {
        std::filesystem::path host;
        if (!writable_host_path(*rt, "SetFileAttributesW", name, /*allow_root=*/false, &host)) {
            return FALSE;
        }
        return host_result(::SetFileAttributesW(host.c_str(), attributes));
    }
    return refuse("SetFileAttributesW");
}
// Handle-taking refusals: a foreign handle is refused as such (ERROR_INVALID_HANDLE) first. A handle opened on the
// writable drive may change its own file.
BOOL WINAPI p_SetFileTime(HANDLE h, const FILETIME* c, const FILETIME* a, const FILETIME* w) noexcept {
    if (admit("SetFileTime", h) == GuestHandleKind::Foreign) {
        return FALSE;
    }
    return is_writable_handle(h) ? host_result(::SetFileTime(h, c, a, w)) : refuse("SetFileTime");
}
BOOL WINAPI p_SetEndOfFile(HANDLE h) noexcept {
    if (admit("SetEndOfFile", h) == GuestHandleKind::Foreign) {
        return FALSE;
    }
    return is_writable_handle(h) ? host_result(::SetEndOfFile(h)) : refuse("SetEndOfFile");
}
BOOL WINAPI p_LockFileEx(HANDLE h, DWORD, DWORD, DWORD, DWORD, LPOVERLAPPED) noexcept {
    return admit("LockFileEx", h) == GuestHandleKind::Foreign ? FALSE : refuse("LockFileEx");
}
BOOL WINAPI p_UnlockFileEx(HANDLE h, DWORD, DWORD, DWORD, LPOVERLAPPED) noexcept {
    return admit("UnlockFileEx", h) == GuestHandleKind::Foreign ? FALSE : refuse("UnlockFileEx");
}
BOOL WINAPI p_CreatePipe(PHANDLE, PHANDLE, LPSECURITY_ATTRIBUTES, DWORD) noexcept { return refuse("CreatePipe", "pipes / child processes"); }
BOOL WINAPI p_CreateProcessW(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD, LPVOID, LPCWSTR,
                             LPSTARTUPINFOW, LPPROCESS_INFORMATION) noexcept {
    return refuse("CreateProcessW", "child processes");
}
BOOL WINAPI p_GetExitCodeProcess(HANDLE h, LPDWORD) noexcept {
    return admit("GetExitCodeProcess", h) == GuestHandleKind::Foreign ? FALSE : refuse("GetExitCodeProcess", "child processes");
}
BOOL WINAPI p_SetCurrentDirectoryW(LPCWSTR) noexcept { return refuse("SetCurrentDirectoryW", "process-wide current directory"); }
BOOL WINAPI p_SetLocalTime(const SYSTEMTIME*) noexcept { return refuse("SetLocalTime", "system clock"); }
BOOLEAN WINAPI p_CreateSymbolicLinkW(LPCWSTR, LPCWSTR, DWORD) noexcept { return refuse("CreateSymbolicLinkW") ? 1 : 0; }
BOOL WINAPI p_CreateHardLinkW(LPCWSTR, LPCWSTR, LPSECURITY_ATTRIBUTES) noexcept { return refuse("CreateHardLinkW"); }
HRESULT WINAPI p_CopyFile2(PCWSTR, PCWSTR, COPYFILE2_EXTENDED_PARAMETERS*) noexcept {
    (void)refuse("CopyFile2");
    return HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
}
BOOL WINAPI p_SetFileInformationByHandle(HANDLE h, FILE_INFO_BY_HANDLE_CLASS c, LPVOID b, DWORD n) noexcept {
    if (admit("SetFileInformationByHandle", h) == GuestHandleKind::Foreign) {
        return FALSE;
    }
    if (!is_writable_handle(h)) {
        return refuse("SetFileInformationByHandle");
    }
    // Times and attributes, size, allocation and delete disposition (FileDispositionInfoEx = 21) of the handle's own
    // file. Renames and links through a handle are refused (MoveFileExW renames on the writable drive).
    if (c != FileBasicInfo && c != FileEndOfFileInfo && c != FileAllocationInfo && c != FileDispositionInfo &&
        static_cast<int>(c) != 21) {
        return refuse("SetFileInformationByHandle", "information class not supported on the writable drive (renames, "
                                                    "links and the rest)");
    }
    (void)prepare_guest_access(b, n, GuestMemoryAccess::Read);
    return host_result(::SetFileInformationByHandle(h, c, b, n));
}
// The writable drive answers for the host volume its directory is on (sizes only; no host name is returned).
// Every other drive stays refused.
BOOL WINAPI p_GetDiskFreeSpaceW(LPCWSTR root, LPDWORD spc, LPDWORD bps, LPDWORD free_clusters, LPDWORD clusters) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr && root != nullptr && rt->names_writable_drive(root)) {
        std::filesystem::path host;
        if (!writable_host_path(*rt, "GetDiskFreeSpaceW", root, /*allow_root=*/true, &host)) {
            return FALSE;
        }
        try {
            const std::wstring volume_root = host.root_path().wstring();
            return host_result(::GetDiskFreeSpaceW(volume_root.c_str(), spc, bps, free_clusters, clusters));
        } catch (...) {
            set_err(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
    }
    return refuse("GetDiskFreeSpaceW", "host volume information");
}
BOOL WINAPI p_GetDiskFreeSpaceExW(LPCWSTR dir, PULARGE_INTEGER avail, PULARGE_INTEGER total, PULARGE_INTEGER free_bytes) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr && dir != nullptr && rt->names_writable_drive(dir)) {
        std::filesystem::path host;
        if (!writable_host_path(*rt, "GetDiskFreeSpaceExW", dir, /*allow_root=*/true, &host)) {
            return FALSE;
        }
        try {
            std::wstring d = host.wstring();
            if (d.empty() || d.back() != L'\\') {
                d.push_back(L'\\');
            }
            return host_result(::GetDiskFreeSpaceExW(d.c_str(), avail, total, free_bytes));
        } catch (...) {
            set_err(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
    }
    return refuse("GetDiskFreeSpaceExW", "host volume information");
}
namespace {

DWORD copy_w(std::wstring_view s, LPWSTR buf, DWORD size) noexcept {
    if (buf == nullptr || size <= s.size()) {
        return static_cast<DWORD>(s.size() + 1u);
    }
    std::memcpy(buf, s.data(), s.size() * sizeof(wchar_t));
    buf[s.size()] = L'\0';
    return static_cast<DWORD>(s.size());
}

}  // namespace

// The guest's temporary directory is its package root (the only directory of its file system); the
// host's temporary directory is never named. Writes there are refused like everywhere else.
DWORD WINAPI p_GetTempPathW(DWORD size, LPWSTR buf) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_err(ERROR_INVALID_PARAMETER);
        return 0u;
    }
    return copy_w(rt->guest_root, buf, size);
}

DWORD WINAPI p_GetTempPath2W(DWORD size, LPWSTR buf) noexcept {
    return p_GetTempPathW(size, buf);
}

HANDLE WINAPI p_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition,
                            DWORD flags, HANDLE templ) noexcept;

HANDLE WINAPI p_CreateFile2(LPCWSTR name, DWORD access, DWORD share, DWORD disposition, LPCREATEFILE2_EXTENDED_PARAMETERS) noexcept {
    // Same sandboxed, read-only path as CreateFileW.
    return p_CreateFileW(name, access, share, nullptr, disposition, 0u, nullptr);
}

DWORD WINAPI p_GetCurrentDirectoryW(DWORD size, LPWSTR buf) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        return 0u;
    }
    return copy_w(rt->guest_root, buf, size);  // the guest's current directory is its package root
}

DWORD WINAPI p_GetFullPathNameW(LPCWSTR in, DWORD size, LPWSTR buf, LPWSTR* file_part) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || in == nullptr) {
        set_err(ERROR_INVALID_PARAMETER);
        return 0u;
    }
    try {
        std::wstring p{in};
        std::replace(p.begin(), p.end(), L'/', L'\\');
        std::wstring drive = rt->guest_root.substr(0, 2);  // "G:"
        std::wstring rest;
        if (p.size() >= 2u && p[1] == L':') {
            drive = p.substr(0, 2);
            rest = p.substr(2);
        } else if (!p.empty() && p[0] == L'\\') {
            rest = p;
        } else {
            rest = L"\\" + p;  // relative to the guest's current directory (the package root)
        }
        std::vector<std::wstring> parts;
        std::size_t pos = 0;
        while (pos <= rest.size()) {
            const std::size_t next = rest.find(L'\\', pos);
            std::wstring comp = rest.substr(pos, next == std::wstring::npos ? std::wstring::npos : next - pos);
            if (comp == L"..") {
                if (!parts.empty()) {
                    parts.pop_back();
                }
            } else if (!comp.empty() && comp != L".") {
                parts.push_back(std::move(comp));
            }
            if (next == std::wstring::npos) {
                break;
            }
            pos = next + 1u;
        }
        std::wstring out = drive + L"\\";
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (i != 0u) {
                out.push_back(L'\\');
            }
            out.append(parts[i]);
        }
        const DWORD r = copy_w(out, buf, size);
        if (file_part != nullptr && buf != nullptr && r < size) {
            wchar_t* const slash = std::wcsrchr(buf, L'\\');
            *file_part = (slash != nullptr && slash[1] != L'\0') ? slash + 1 : nullptr;
        }
        return r;
    } catch (...) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return 0u;
    }
}

UINT WINAPI p_GetDriveTypeW(LPCWSTR root) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        return DRIVE_UNKNOWN;
    }
    if (root == nullptr || (root[0] != L'\0' && (root[0] | 0x20) == (rt->guest_root[0] | 0x20))) {
        return DRIVE_FIXED;
    }
    if (const wchar_t w = rt->writable_drive_letter(); w != 0 && root[0] != L'\0' && (root[0] | 0x20) == (w | 0x20)) {
        return DRIVE_FIXED;  // the writable mounted drive
    }
    return DRIVE_NO_ROOT_DIR;
}

DWORD WINAPI p_GetLogicalDrives() noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || rt->guest_root.empty()) {
        return 0u;
    }
    DWORD drives = 1u << ((rt->guest_root[0] | 0x20) - L'a');
    if (const wchar_t w = rt->writable_drive_letter(); w != 0) {
        drives |= 1u << ((w | 0x20) - L'a');
    }
    return drives;
}

// ==== R2: the private-mode import policy ==========================================================================

// ---- Files: real, guest-owned read-only handles ----------------------------------------------------------------
// A file the guest opens is opened through the guest's sandboxed file system (package root, no reparse
// traversal) and handed out as a synchronous read-only handle the guest owns: it can be duplicated
// (_dup) and shares its file position natively.

namespace {

// Attributes of a path relative to the package root, resolved inside it (INVALID_FILE_ATTRIBUTES when it
// does not exist or cannot be resolved). The last error is preserved.
DWORD guest_rel_attributes(GuestRuntime& rt, const std::filesystem::path& rel) noexcept {
    const DWORD saved = ::GetLastError();
    DWORD a = INVALID_FILE_ATTRIBUTES;
    try {
        // An empty path is the package root ("f\.." names it, V3A-10).
        if (auto host = rt.resolve_guest_host_path(rel.empty() ? std::wstring{L"."} : rel.wstring()); host.has_value()) {
            a = ::GetFileAttributesW(host->c_str());
        }
    } catch (...) {
    }
    ::SetLastError(saved);
    return a;
}

bool guest_path_is_directory(GuestRuntime& rt, const std::filesystem::path& rel) noexcept {
    const DWORD a = guest_rel_attributes(rt, rel);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0u;
}

bool guest_parent_is_directory(GuestRuntime& rt, const std::filesystem::path& rel) noexcept {
    try {
        const std::filesystem::path parent = rel.parent_path();
        return rel.empty() || parent.empty() || guest_path_is_directory(rt, parent);
    } catch (...) {
        return true;
    }
}

std::wstring_view without_long_prefix(std::wstring_view p) noexcept {
    if (p.starts_with(L"\\\\?\\UNC\\")) {
        return p;  // never a package path
    }
    return p.starts_with(L"\\\\?\\") ? p.substr(4) : p;
}

// A read-only or attribute-only open of an in-package directory with FILE_FLAG_BACKUP_SEMANTICS (V3A-6): no
// write access, no DELETE, no DELETE_ON_CLOSE (all excluded by the caller); the handle is guest-owned. The
// opened directory must be the canonical in-package path the name resolved to (checked on the handle, so a
// reparse point swapped in meanwhile cannot lead out). INVALID_HANDLE_VALUE when it is not a directory.
HANDLE open_guest_directory(GuestRuntime& rt, LPCWSTR name, DWORD access) noexcept {
    try {
        auto host = rt.resolve_guest_host_path(name);
        if (!host.has_value()) {
            return INVALID_HANDLE_VALUE;
        }
        const DWORD a = ::GetFileAttributesW(host->c_str());
        if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
            return INVALID_HANDLE_VALUE;
        }
        constexpr DWORD kRead = GENERIC_READ | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | FILE_READ_EA |
                                FILE_TRAVERSE | READ_CONTROL | SYNCHRONIZE;
        const HANDLE h = ::CreateFileW(host->c_str(), access & kRead, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return INVALID_HANDLE_VALUE;
        }
        std::wstring final_path(32768u, L'\0');
        const DWORD n = ::GetFinalPathNameByHandleW(h, final_path.data(), static_cast<DWORD>(final_path.size()),
                                                    FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        const std::wstring_view got = (n > 0u && n < final_path.size())
                                          ? without_long_prefix(std::wstring_view{final_path}.substr(0, n))
                                          : std::wstring_view{};
        const std::wstring want_s = host->wstring();
        const std::wstring_view want = without_long_prefix(want_s);
        const bool same = !got.empty() && got.size() == want.size() &&
                          std::equal(got.begin(), got.end(), want.begin(), [](wchar_t x, wchar_t y) {
                              const auto l = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c; };
                              return l(x) == l(y);
                          });
        if (!same) {
            (void)::CloseHandle(h);
            rt.record_refusal("CreateFileW", "directory open resolved outside its in-package path: " + narrow_utf8(name));
            return INVALID_HANDLE_VALUE;
        }
        own_handle(h);
        set_err(ERROR_SUCCESS);
        return h;
    } catch (...) {
        return INVALID_HANDLE_VALUE;
    }
}

// Does Win32 path translation name the single path component `leaf` as the NUL device (GetFullPathNameW gives
// "\\.\NUL" for it)? The last error is kept.
bool host_names_nul_device(std::wstring_view leaf) {
    const std::wstring l{leaf};
    const DWORD saved = ::GetLastError();
    std::wstring full(64u, L'\0');
    DWORD n = ::GetFullPathNameW(l.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (n >= full.size()) {
        full.assign(static_cast<std::size_t>(n) + 1u, L'\0');
        n = ::GetFullPathNameW(l.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    }
    ::SetLastError(saved);
    if (n == 0u || n >= full.size()) {
        return false;
    }
    full.resize(n);
    constexpr std::wstring_view kNul = L"\\\\.\\nul";
    return full.size() == kNul.size() &&
           std::equal(full.begin(), full.end(), kNul.begin(), [](wchar_t x, wchar_t y) {
               return ((x >= L'A' && x <= L'Z') ? static_cast<wchar_t>(x + 32) : x) == y;
           });
}

}  // namespace

NulForm nul_device_form(GuestRuntime& rt, std::wstring_view name, std::wstring* host_name) noexcept {
    try {
        std::wstring p{name};
        std::replace(p.begin(), p.end(), L'/', L'\\');
        const auto ieq = [](std::wstring_view a, std::wstring_view b) noexcept {
            const auto l = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c; };
            return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [&](wchar_t x, wchar_t y) {
                       return l(x) == l(y);
                   });
        };
        if (ieq(p, L"\\\\.\\nul") || ieq(p, L"\\\\?\\nul")) {
            *host_name = p;  // the device namespace names NUL itself (measured: opens it)
            return NulForm::Serve;
        }
        const std::size_t sep = p.find_last_of(L'\\');
        const std::wstring_view leaf = (sep == std::wstring::npos) ? std::wstring_view{p} : std::wstring_view{p}.substr(sep + 1u);
        const std::wstring_view dir = (sep == std::wstring::npos) ? std::wstring_view{} : std::wstring_view{p}.substr(0, sep + 1u);
        // A last component that starts with "nul" and that Win32 path translation names as the NUL device
        // (V3A-16). Measured (45 forms, Windows 11): the forms that open NUL are exactly those GetFullPathNameW
        // turns into "\\.\nul" - "nul", "NUL:", "nul :", "nul. :", "nul . :", "nul  :  ", "nul::", "nul: :",
        // "nul : :", "nul:.", "nul:..", "nul :.", "nul:. .", "nul. .:", "nul..:" ...; while "nul. : .", "nul.: ",
        // "nul.:.", "nul :: ", "nul::.", "nul:::", "nul\t:", "nul.txt:" (123) and "nul:x", "nul :x", "nul:$DATA",
        // "nul::$DATA", "nul:\t", "nul:a.", "nul .txt" (2) do not. The rule is the host's own translation of the
        // component, asked directly (a lexical computation: nothing is opened, the current directory is not used for
        // a device), so a served form is exactly a form that natively opens the device.
        if (leaf.size() < 3u || !ieq(leaf.substr(0, 3u), L"nul") || dir.starts_with(L"\\\\") ||
            !host_names_nul_device(leaf)) {
            return NulForm::NotNul;
        }
        if (!dir.empty()) {
            // The prefix must be the package's (an escape is refused by the caller's resolution of the whole
            // name) and exist (natively ERROR_PATH_NOT_FOUND; measured: an existing file as the prefix, as in
            // "dir\file.txt\NUL", still opens NUL).
            auto host = rt.resolve_guest_host_path(dir);
            if (!host.has_value()) {
                return host.error().category == core::ErrorCategory::PermissionDenied ? NulForm::NotNul
                                                                                      : NulForm::Missing;
            }
            std::wstring prefix = *host;
            while (prefix.size() > 3u && prefix.back() == L'\\') {
                prefix.pop_back();
            }
            const DWORD saved = ::GetLastError();
            const DWORD a = ::GetFileAttributesW(prefix.c_str());
            ::SetLastError(saved);
            if (a == INVALID_FILE_ATTRIBUTES) {
                return NulForm::Missing;
            }
        }
        *host_name = std::wstring{leaf};  // a DOS device name: the host resolves it to NUL in any directory
        return NulForm::Serve;
    } catch (...) {
        return NulForm::NotNul;
    }
}

bool has_default_stream_suffix(std::wstring_view path) noexcept {
    const std::size_t end = path.find_last_not_of(L". ");  // the Win32 end-of-path normalization
    if (end == std::wstring_view::npos || end + 1u <= kDefaultStreamSuffixLength) {
        return false;
    }
    const std::wstring_view tail = path.substr(end + 1u - kDefaultStreamSuffixLength, kDefaultStreamSuffixLength);
    constexpr std::wstring_view kSuffix = L"::$DATA";
    for (std::size_t i = 0; i < kSuffix.size(); ++i) {
        wchar_t c = tail[i];
        if (c >= L'a' && c <= L'z') {
            c = static_cast<wchar_t>(c - (L'a' - L'A'));
        }
        if (c != kSuffix[i]) {
            return false;
        }
    }
    return true;
}

HANDLE WINAPI p_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition,
                            DWORD flags, HANDLE templ) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr || name == nullptr || rt->asset_fs == nullptr) {
        set_err(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    if (templ != nullptr && admit("CreateFileW", templ) == GuestHandleKind::Foreign) {
        return INVALID_HANDLE_VALUE;
    }
    // The NUL device (V3A-10): the host's NUL, opened as asked (reads end at once, writes are discarded; the
    // host answers every access, disposition and flag natively), a handle the guest owns and that is closed
    // with the guest. Not inheritable: the guest starts no processes.
    try {
        std::wstring nul_name;
        switch (nul_device_form(*rt, name, &nul_name)) {
        case NulForm::Serve: {
            const HANDLE h = ::CreateFileW(nul_name.c_str(), access, share, nullptr, disposition, flags, nullptr);
            const DWORD err = ::GetLastError();
            own_handle(h);
            set_err(err);
            return h;
        }
        case NulForm::Missing:
            set_err(ERROR_PATH_NOT_FOUND);
            return INVALID_HANDLE_VALUE;
        case NulForm::NotNul:
            break;
        }
    } catch (...) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
    if (rt->names_writable_drive(name)) {
        return open_on_writable_drive(*rt, "CreateFileW", name, access, share, sa, disposition, flags, templ);
    }
    constexpr DWORD kWriteAccess = GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE |
                                   FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | WRITE_DAC | WRITE_OWNER;
    if ((access & kWriteAccess) != 0u || disposition != OPEN_EXISTING) {
        // pz_kernel32 refuses writes and creation (recorded).
        const auto f = prev_of<decltype(&::CreateFileW)>(&Win32State::prev_create_file_w);
        if (f == nullptr) {
            set_err(ERROR_ACCESS_DENIED);
            return INVALID_HANDLE_VALUE;
        }
        return f(name, access, share, sa, disposition, flags, nullptr);
    }
    try {
        auto rel = rt->resolve_guest_read_path(name);  // records the escape diagnostic
        if (!rel.has_value() && rel.error().category == core::ErrorCategory::PlatformWin32 && rel.error().os_code != 0u) {
            set_err(static_cast<DWORD>(rel.error().os_code));  // a name that does not exist (not an escape)
            return INVALID_HANDLE_VALUE;
        }
        if (!rel.has_value()) {
            rt->record_refusal("CreateFileW", "path outside the guest package: " + narrow_utf8(name));
            set_err(ERROR_ACCESS_DENIED);
            return INVALID_HANDLE_VALUE;
        }
        if ((flags & FILE_FLAG_DELETE_ON_CLOSE) != 0u) {
            rt->record_refusal("CreateFileW", "FILE_FLAG_DELETE_ON_CLOSE on a guest package file: " + narrow_utf8(name));
            set_err(ERROR_ACCESS_DENIED);
            return INVALID_HANDLE_VALUE;
        }
        auto file = rt->asset_fs->open_file_read_only(narrow_utf8(rel->generic_wstring()));
        if (!file.has_value()) {
            // "dir::$DATA" names no directory (measured: ERROR_ACCESS_DENIED, also with backup semantics).
            if ((flags & FILE_FLAG_BACKUP_SEMANTICS) != 0u && !has_default_stream_suffix(name)) {
                if (const HANDLE d = open_guest_directory(*rt, name, access); d != INVALID_HANDLE_VALUE) {
                    return d;
                }
            }
            const core::Error& e = file.error();
            DWORD err = e.category == core::ErrorCategory::PermissionDenied ? ERROR_ACCESS_DENIED
                        : (e.category == core::ErrorCategory::PlatformWin32 && e.os_code != 0u)
                            ? static_cast<DWORD>(e.os_code)
                            : ERROR_FILE_NOT_FOUND;
            if (err == ERROR_FILE_NOT_FOUND && !guest_parent_is_directory(*rt, *rel)) {
                err = ERROR_PATH_NOT_FOUND;  // a missing directory on the way, as natively
            } else if (err != ERROR_PATH_NOT_FOUND && guest_path_is_directory(*rt, *rel)) {
                // A directory without FILE_FLAG_BACKUP_SEMANTICS: ERROR_ACCESS_DENIED, or ERROR_PATH_NOT_FOUND
                // when it is named with a trailing separator (both measured).
                const std::wstring_view n{name};
                err = (!n.empty() && (n.back() == L'\\' || n.back() == L'/')) ? ERROR_PATH_NOT_FOUND : ERROR_ACCESS_DENIED;
            }
            set_err(err);
            return INVALID_HANDLE_VALUE;
        }
        constexpr DWORD kKeptFlags = FILE_FLAG_OVERLAPPED | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_RANDOM_ACCESS;
        const HANDLE h = ::ReOpenFile(static_cast<HANDLE>((*file)->native_handle()), GENERIC_READ, FILE_SHARE_READ,
                                      flags & kKeptFlags);
        if (h == INVALID_HANDLE_VALUE) {
            set_err(::GetLastError());
            return INVALID_HANDLE_VALUE;
        }
        own_handle(h);
        set_err(ERROR_SUCCESS);
        return h;
    } catch (...) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
}

HANDLE WINAPI p_CreateFileA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disposition,
                            DWORD flags, HANDLE templ) noexcept {
    if (name == nullptr) {
        set_err(ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    try {
        const std::wstring w = widen_acp(name);
        return p_CreateFileW(w.c_str(), access, share, sa, disposition, flags, templ);
    } catch (...) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE_VALUE;
    }
}

BOOL WINAPI p_SetFilePointerEx(HANDLE h, LARGE_INTEGER dist, PLARGE_INTEGER pos, DWORD method) noexcept {
    const GuestHandleKind k = admit("SetFilePointerEx", h);
    if (k == GuestHandleKind::ShimFile) {
        const auto f = prev_of<decltype(&::SetFilePointerEx)>(&Win32State::prev_set_file_pointer_ex);
        return (f != nullptr) ? f(h, dist, pos, method) : FALSE;
    }
    if (!is_real_guest_handle(k)) {
        if (k != GuestHandleKind::Foreign) {
            set_err(ERROR_INVALID_HANDLE);
        }
        return FALSE;
    }
    return ::SetFilePointerEx(h, dist, pos, method);
}

BOOL WINAPI p_GetFileSizeEx(HANDLE h, PLARGE_INTEGER size) noexcept {
    const GuestHandleKind k = admit("GetFileSizeEx", h);
    if (k == GuestHandleKind::ShimFile) {
        const auto f = prev_of<decltype(&::GetFileSizeEx)>(&Win32State::prev_get_file_size_ex);
        return (f != nullptr) ? f(h, size) : FALSE;
    }
    if (!is_real_guest_handle(k)) {
        if (k != GuestHandleKind::Foreign) {
            set_err(ERROR_INVALID_HANDLE);
        }
        return FALSE;
    }
    return ::GetFileSizeEx(h, size);
}

BOOL WINAPI p_PeekNamedPipe(HANDLE h, LPVOID b, DWORD n, LPDWORD r, LPDWORD avail, LPDWORD left) noexcept {
    return if_real<BOOL>("PeekNamedPipe", h, FALSE, [&] { return ::PeekNamedPipe(h, b, n, r, avail, left); });
}

// The shim's events: the shim acts only on its own table; the wrapper records foreign values.
BOOL WINAPI p_SetEvent(HANDLE h) noexcept {
    if (admit("SetEvent", h) == GuestHandleKind::Foreign) {
        return FALSE;
    }
    const auto f = prev_of<decltype(&::SetEvent)>(&Win32State::prev_set_event);
    return (f != nullptr) ? f(h) : FALSE;
}

BOOL WINAPI p_ResetEvent(HANDLE h) noexcept {
    if (admit("ResetEvent", h) == GuestHandleKind::Foreign) {
        return FALSE;
    }
    const auto f = prev_of<decltype(&::ResetEvent)>(&Win32State::prev_reset_event);
    return (f != nullptr) ? f(h) : FALSE;
}

// ---- Threads: only the guest's own -------------------------------------------------------------------------------

// CREATE_SUSPENDED: the guest thread exists (and is joinable, and has run DLL_THREAD_ATTACH) but waits -
// cancellably - before its guest entry until the suspend count reaches zero. A thread that is never
// resumed is ended by the guest's exit like any blocked guest thread (natively it is killed with the
// process); nothing is stranded. Deliberately not an OS-suspended thread: the exit path cannot end one.
namespace {

// susp().m is taken by polling (no thread ever blocks inside the lock's wait machinery): a thread the guest
// suspends while it waits for the lock holds nothing. `from_guest`: the caller entered from guest code and holds
// no runtime lock (SuspendThread, ResumeThread, the CREATE_SUSPENDED paths) - its waits between two attempts are
// then marked as holding nothing (HoldsNothingMark, X12), so a suspender accepts it stopped there. The exit hook,
// which may run inside an exit path, waits unmarked.
class SuspendLock {
public:
    explicit SuspendLock(bool from_guest = false) noexcept {
        for (unsigned spin = 0; !susp().m.try_lock(); ++spin) {
            if (from_guest) {
                const HoldsNothingMark idle;  // ends before the next try_lock
                back_off(spin);
            } else {
                back_off(spin);
            }
        }
        t_suspend_leaf_held = true;
    }
    ~SuspendLock() {
        t_suspend_leaf_held = false;
        susp().m.unlock();
    }
    SuspendLock(const SuspendLock&) = delete;
    SuspendLock& operator=(const SuspendLock&) = delete;

private:
    static void back_off(unsigned spin) noexcept {
        if (spin < 64u) {
            YieldProcessor();
        } else if (spin < 4096u) {
            (void)::SwitchToThread();
        } else {
            (void)marked_sleep(1u, FALSE);  // holds nothing here: a safepoint (V3B-20)
        }
    }
};

// Not noexcept, and nothing with a destructor is live around the guest call: guest exceptions and the
// exit unwind pass through this frame unchanged.
std::uint64_t suspended_start_trampoline(std::uint64_t arg, std::uint64_t) {
    auto* const s = reinterpret_cast<PzSuspendedStart*>(arg);
    void* h[1] = {s->go};
    // Ends this thread when the guest exits. A resume racing the exit can satisfy the wait first (the
    // lowest index wins), so the exit is checked again after waking (V3A-3): a thread whose process is
    // ending never starts its entry. Its record stays in susp().not_started and is released - once - with
    // the guest's state.
    const std::uint32_t woke = cancellable_wait(h, 1u, false, INFINITE, false);
    exit_thread_if_cancelled();
    if (woke != WAIT_OBJECT_0) {
        if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
            rt->record_refusal("ResumeThread", "the wait of a CREATE_SUSPENDED thread failed; its entry is not run");
        }
        end_current_guest_thread(ERROR_INVALID_HANDLE);
    }
    LPTHREAD_START_ROUTINE start = nullptr;
    LPVOID param = nullptr;
    {
        SuspendLock lock{true};
        start = s->start;
        param = s->param;
        SuspendState& ss = susp();
        for (std::size_t i = 0; i < ss.not_started_count; ++i) {
            if (ss.not_started[i].rec == s) {
                remove_entry(ss.not_started, ss.not_started_count, i);
                break;
            }
        }
    }
    (void)::CloseHandle(s->go);
    delete s;
    return start(param);
}

}  // namespace

HANDLE create_suspended_guest_thread(GuestRuntime& rt, LPTHREAD_START_ROUTINE start, LPVOID param,
                                     std::uint64_t stack_size, bool is_reservation, LPDWORD tid) noexcept {
    // The trampoline is a host entry, so the guest entry is checked here as create_guest_thread would.
    const auto e = reinterpret_cast<std::uintptr_t>(start);
    if ((e < rt.image_base || e - rt.image_base >= rt.image_size) &&
        private_module_for(rt, reinterpret_cast<const void*>(start)) == nullptr) {
        set_err(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    auto* const s = new (std::nothrow) PzSuspendedStart{};
    if (s == nullptr) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    s->start = start;
    s->param = param;
    s->go = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (s->go == nullptr) {
        delete s;
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    // The record's entry is reserved before the thread exists (fixed table, X12) and names the thread before the
    // handle reaches the guest, so ResumeThread always finds it; the thread reads it only after `go` is set.
    bool reserved = false;
    {
        SuspendLock lock{true};
        SuspendState& ss = susp();
        if (ss.not_started_count < ss.not_started.size()) {
            ss.not_started[ss.not_started_count++] = NotStartedRecord{0u, s};
            reserved = true;
        }
    }
    if (!reserved) {
        (void)::CloseHandle(s->go);
        delete s;
        rt.record_refusal("CreateThread", "CREATE_SUSPENDED: 4096 suspended-created threads have not started yet; "
                                          "no record for another (natively CreateThread can fail for resources)");
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    auto created = create_guest_thread(rt, reinterpret_cast<std::uintptr_t>(&suspended_start_trampoline),
                                       reinterpret_cast<std::uint64_t>(s), false, "guest CreateThread (suspended)",
                                       stack_size, is_reservation, /*host_trampoline=*/true);
    {
        SuspendLock lock{true};
        SuspendState& ss = susp();
        for (std::size_t i = 0; i < ss.not_started_count; ++i) {
            if (ss.not_started[i].rec == s) {
                if (created.has_value()) {
                    ss.not_started[i].tid = created->host_thread_id;
                } else {
                    remove_entry(ss.not_started, ss.not_started_count, i);
                }
                break;
            }
        }
    }
    if (!created.has_value()) {
        (void)::CloseHandle(s->go);
        delete s;
        set_err(created.error().category == core::ErrorCategory::OutOfBounds ? ERROR_INVALID_PARAMETER
                                                                              : ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    if (tid != nullptr) {
        *tid = created->host_thread_id;
    }
    return static_cast<HANDLE>(created->host_handle);
}

// ---- SuspendThread / ResumeThread (V3B-13) ----------------------------------------------------------------------
// Natively a suspended thread is killed with its process like any other. Here a guest thread ends only at a
// cancellation point, which an OS-suspended thread never reaches, so the guest's exit resumes every thread the
// guest suspended (resume_guest_threads_at_exit, called when the exit is signalled - after the exit callbacks,
// which natively also run while the suspended threads stay suspended): its suspend count goes to zero and it ends
// at its next cancellation point, exactly as a running thread does. A thread that, once resumed, never reaches
// one is stranded as any spinning thread is. Until then the calls act on the real thread, so their results (the
// previous suspend count, the errors) are the native ones.

namespace {

// Resumes `t` until its suspend count is zero.
void resume_fully(HANDLE t) noexcept {
    for (DWORD i = 0; i <= MAXIMUM_SUSPEND_COUNT; ++i) {
        const DWORD prev = ::ResumeThread(t);
        if (prev == static_cast<DWORD>(-1) || prev <= 1u) {
            return;
        }
    }
}

// Access the runtime needs on a thread the guest suspends: suspend / resume it, read its context (safepoint check),
// identify it.
constexpr DWORD kSuspendRecordAccess =
    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE;

// Host functions the suspension code calls under SuspendLock, resolved once at install (X12: resolving takes the
// loader's locks, never done under the leaf lock).
struct SuspendApis {
    // KERNELBASE!CompareObjectHandles (Windows 10 1607+; not in kernel32.lib). Without it the remembered handle
    // is always replaced, which is equally correct.
    BOOL(WINAPI* compare)(HANDLE, HANDLE){nullptr};
    // Fallback (c)'s list (X12, V3B-27): the system-call stubs of ntdll and win32u whose calls block until an
    // event, a time, a message or I/O arrives. A stub is 0x20 bytes; a thread inside its system call has its
    // instruction pointer inside it.
    std::array<std::uintptr_t, 24> blocking_stubs{};
    std::size_t blocking_stub_count{0};
};

SuspendApis resolve_suspend_apis() noexcept {
    SuspendApis a{};
    if (const HMODULE kb = ::GetModuleHandleW(L"kernelbase.dll"); kb != nullptr) {
        a.compare = reinterpret_cast<BOOL(WINAPI*)(HANDLE, HANDLE)>(
            reinterpret_cast<void*>(::GetProcAddress(kb, "CompareObjectHandles")));
    }
    const auto add = [&a](HMODULE m, const char* name) {
        if (m == nullptr || a.blocking_stub_count == a.blocking_stubs.size()) {
            return;
        }
        if (const FARPROC p = ::GetProcAddress(m, name); p != nullptr) {
            a.blocking_stubs[a.blocking_stub_count++] = reinterpret_cast<std::uintptr_t>(p);
        }
    };
    const HMODULE nt = ::GetModuleHandleW(L"ntdll.dll");
    for (const char* n : {"NtWaitForSingleObject", "NtWaitForMultipleObjects", "NtWaitForMultipleObjects32",
                          "NtWaitForAlertByThreadId", "NtWaitForKeyedEvent", "NtWaitForWorkViaWorkerFactory",
                          "NtDelayExecution", "NtSignalAndWaitForSingleObject", "NtRemoveIoCompletion",
                          "NtRemoveIoCompletionEx", "NtReadFile"}) {
        add(nt, n);
    }
    // win32u is loaded with user32, which the host imports (MsgWaitForMultipleObjectsEx); a stub it does not
    // export, or a win32u not loaded, leaves the call unlisted (fallback (d) then).
    const HMODULE wu = ::GetModuleHandleW(L"win32u.dll");
    for (const char* n : {"NtUserMsgWaitForMultipleObjectsEx", "NtUserGetMessage", "NtUserWaitMessage",
                          "NtUserRealWaitMessageEx"}) {
        add(wu, n);
    }
    return a;
}

// Initialized by the first call - made at install, before any guest thread runs - and read-only afterwards.
const SuspendApis& suspend_apis() noexcept {
    static const SuspendApis a = resolve_suspend_apis();
    return a;
}

// Under SuspendLock: true when `rip` is inside one of the listed blocking system-call stubs.
bool in_blocking_stub(std::uintptr_t rip) noexcept {
    const SuspendApis& a = suspend_apis();
    for (std::size_t i = 0; i < a.blocking_stub_count; ++i) {
        if (rip - a.blocking_stubs[i] < 0x20u) {
            return true;
        }
    }
    return false;
}

// Under SuspendLock, with the remembered-thread table full: forgets the threads that ended (they need no resume).
void forget_ended_threads(SuspendState& s) noexcept {
    for (std::size_t i = 0; i < s.thread_count;) {
        if (::WaitForSingleObject(s.threads[i].h, 0u) == WAIT_OBJECT_0) {  // a poll: never waits
            (void)::CloseHandle(s.threads[i].h);
            remove_entry(s.threads, s.thread_count, i);
        } else {
            ++i;
        }
    }
}

// Under SuspendLock: the runtime's own handle of `h`'s thread `tid` (remembered so the exit can resume the thread;
// it also reads the thread's context, which the guest's handle may not allow). A thread id can be reused after its
// thread ended, so a remembered handle that names another thread object is replaced. nullptr (last error set) when
// no such handle can be made; *full is set too when the table has no room (the caller records the refusal after
// releasing the lock).
HANDLE remember_thread(SuspendState& s, DWORD tid, HANDLE h, bool* full) noexcept {
    const auto compare = suspend_apis().compare;
    const std::size_t i = find_entry(s.threads, s.thread_count, tid);
    if (i != kNoEntry && compare != nullptr && compare(s.threads[i].h, h) != FALSE) {
        return s.threads[i].h;
    }
    if (i == kNoEntry && s.thread_count == s.threads.size()) {
        forget_ended_threads(s);
        if (s.thread_count == s.threads.size()) {
            *full = true;
            ::SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
    }
    HANDLE dup = nullptr;
    if (::DuplicateHandle(::GetCurrentProcess(), h, ::GetCurrentProcess(), &dup, kSuspendRecordAccess, FALSE, 0u) ==
        FALSE) {
        // The guest's handle may carry less access than the record needs; the thread is the same object when an
        // opened handle compares equal to it.
        dup = ::OpenThread(kSuspendRecordAccess, FALSE, tid);
        if (dup != nullptr && (compare == nullptr || compare(dup, h) == FALSE)) {
            (void)::CloseHandle(dup);
            dup = nullptr;
        }
        if (dup == nullptr) {
            ::SetLastError(ERROR_ACCESS_DENIED);
            return nullptr;
        }
    }
    if (i != kNoEntry) {
        (void)::CloseHandle(s.threads[i].h);
        s.threads[i].h = dup;
        return dup;
    }
    s.threads[s.thread_count++] = RememberedThread{tid, dup};  // room checked above
    return dup;
}

// SuspendThread / ResumeThread once the guest's exit was signalled: natively every thread but the one ending the
// process is being killed. A guest thread that is being cancelled ends here (natively it is dead already). The
// thread ending the process - or a thread without an exit anchor - gets what the native call returns for a
// thread that ended (measured: SuspendThread -1 with ERROR_ACCESS_DENIED, ResumeThread 0, last error untouched):
// its target is natively dead, and this runtime ends it at its next cancellation point. A thread suspending
// itself here would natively never run again; it is refused (recorded) instead. Call with no lock held.
DWORD suspension_after_exit(bool suspend, bool self) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr && rt->exit_owner_tid.load(std::memory_order_acquire) != ::GetCurrentThreadId()) {
        exit_thread_if_cancelled();
    }
    if (!suspend) {
        return 0u;
    }
    if (self && rt != nullptr) {
        rt->record_refusal("SuspendThread",
                           "the thread ending the guest process cannot suspend itself (natively it never runs again)");
    }
    set_err(ERROR_ACCESS_DENIED);
    return static_cast<DWORD>(-1);
}

// ---- Safepoint suspension (V3B-18 / V3B-20) -----------------------------------------------------------------------
// A guest thread the guest suspends while it executes host code may hold anything of the host's: a runtime mutex
// (GuestRuntime::mutex in FlsGetValue), a shard lock of the lock or condition-variable tables, the host C runtime's
// heap lock, a loader or provider lock. Every other thread that needs it - other guest threads, the host's own
// exit and timeout paths - would then wait until the guest resumes the thread, which it may never do. Natively the
// guest can only hurt itself that way; here it would hang the host. So the guest's SuspendThread of another thread
// stops it only where it holds nothing of the host's:
//   (a) its instruction pointer is in guest code (the EXE image or a private runtime module): no runtime lock is
//       held while guest code runs (every guest callback is made with no runtime lock held);
//   (a') it is inside a system call that guest code made directly (the system-call stub's return address is in
//       guest code);
//   (b) it is inside the blocking kernel call of one of the runtime's own waits (blocking_mark.hpp): the call's
//       record is set and the thread's context is the return of a system call within the record's depth;
//   (e) it is inside a HoldsNothingMark stretch (X12, V3B-26): another SuspendThread / ResumeThread backing off
//       between two attempts at SuspendLock, with every lock released (blocking_mark.hpp states the race). So two
//       threads suspending each other, a ring of them or a storm never fall back.
// Otherwise it is resumed and stopped again a moment later. The guest's handle makes every suspension, so the
// results and errors are the native ones; a thread whose count was already above zero was stopped at such a point
// before (or by the fallbacks below) and is not checked again. Fallbacks, so that the call always returns:
//   (c) a thread that stays inside one of the listed blocking system-call stubs (SuspendApis: NtWaitFor*,
//       NtDelayExecution, NtSignalAndWaitForSingleObject, NtRemoveIoCompletion(Ex), NtReadFile and win32u's
//       message waits) that is not marked - the same context in kStableSamples samples spanning at least
//       kStableSpanUs - is blocked in the kernel; it stays suspended (natively it would be) and the first time per
//       thread a debug-log line names the call (to find a missing mark). A thread in any other system call
//       (NtClose, NtCreateEvent, ...) is runnable even when it was seen there for a while (it was not scheduled):
//       it is sampled on, and stays under rule (d) at worst (X12, V3B-27);
//   (d) a thread still running host code after kSafepointCapMs stays suspended as natively, with a debug-log line.
// Both are counted; the debug-log lines are written at teardown, once no guest thread runs.
// INVARIANT (X12): a fallback may leave a thread suspended while it holds a lock of the host's (GuestRuntime::mutex,
// the host heap's lock, a loader lock). That is acceptable only because the host's own end of the guest no longer
// depends on any of them: at the decision to end (time limit, teardown, the guest's exit) the exit status is written
// lock-free, cancellation is signalled first, and the exit hook resumes every suspended thread under SuspendLock
// alone (a leaf that no suspended thread holds, whose holder never waits) and records nothing; only then, with no
// thread left suspended, does the host take a lock a guest thread may hold briefly (the thread manager's, the host
// heap's), and GuestRuntime::mutex not before every guest thread has ended or is declared stranded (the audit is in
// GuestProcess::run). Other guest threads that need the held lock wait, as natively they would wait for a lock
// their process suspended.

constexpr unsigned kStableSamples = 4u;
constexpr std::uint64_t kStableSpanUs = 2000u;  // >> a system call that does not block (microseconds)
constexpr std::uint64_t kStableGapUs = 500u;     // between two samples of a thread seen in a system call
constexpr std::uint64_t kSafepointCapMs = 1000u;

std::uint64_t now_us() noexcept {
    static const std::uint64_t freq = [] {
        LARGE_INTEGER f{};
        (void)::QueryPerformanceFrequency(&f);
        return static_cast<std::uint64_t>(f.QuadPart != 0 ? f.QuadPart : 1);
    }();
    LARGE_INTEGER c{};
    (void)::QueryPerformanceCounter(&c);
    return static_cast<std::uint64_t>(c.QuadPart) / freq * 1'000'000u +
           static_cast<std::uint64_t>(c.QuadPart) % freq * 1'000'000u / freq;
}

// Reads of a stopped thread's code bytes and stack slot (no C++ objects: SEH only; not instrumented - the stack of
// another thread may carry sanitizer redzones around, never on, its return-address slots).
__declspec(no_sanitize_address) bool read_code_pair(std::uintptr_t a, unsigned char* out) noexcept {
    __try {
        out[0] = *reinterpret_cast<const volatile unsigned char*>(a - 2u);
        out[1] = *reinterpret_cast<const volatile unsigned char*>(a - 1u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

__declspec(no_sanitize_address) bool read_stack_word(std::uintptr_t a, std::uintptr_t* out) noexcept {
    __try {
        *out = *reinterpret_cast<const volatile std::uintptr_t*>(a);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct StopSample {
    std::uintptr_t rip{0};
    std::uintptr_t rsp{0};
    std::uintptr_t ret{0};     // [rsp] when in a system call (the stub's return address)
    bool in_syscall{false};    // the context is the return of a system call (syscall / int 2Eh)
};

// True when the stopped thread `tid` (context `c`) holds nothing of the host's ((a), (a'), (b) above). Takes no
// lock: the private modules' ranges are fixed for the guest's lifetime and the marks are atomics.
bool stopped_at_safepoint(const GuestRuntime& rt, DWORD tid, const CONTEXT& c, StopSample& s) noexcept {
    s.rip = static_cast<std::uintptr_t>(c.Rip);
    s.rsp = static_cast<std::uintptr_t>(c.Rsp);
    s.ret = 0u;
    unsigned char b[2] = {0u, 0u};
    s.in_syscall = read_code_pair(s.rip, b) && ((b[0] == 0x0Fu && b[1] == 0x05u) || (b[0] == 0xCDu && b[1] == 0x2Eu));
    if (rt.guest_module_base_for(reinterpret_cast<const void*>(s.rip)) != 0u) {
        return true;  // (a)
    }
    const BlockingMarkSlot* const m = find_blocking_mark_slot(tid);
    if (m != nullptr && m->holds_nothing.load(std::memory_order_seq_cst) != 0u) {
        return true;  // (e)
    }
    if (!s.in_syscall) {
        return false;
    }
    if (read_stack_word(s.rsp, &s.ret) && rt.guest_module_base_for(reinterpret_cast<const void*>(s.ret)) != 0u) {
        return true;  // (a')
    }
    if (m != nullptr) {
        const std::uintptr_t sp = m->sp.load(std::memory_order_acquire);
        const std::uintptr_t depth = m->depth.load(std::memory_order_relaxed);
        if (sp != 0u && sp >= s.rsp && sp - s.rsp <= depth) {
            return true;  // (b)
        }
    }
    return false;
}

// Under SuspendLock: notes a fallback for the debug log (written at teardown, once no guest thread runs: naming a
// module and the log itself take locks the stopped thread may hold). Once per thread; fixed storage, nothing
// allocated.
void note_safepoint_fallback(SuspendState& s, DWORD tid, const StopSample& at, bool cap) noexcept {
    if (cap) {
        ++s.cap_hits;
    } else {
        ++s.kernel_fallbacks;
    }
    for (std::size_t i = 0; i < s.noted_count; ++i) {
        if (s.noted[i] == tid) {
            return;
        }
    }
    if (s.noted_count < s.noted.size()) {
        s.noted[s.noted_count++] = tid;
    }
    if (s.note_count < s.notes.size()) {
        s.notes[s.note_count++] = SafepointNote{tid, at.rip, at.ret, cap};
    } else {
        ++s.notes_dropped;
    }
}

std::string describe_code_address(const GuestRuntime& rt, std::uintptr_t a) {
    char buf[320];
    if (a == 0u) {
        return "?";
    }
    if (const std::uintptr_t base = rt.guest_module_base_for(reinterpret_cast<const void*>(a)); base != 0u) {
        (void)std::snprintf(buf, sizeof(buf), "%s+0x%llX", base == rt.image_base ? "guest-exe" : "private-module",
                            static_cast<unsigned long long>(a - base));
        return buf;
    }
    HMODULE m = nullptr;
    if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCWSTR>(a), &m) != FALSE &&
        m != nullptr) {
        wchar_t path[MAX_PATH] = {};
        const DWORD n = ::GetModuleFileNameW(m, path, MAX_PATH);
        const wchar_t* leaf = path;
        for (DWORD i = 0; i < n; ++i) {
            if (path[i] == L'\\' || path[i] == L'/') {
                leaf = path + i + 1;
            }
        }
        (void)std::snprintf(buf, sizeof(buf), "%ls+0x%llX", leaf,
                            static_cast<unsigned long long>(a - reinterpret_cast<std::uintptr_t>(m)));
        return buf;
    }
    (void)std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(a));
    return buf;
}


// Writes the noted fallbacks to the debug log. Call only when no guest thread runs any more (teardown; X12).
void flush_safepoint_notes(GuestRuntime& rt) noexcept {
    SuspendState& s = susp();
    std::array<SafepointNote, 64> notes{};
    std::size_t n = 0;
    std::uint64_t dropped = 0, kernel = 0, cap = 0;
    {
        SuspendLock lock;
        n = s.note_count;
        notes = s.notes;
        dropped = s.notes_dropped;
        kernel = s.kernel_fallbacks;
        cap = s.cap_hits;
        s.note_count = 0u;
        s.notes_dropped = 0u;
    }
    try {
        for (std::size_t i = 0; i < n; ++i) {
            const SafepointNote& e = notes[i];
            char line[768];
            if (e.cap) {
                (void)std::snprintf(line, sizeof(line),
                                    "SuspendThread: thread %lu ran host code for %llu ms without reaching a point where "
                                    "it holds nothing of the host's; it was left suspended at %s (as natively)",
                                    static_cast<unsigned long>(e.tid), static_cast<unsigned long long>(kSafepointCapMs),
                                    describe_code_address(rt, e.rip).c_str());
            } else {
                (void)std::snprintf(line, sizeof(line),
                                    "SuspendThread: thread %lu is blocked in a system call the runtime does not mark "
                                    "(%s, called from %s); it was left suspended there",
                                    static_cast<unsigned long>(e.tid), describe_code_address(rt, e.rip).c_str(),
                                    describe_code_address(rt, e.ret).c_str());
            }
            rt.append_debug_log(line);
        }
        if (dropped != 0u || kernel + cap > n) {
            char line[256];
            (void)std::snprintf(line, sizeof(line),
                                "SuspendThread: %llu suspension(s) left in an unmarked system call, %llu after the "
                                "%llu ms bound (%llu line(s) not written)",
                                static_cast<unsigned long long>(kernel), static_cast<unsigned long long>(cap),
                                static_cast<unsigned long long>(kSafepointCapMs),
                                static_cast<unsigned long long>(dropped));
            rt.append_debug_log(line);
        }
    } catch (...) {
    }
}

// Under SuspendLock: forgets the fallbacks of an earlier guest.
void reset_safepoint_notes(SuspendState& s) noexcept {
    s.note_count = 0u;
    s.notes_dropped = 0u;
    s.noted_count = 0u;
    s.kernel_fallbacks = 0u;
    s.cap_hits = 0u;
}

// Waits about `us` microseconds without holding anything (the target runs meanwhile).
void pause_us(std::uint64_t us) noexcept {
    const std::uint64_t until = now_us() + us;
    unsigned spins = 0u;
    while (now_us() < until) {
        if (++spins % 16u == 0u) {
            (void)::SwitchToThread();
        } else {
            YieldProcessor();
        }
    }
}

enum class SafepointResult : std::uint8_t { Done, AfterExit, TableFull };

// The guest's SuspendThread of another guest thread `tid` (through the guest's handle `h`). Done: *out is the
// native result (the previous suspend count, or -1 with the native error). AfterExit: the guest's exit was
// signalled meanwhile; the caller applies suspension_after_exit. TableFull: no room to remember the thread; not
// suspended (the caller records the refusal).
SafepointResult suspend_at_safepoint(GuestRuntime& rt, HANDLE h, DWORD tid, DWORD* out) noexcept {
    SuspendState& s = susp();
    const std::uint64_t start = now_us();
    StopSample first_stable{};
    std::uint64_t stable_since = 0u;
    unsigned stable = 0u;
    for (unsigned attempt = 0;; ++attempt) {
        bool in_syscall = false;
        {
            SuspendLock lock{true};
            if (s.exit_resumed || rt.exit_requested()) {
                return SafepointResult::AfterExit;
            }
            bool full = false;
            const HANDLE t = remember_thread(s, tid, h, &full);
            if (t == nullptr) {
                *out = static_cast<DWORD>(-1);  // last error set
                return full ? SafepointResult::TableFull : SafepointResult::Done;
            }
            // Under the lock: the exit hook cannot run between this suspension and its being remembered.
            const DWORD prev = ::SuspendThread(h);
            if (prev != 0u) {
                *out = prev;  // -1 (native error), or already suspended: stopped at a safe point before
                return SafepointResult::Done;
            }
            alignas(16) CONTEXT c{};
            c.ContextFlags = CONTEXT_CONTROL;
            if (::GetThreadContext(t, &c) == FALSE) {
                // GetThreadContext also waits until the thread has stopped; it fails for a thread that ended (which
                // holds nothing). The suspension stands, as natively.
                *out = 0u;
                return SafepointResult::Done;
            }
            StopSample at{};
            if (stopped_at_safepoint(rt, tid, c, at)) {
                *out = 0u;
                return SafepointResult::Done;
            }
            const std::uint64_t now = now_us();
            // (c) counts only a thread inside a listed blocking stub (X12, V3B-27).
            const bool blocking = at.in_syscall && in_blocking_stub(at.rip);
            if (blocking && stable != 0u && at.rip == first_stable.rip && at.rsp == first_stable.rsp) {
                ++stable;
            } else if (blocking) {
                stable = 1u;
                first_stable = at;
                stable_since = now;
            } else {
                stable = 0u;
            }
            if (stable >= kStableSamples && now - stable_since >= kStableSpanUs) {
                note_safepoint_fallback(s, tid, at, false);  // (c)
                *out = 0u;
                return SafepointResult::Done;
            }
            if (now - start >= kSafepointCapMs * 1000u) {
                note_safepoint_fallback(s, tid, at, true);  // (d)
                *out = 0u;
                return SafepointResult::Done;
            }
            in_syscall = blocking;
            (void)::ResumeThread(t);  // count back to zero: this call has not suspended it after all
        }
        // Let the thread run on (out of the host code it was stopped in) before the next look. This thread holds
        // nothing here (every lock was released above; it entered from guest code): marked so (rule (e)), so a
        // thread suspending this one meanwhile stops it here at once.
        const HoldsNothingMark idle;
        if (in_syscall) {
            pause_us(kStableGapUs);
        } else if (attempt % 8u == 7u) {
            (void)::SwitchToThread();
        } else {
            const unsigned spins = 32u << (attempt % 6u);
            for (unsigned i = 0; i < spins; ++i) {
                YieldProcessor();
            }
        }
    }
}

}  // namespace

void resume_guest_threads_at_exit(GuestRuntime& rt) noexcept {
    if (rt.priv == nullptr) {
        return;
    }
    SuspendState& s = susp();
    {
        // First and alone (the host's own end of the guest signals cancellation, then comes here before anything
        // else, guest_process.cpp): SuspendLock is a leaf that no suspended thread holds, and the loop below
        // allocates nothing and takes no other lock.
        SuspendLock lock;
        if (s.exit_resumed) {
            return;  // signalled before: done then
        }
        s.exit_resumed = true;  // from now on no guest thread is suspended (see suspension_after_exit)
        unsigned resumed = 0u;
        for (std::size_t i = 0; i < s.thread_count; ++i) {
            const HANDLE t = s.threads[i].h;
            const DWORD prev = ::ResumeThread(t);
            if (prev != static_cast<DWORD>(-1) && prev > 0u) {
                ++resumed;
                if (prev > 1u) {
                    resume_fully(t);
                }
            }
        }
        s.exit_resumed_threads = resumed;
    }
    // A thread suspending itself releases the lock before ::SuspendThread: one that decided to suspend itself
    // before the flag was set may not have suspended yet. It always does at once (no lock, no wait in between)
    // and takes the lock again once resumed, so it is resumed until it has left (bounded: never expected to be
    // reached).
    const ULONGLONG deadline = ::GetTickCount64() + 2000u;
    for (;;) {
        bool pending = false;
        {
            SuspendLock lock;
            for (std::size_t i = 0; i < s.self_pending_count; ++i) {
                pending = true;
                if (const std::size_t j = find_entry(s.threads, s.thread_count, s.self_pending[i].tid); j != kNoEntry) {
                    resume_fully(s.threads[j].h);
                }
            }
        }
        if (!pending || ::GetTickCount64() >= deadline) {
            break;
        }
        (void)marked_sleep(1u, FALSE);
    }
    // X12 (V3B-28): nothing is logged here - the debug log takes GuestRuntime::mutex, which a resumed thread may
    // still hold or keep busy. The lines are written by write_suspension_debug_log at teardown.
}

void write_suspension_debug_log(GuestRuntime& rt) noexcept {
    unsigned resumed = 0u;
    {
        SuspendLock lock;
        resumed = susp().exit_resumed_threads;
        susp().exit_resumed_threads = 0u;
    }
    if (resumed != 0u) {
        char line[192];
        (void)std::snprintf(line, sizeof(line),
                            "exit: %u guest thread(s) the guest left suspended were resumed; they end at their next "
                            "cancellation point",
                            resumed);
        rt.append_debug_log(line);
    }
    flush_safepoint_notes(rt);
}

DWORD WINAPI p_ResumeThread(HANDLE h) noexcept {
    return if_real<DWORD>("ResumeThread", h, static_cast<DWORD>(-1), [&]() -> DWORD {
        GuestRuntime* const rt = current_runtime();
        const DWORD tid = ::GetThreadId(h);
        bool after_exit = rt != nullptr && rt->exit_requested();
        if (!after_exit) {
            SuspendLock lock{true};
            SuspendState& s = susp();
            const std::size_t ns = tid != 0u ? find_entry(s.not_started, s.not_started_count, tid) : kNoEntry;
            if (s.exit_resumed) {
                after_exit = true;
            } else if (ns != kNoEntry && s.not_started[ns].rec->count > 0u) {
                PzSuspendedStart* const rec = s.not_started[ns].rec;
                const DWORD prev = rec->count--;
                if (rec->count == 0u) {
                    (void)::SetEvent(rec->go);
                }
                return prev;
            } else {
                return ::ResumeThread(h);  // resuming never strands anything (any handle, any thread)
            }
        }
        return suspension_after_exit(false, tid != 0u && tid == ::GetCurrentThreadId());
    });
}

DWORD WINAPI p_SuspendThread(HANDLE h) noexcept {
    return if_real<DWORD>("SuspendThread", h, static_cast<DWORD>(-1), [&]() -> DWORD {
        GuestRuntime* const rt = current_runtime();
        const DWORD tid = ::GetThreadId(h);
        const DWORD tid_error = ::GetLastError();
        const bool self = tid != 0u && tid == ::GetCurrentThreadId();
        bool after_exit = rt != nullptr && rt->exit_requested();
        bool other = false;
        // X12 (V3B-25): a refusal is decided under SuspendLock and recorded after it is released.
        const char* refusal = nullptr;
        if (!after_exit) {
            SuspendLock lock{true};
            SuspendState& s = susp();
            const std::size_t ns = tid != 0u ? find_entry(s.not_started, s.not_started_count, tid) : kNoEntry;
            if (s.exit_resumed) {
                after_exit = true;
            } else if (ns != kNoEntry && s.not_started[ns].rec->count > 0u) {
                PzSuspendedStart* const rec = s.not_started[ns].rec;
                if (rec->count >= MAXIMUM_SUSPEND_COUNT) {
                    set_err(ERROR_SIGNAL_REFUSED);
                    return static_cast<DWORD>(-1);
                }
                return rec->count++;
            } else if (tid == 0u) {
                // Not a thread handle (natively ERROR_INVALID_HANDLE), or a thread handle without
                // THREAD_QUERY_LIMITED_INFORMATION: its thread cannot be identified, so it is never suspended
                // untracked. The latter is refused (recorded below); natively it would be suspended.
                if (tid_error == ERROR_ACCESS_DENIED) {
                    refusal = "a thread handle without THREAD_QUERY_LIMITED_INFORMATION access: the thread cannot be "
                              "identified to be resumed at exit; not suspended";
                }
            } else if (!self) {
                other = true;  // below, without the lock between attempts
            } else {
                bool full = false;
                if (remember_thread(s, tid, h, &full) == nullptr) {
                    if (!full) {
                        return static_cast<DWORD>(-1);  // last error set
                    }
                    refusal = kSuspendTableFull;
                } else if (const std::size_t sp = find_entry(s.self_pending, s.self_pending_count, tid); sp != kNoEntry) {
                    ++s.self_pending[sp].n;
                } else if (s.self_pending_count < s.self_pending.size()) {
                    s.self_pending[s.self_pending_count++] = SelfPendingRecord{tid, 1u};
                } else {
                    refusal = kSuspendTableFull;
                }
            }
        }
        if (tid == 0u && !after_exit) {
            if (refusal != nullptr && rt != nullptr) {
                rt->record_refusal("SuspendThread", refusal);
            }
            set_err(tid_error != ERROR_SUCCESS ? tid_error : ERROR_INVALID_HANDLE);
            return static_cast<DWORD>(-1);
        }
        if (other) {
            if (rt == nullptr) {
                return ::SuspendThread(h);  // not reached: served to guest threads only
            }
            DWORD r = 0u;
            const SafepointResult res = suspend_at_safepoint(*rt, h, tid, &r);
            if (res == SafepointResult::Done) {
                return r;
            }
            if (res == SafepointResult::TableFull) {
                refusal = kSuspendTableFull;
            } else {
                after_exit = true;
            }
        }
        if (refusal != nullptr) {
            if (rt != nullptr) {
                rt->record_refusal("SuspendThread", refusal);
            }
            set_err(ERROR_NOT_ENOUGH_MEMORY);
            return static_cast<DWORD>(-1);
        }
        if (after_exit) {
            return suspension_after_exit(true, self);
        }
        // The calling thread suspends itself, with no lock held; it returns once another thread resumed it (or
        // the exit did).
        const DWORD r = ::SuspendThread(h);
        const DWORD err = ::GetLastError();
        {
            SuspendLock lock{true};
            SuspendState& s = susp();
            if (const std::size_t sp = find_entry(s.self_pending, s.self_pending_count, tid);
                sp != kNoEntry && --s.self_pending[sp].n == 0u) {
                remove_entry(s.self_pending, s.self_pending_count, sp);
            }
        }
        if (rt != nullptr && rt->exit_requested() &&
            rt->exit_owner_tid.load(std::memory_order_acquire) != ::GetCurrentThreadId()) {
            exit_thread_if_cancelled();  // resumed by the exit: natively this thread is dead
        }
        ::SetLastError(err);
        return r;
    });
}
// A sampling profiler's GetThreadContext (V3B-20 / X10): the real context of one of the guest's own threads. A thread
// the guest suspended is stopped where SuspendThread left it (guest code or a blocking wait of the runtime).
BOOL WINAPI p_GetThreadContext(HANDLE h, LPCONTEXT c) noexcept {
    return if_real<BOOL>("GetThreadContext", h, FALSE, [&] { return ::GetThreadContext(h, c); });
}
int WINAPI p_GetThreadPriority(HANDLE h) noexcept {
    return if_real<int>("GetThreadPriority", h, THREAD_PRIORITY_ERROR_RETURN, [&] { return ::GetThreadPriority(h); });
}
BOOL WINAPI p_SetThreadPriority(HANDLE h, int p) noexcept {
    return if_real<BOOL>("SetThreadPriority", h, FALSE, [&] { return ::SetThreadPriority(h, p); });
}
BOOL WINAPI p_GetThreadTimes(HANDLE h, LPFILETIME a, LPFILETIME b, LPFILETIME c, LPFILETIME d) noexcept {
    return if_real<BOOL>("GetThreadTimes", h, FALSE, [&] { return ::GetThreadTimes(h, a, b, c, d); });
}
BOOL WINAPI p_GetThreadGroupAffinity(HANDLE h, PGROUP_AFFINITY a) noexcept {
    return if_real<BOOL>("GetThreadGroupAffinity", h, FALSE, [&] { return ::GetThreadGroupAffinity(h, a); });
}
BOOL WINAPI p_SetThreadGroupAffinity(HANDLE h, const GROUP_AFFINITY* a, PGROUP_AFFINITY prev) noexcept {
    return if_real<BOOL>("SetThreadGroupAffinity", h, FALSE, [&] { return ::SetThreadGroupAffinity(h, a, prev); });
}

DWORD WINAPI p_SignalObjectAndWait(HANDLE sig, HANDLE wait, DWORD ms, BOOL alertable) noexcept {
    const GuestHandleKind ks = admit("SignalObjectAndWait", sig);
    const GuestHandleKind kw = admit("SignalObjectAndWait", wait);
    if (!is_real_guest_handle(ks) || !is_real_guest_handle(kw)) {
        if (ks != GuestHandleKind::Foreign && kw != GuestHandleKind::Foreign) {
            set_err(ERROR_INVALID_HANDLE);
        }
        return WAIT_FAILED;
    }
    // Signal and test atomically, then the remaining wait is a cancellation point.
    const DWORD r = ::SignalObjectAndWait(sig, wait, 0u, alertable);
    if (r != WAIT_TIMEOUT || ms == 0u) {
        return r;
    }
    void* hs[1] = {wait};
    return cancellable_wait(hs, 1u, false, ms, alertable != FALSE);
}

// ---- Process-global state: the guest's own view -------------------------------------------------------------

// The file-API code page is process-wide (SetFileApisToOEM is not served): the guest's view is ANSI.
BOOL WINAPI p_AreFileApisANSI() noexcept {
    return TRUE;
}

UINT WINAPI p_GetConsoleCP() noexcept {
    std::lock_guard lock{w32().m};
    return w32().console_cp;
}

UINT WINAPI p_GetConsoleOutputCP() noexcept {
    std::lock_guard lock{w32().m};
    return w32().console_output_cp;
}

BOOL WINAPI p_GetProcessAffinityMask(HANDLE h, PDWORD_PTR process_mask, PDWORD_PTR system_mask) noexcept {
    const GuestHandleKind k = admit("GetProcessAffinityMask", h);
    if (k != GuestHandleKind::PseudoProcess) {
        if (k != GuestHandleKind::Foreign) {
            set_err(ERROR_INVALID_HANDLE);
        }
        return FALSE;
    }
    if (process_mask == nullptr || system_mask == nullptr) {
        set_err(ERROR_NOACCESS);
        return FALSE;
    }
    std::lock_guard lock{w32().m};
    *process_mask = w32().process_affinity;
    *system_mask = w32().system_affinity;
    return TRUE;
}

BOOL WINAPI p_SetProcessAffinityMask(HANDLE h, DWORD_PTR) noexcept {
    if (admit("SetProcessAffinityMask", h) == GuestHandleKind::Foreign) {
        return FALSE;
    }
    return refuse("SetProcessAffinityMask", "process-wide CPU affinity of the host process");
}

BOOL WINAPI p_Beep(DWORD, DWORD) noexcept {
    return refuse("Beep", "plays a tone on the host's sound device");
}

PVOID WINAPI p_FlsGetValue2(DWORD i) noexcept {
    // FlsGetValue without the last-error side effect, on the guest's own FLS slots.
    GuestRuntime* const rt = current_runtime();
    void* v = nullptr;
    if (rt == nullptr || i >= kMaxFlsSlots || !thread_fls_get(*rt, i, &v)) {
        return nullptr;
    }
    return v;
}

// ---- Messages: system message table, buffers tracked per guest -------------------------------------------------

DWORD WINAPI p_FormatMessageA(DWORD flags, LPCVOID source, DWORD id, DWORD lang, LPSTR buf, DWORD size,
                              va_list* args) noexcept {
    if ((flags & FORMAT_MESSAGE_FROM_HMODULE) != 0u) {
        // A message table of a module: natively the guest's own image by default; not served.
        (void)refuse("FormatMessageA", "message table of a module (FORMAT_MESSAGE_FROM_HMODULE)");
        return 0u;
    }
    const DWORD n = ::FormatMessageA(flags, source, id, lang, buf, size, args);
    if (n != 0u && (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) != 0u && buf != nullptr) {
        void* const p = *reinterpret_cast<void**>(buf);
        std::lock_guard lock{w32().m};
        try {
            w32().fm_buffers.insert(p);
        } catch (...) {
        }
    }
    return n;
}

HLOCAL WINAPI p_LocalFree(HLOCAL p) noexcept {
    if (p == nullptr) {
        return nullptr;
    }
    bool mine = false;
    {
        std::lock_guard lock{w32().m};
        mine = w32().fm_buffers.erase(p) != 0u;
    }
    if (mine) {
        return ::LocalFree(p);
    }
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        rt->record_refusal("LocalFree", "memory that was not allocated for this guest");
    }
    set_err(ERROR_INVALID_HANDLE);
    return p;
}

// ---- Memory: queries and protection changes on guest memory only (V3A-5, V3A-8, V3A-9) ----------------------
// Guest memory is: the calling guest thread's stack, the guest EXE image, the private runtime module images,
// the guest's VirtualAlloc reservations (real host reservations, tracked here from VirtualAlloc until they are
// released, and released at guest teardown) and the segments of the guest heap (from a walk of the guest's NT
// heap). The family behaves natively inside one of them (the images as MEM_IMAGE allocations); free address
// space is answered natively; anything else - host memory, or a range that straddles a region boundary - is
// refused and recorded. Default mode serves none of these functions this way (the Win32 shim serves them).

namespace {

constexpr std::uintptr_t kPage = 4096u;

std::uintptr_t page_down(std::uintptr_t a) noexcept {
    return a & ~(kPage - 1u);
}

// Rounded up to a page; nullopt on overflow.
std::optional<std::uintptr_t> page_up(std::uintptr_t a) noexcept {
    if (a > ~std::uintptr_t{0} - (kPage - 1u)) {
        return std::nullopt;
    }
    return (a + kPage - 1u) & ~(kPage - 1u);
}

// [lo, hi) of the guest heap segment (or large block) holding [a, end).
bool guest_heap_range(std::uintptr_t a, std::uintptr_t end, std::uintptr_t* lo, std::uintptr_t* hi) noexcept {
    PrivateRuntimeState* const st = cur();
    if (st == nullptr || st->heap == nullptr) {
        return false;
    }
    const HANDLE heap = static_cast<HANDLE>(st->heap);
    if (::HeapLock(heap) == FALSE) {
        return false;
    }
    const DWORD saved = ::GetLastError();
    bool found = false;
    PROCESS_HEAP_ENTRY e{};
    while (!found && ::HeapWalk(heap, &e) != FALSE) {
        std::uintptr_t b = 0u;
        std::uintptr_t t = 0u;
        if ((e.wFlags & PROCESS_HEAP_REGION) != 0u) {
            // A segment: its committed and uncommitted pages, from the region's base.
            b = reinterpret_cast<std::uintptr_t>(e.lpData);
            const std::uint64_t n = std::uint64_t{e.Region.dwCommittedSize} + e.Region.dwUnCommittedSize;
            if (n > ~std::uintptr_t{0} - b) {
                continue;
            }
            t = b + static_cast<std::uintptr_t>(n);
        } else if ((e.wFlags & PROCESS_HEAP_ENTRY_BUSY) != 0u && e.cbData != 0u) {
            // A block (segment blocks lie inside their region; a large block is its own allocation).
            b = page_down(reinterpret_cast<std::uintptr_t>(e.lpData));
            const auto data = reinterpret_cast<std::uintptr_t>(e.lpData);
            if (e.cbData > ~std::uintptr_t{0} - data) {
                continue;
            }
            const auto up = page_up(data + e.cbData);
            if (!up.has_value()) {
                continue;
            }
            t = *up;
        } else {
            continue;
        }
        if (a >= b && end <= t) {
            *lo = b;
            *hi = t;
            found = true;
        }
    }
    (void)::HeapUnlock(heap);
    if (!found) {
        // A live block handed to the guest that the walk does not show: in a sanitizer build the host's
        // AddressSanitizer runtime serves HeapAlloc of every heap from its own allocator (measured: a block of a
        // HeapCreate heap is not among the heap's HeapWalk entries), so the guest's blocks lie outside the guest
        // heap's segments. Only the block's own bytes are admitted, never the pages around it (they may hold
        // host data there). The blocks do not overlap: the one with the greatest start not above `a` is the only
        // candidate. HeapSize runs under heap_mutex so the block cannot be freed meanwhile (p_HeapFree drops a
        // block from the set before the heap releases it); the heap's own lock is never held while heap_mutex
        // is taken, so the order cannot invert.
        std::lock_guard lock{st->heap_mutex};
        void* best = nullptr;
        for (void* const p : st->live_blocks) {
            if (reinterpret_cast<std::uintptr_t>(p) <= a &&
                (best == nullptr || reinterpret_cast<std::uintptr_t>(p) > reinterpret_cast<std::uintptr_t>(best))) {
                best = p;
            }
        }
        if (best != nullptr) {
            const SIZE_T n = ::HeapSize(heap, 0, best);
            const auto b = reinterpret_cast<std::uintptr_t>(best);
            if (n != static_cast<SIZE_T>(-1) && n <= ~std::uintptr_t{0} - b && end <= b + n) {
                *lo = b;
                *hi = b + n;
                found = true;
            }
        }
    }
    ::SetLastError(saved);
    return found;
}

// Executable protections (X3): guest memory never becomes executable at run time - dynamic code is not
// supported (ADR-014 enforces W^X on the image; nothing generated at run time is executed). Natively (measured)
// PAGE_EXECUTE, PAGE_EXECUTE_READ and PAGE_EXECUTE_READWRITE succeed on private memory, so the guest gets an
// explicit refusal: recorded (naming the function and the protection) and ERROR_ACCESS_DENIED. Requests that
// are invalid natively keep the native ERROR_INVALID_PARAMETER and are not refusals: two base protections at
// once, and PAGE_EXECUTE_WRITECOPY anywhere but an image mapping (VirtualAlloc never accepts it; VirtualProtect
// only on MEM_IMAGE pages, where the guest is refused like the other executable protections).
enum class ExecProtection : std::uint8_t { None, Invalid, Refused };

ExecProtection classify_exec_protection(DWORD prot, bool image_pages) noexcept {
    constexpr DWORD kExecMask = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((prot & kExecMask) == 0u) {
        return ExecProtection::None;
    }
    const DWORD base = prot & 0xFFu;
    if ((base & (base - 1u)) != 0u) {
        return ExecProtection::Invalid;  // more than one base protection (measured: 87)
    }
    if (base == PAGE_EXECUTE_WRITECOPY && !image_pages) {
        return ExecProtection::Invalid;  // measured: 87 on private memory and for every VirtualAlloc
    }
    return ExecProtection::Refused;
}

const char* exec_protection_name(DWORD prot) noexcept {
    switch (prot & 0xFFu) {
    case PAGE_EXECUTE: return "PAGE_EXECUTE";
    case PAGE_EXECUTE_READ: return "PAGE_EXECUTE_READ";
    case PAGE_EXECUTE_READWRITE: return "PAGE_EXECUTE_READWRITE";
    case PAGE_EXECUTE_WRITECOPY: return "PAGE_EXECUTE_WRITECOPY";
    default: return "PAGE_EXECUTE*";
    }
}

// Records the refusal of an executable protection and fails with ERROR_ACCESS_DENIED.
void refuse_exec_protection(const char* fn, DWORD prot) noexcept {
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        try {
            char hex[16] = {};
            (void)std::snprintf(hex, sizeof(hex), "0x%lX", static_cast<unsigned long>(prot));
            rt->record_refusal(fn, std::string{exec_protection_name(prot)} + " (" + hex +
                                       ") requested: guest memory never becomes executable at run time "
                                       "(dynamic code is not supported)");
        } catch (...) {
        }
    }
    set_err(ERROR_ACCESS_DENIED);
}

// ---- The guest's reservations (V3A-8) ----

// The guest's virtual-memory limit: the address space all its VirtualAlloc reservations hold together may not
// exceed the title-accessible budget of the console the guest runs as - by default the Series S pressure profile's
// (ADR-033: 7,600,000,000 bytes), the budget a guest process is created with (guest_process.cpp) and the
// default-mode shim charges; a console runtime provider sets its profile's budget while it attaches
// (GuestRuntime::guest_virtual_limit, e.g. Series X: 13,500,000,000 bytes), so the limit agrees with the working
// set xmem.dll reports. A reservation is charged
// the address space it really holds (V3A-12), committed or not: its span from its base (aligned to the 64 KiB
// allocation granularity) to its end rounded up to the granularity - the rest of its last granule cannot hold
// another allocation. The charge is estimated before the host call and the tracked amount, from the host's
// answer, is what is added and later given back (it is computed the same way from the same record both times,
// so the total returns to exactly 0 when everything is released). Being counted in whole granules, the limit is
// the budget rounded up to the granularity (115,967 granules, 7,600,013,312 bytes): a reservation of the budget
// itself, page-rounded, is admitted and one more byte is not. Thread stacks and the guest heap are outside this
// limit: each stack reservation is bounded by kernel::kMaxGuestStackReserve (guest_runtime.cpp,
// guest_stack_reserve); the guest heap (one growable NT heap, private_runtime.cpp) grows like a native process
// heap, bounded by the host's commit limit only.
constexpr std::uint64_t kGuestVirtualLimit =
    memory::MemoryBudgetConfig::series_s_pressure_profile().title_accessible_budget.value();
constexpr std::uintptr_t kAllocationGranularity = 0x10000u;

// The guest's limit (kGuestVirtualLimit unless its console runtime provider set one) and that limit in whole granules.
std::uint64_t guest_virtual_limit(const GuestRuntime& rt) noexcept {
    return rt.guest_virtual_limit != 0u ? rt.guest_virtual_limit : kGuestVirtualLimit;
}
std::uint64_t guest_virtual_limit_held(const GuestRuntime& rt) noexcept {
    const std::uint64_t limit = guest_virtual_limit(rt);
    return limit > ~std::uint64_t{0} - (kAllocationGranularity - 1u)
               ? limit
               : (limit + (kAllocationGranularity - 1u)) & ~std::uint64_t{kAllocationGranularity - 1u};
}

// `a` rounded up to the allocation granularity; nullopt on overflow.
std::optional<std::uintptr_t> granule_up(std::uintptr_t a) noexcept {
    if (a > ~std::uintptr_t{0} - (kAllocationGranularity - 1u)) {
        return std::nullopt;
    }
    return (a + kAllocationGranularity - 1u) & ~(kAllocationGranularity - 1u);
}

// The address space a tracked reservation [base, base + size) holds.
std::uint64_t held_bytes(std::uintptr_t base, std::size_t size) noexcept {
    const std::uintptr_t lo = base & ~(kAllocationGranularity - 1u);
    const auto hi = (size > ~std::uintptr_t{0} - base) ? std::optional<std::uintptr_t>{} : granule_up(base + size);
    return hi.has_value() ? *hi - lo : static_cast<std::uint64_t>(size);
}

// The span of user-mode addresses (VirtualAlloc fails natively for a larger size).
std::uintptr_t user_address_span() noexcept {
    static const std::uintptr_t span = [] {
        SYSTEM_INFO si{};
        ::GetSystemInfo(&si);
        return reinterpret_cast<std::uintptr_t>(si.lpMaximumApplicationAddress) -
               reinterpret_cast<std::uintptr_t>(si.lpMinimumApplicationAddress) + 1u;
    }();
    return span;
}

// The address space a reservation of `n` bytes at `a` (0: anywhere) would hold - from its granule-aligned base to
// its page-rounded end rounded up to the granularity - or 0 when the request is invalid natively (zero, larger
// than the user address space, overflowing) and the host call fails it without reserving anything.
std::uint64_t reservation_estimate(std::uintptr_t a, SIZE_T n) noexcept {
    if (n == 0u || n > user_address_span()) {
        return 0u;
    }
    if (a == 0u) {
        const auto end = page_up(n);
        return end.has_value() ? granule_up(*end).value_or(0u) : 0u;
    }
    if (n > ~std::uintptr_t{0} - a) {
        return 0u;
    }
    const auto end = page_up(a + n);
    const auto held_end = end.has_value() ? granule_up(*end) : std::optional<std::uintptr_t>{};
    return held_end.has_value() ? *held_end - (a & ~(kAllocationGranularity - 1u)) : 0u;
}

// The guest reservation holding `a` (w32().vm or w32().m held).
bool reservation_at(std::uintptr_t a, std::uintptr_t* base, std::size_t* size) noexcept {
    const auto& r = w32().vregions;
    auto it = r.upper_bound(a);
    if (it == r.begin()) {
        return false;
    }
    --it;
    if (a - it->first >= it->second) {
        return false;
    }
    if (base != nullptr) {
        *base = it->first;
    }
    if (size != nullptr) {
        *size = it->second;
    }
    return true;
}

// The allocation the host made at `r` (w32().vm held): tracked as the guest's, with the bytes it spans.
bool track_reservation(void* r) noexcept {
    MEMORY_BASIC_INFORMATION q{};
    if (::VirtualQuery(r, &q, sizeof(q)) < sizeof(q) || q.AllocationBase == nullptr) {
        return false;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(q.AllocationBase);
    std::uintptr_t cur = base;
    while (::VirtualQuery(reinterpret_cast<const void*>(cur), &q, sizeof(q)) >= sizeof(q) &&
           reinterpret_cast<std::uintptr_t>(q.AllocationBase) == base && q.State != MEM_FREE && q.RegionSize != 0u) {
        cur = reinterpret_cast<std::uintptr_t>(q.BaseAddress) + q.RegionSize;
    }
    std::lock_guard lock{w32().m};
    try {
        auto [it, fresh] = w32().vregions.try_emplace(base, cur - base);
        if (!fresh) {
            w32().vreserved -= held_bytes(it->first, it->second);  // a stale record of the same base
            it->second = cur - base;
        }
        w32().vreserved += held_bytes(base, cur - base);
    } catch (...) {
        return false;
    }
    return true;
}

// The guest's record of the reservation at `base` once the host has released it (w32().vm held).
void untrack_reservation(std::uintptr_t base) noexcept {
    MEMORY_BASIC_INFORMATION q{};
    if (::VirtualQuery(reinterpret_cast<const void*>(base), &q, sizeof(q)) >= sizeof(q) && q.State != MEM_FREE &&
        reinterpret_cast<std::uintptr_t>(q.AllocationBase) == base) {
        return;  // still reserved
    }
    std::lock_guard lock{w32().m};
    if (const auto it = w32().vregions.find(base); it != w32().vregions.end()) {
        w32().vreserved -= held_bytes(it->first, it->second);
        w32().vregions.erase(it);
    }
}

// ---- The guest's console physical pages (ADR-064, guest_physical_memory.hpp) ----
//
// Adapted from ReVIctory (GPL-3.0-or-later, commit 22c60db, crates/victory-hle/src/modules/xmem.rs): a
// physical page is a 64 KiB slice of a pagefile-backed section, a reservation that takes physical pages is a
// host placeholder, and mapping a page puts a view of its slice in place of that page of the placeholder
// (MapViewOfFile3, MEM_REPLACE_PLACEHOLDER) - so a page mapped at two addresses is one memory. Page numbers
// count 4 KiB frames from 0x100000 (multiples of 16: a title may keep number >> 4 in 21 bits).
// This runtime's own choices: every mapped page is a view of its own (unmapping or replacing a page never
// cuts a view of others; the views' placeholders are not joined again until the reservation is released);
// a section is committed whole when its pages are allocated (SEC_COMMIT: pages the host cannot back fail the
// allocation, not a later write); pages and reservations are charged against the guest's virtual-memory
// limit with its ordinary reservations (both: the pages are the title's memory, the reservations its
// address space), the pages until they are freed. ReVIctory's table of streamed pages (xmem/soft.rs: pages
// mapped on first touch) is a performance path of its own and is not taken.
// The reservations are kept apart from vregions: once cut, the host's allocation bases describe single pages.
// The guest's VirtualFree releases one whole (VirtualFree(base, 0, MEM_RELEASE)) and refuses anything else
// inside; its VirtualQuery describes it as one private reservation; its VirtualAlloc (a commit) and
// VirtualProtect inside are refused.

constexpr std::uintptr_t kPhysPage = guest_physical_memory::kPageSize;
constexpr std::uint64_t kFirstPageNumber = 0x100000u;
constexpr std::uint64_t kPageNumberStep = kPhysPage >> 12u;
constexpr std::uint64_t kPageNumberEnd = std::uint64_t{1} << 25u;  // number >> 4 within 21 bits
constexpr std::size_t kMaxPhysPages = static_cast<std::size_t>((kPageNumberEnd - kFirstPageNumber) / kPageNumberStep);
constexpr ULONG kMemReservePlaceholder = 0x00040000u;
constexpr ULONG kMemReplacePlaceholder = 0x00004000u;
constexpr ULONG kMemPreservePlaceholder = 0x00000002u;

using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

struct PlaceholderApi {
    VirtualAlloc2Fn virtual_alloc2{nullptr};
    MapViewOfFile3Fn map_view3{nullptr};
    UnmapViewOfFile2Fn unmap_view2{nullptr};
};

// The host's placeholder calls (Windows 10 1803 and later), looked up once.
const PlaceholderApi& placeholder_api() noexcept {
    static const PlaceholderApi api = [] {
        PlaceholderApi a{};
        if (const HMODULE kb = ::GetModuleHandleW(L"kernelbase.dll"); kb != nullptr) {
            a.virtual_alloc2 = reinterpret_cast<VirtualAlloc2Fn>(::GetProcAddress(kb, "VirtualAlloc2"));
            a.map_view3 = reinterpret_cast<MapViewOfFile3Fn>(::GetProcAddress(kb, "MapViewOfFile3"));
            a.unmap_view2 = reinterpret_cast<UnmapViewOfFile2Fn>(::GetProcAddress(kb, "UnmapViewOfFile2"));
        }
        if (a.virtual_alloc2 == nullptr || a.map_view3 == nullptr || a.unmap_view2 == nullptr) {
            a = PlaceholderApi{};
        }
        return a;
    }();
    return api;
}

// Whether `want` more bytes fit the guest's virtual-memory limit (w32().vm held); if not, the refusal is
// recorded against `fn` and the error is ERROR_NOT_ENOUGH_MEMORY.
bool charge_admitted(GuestRuntime& rt, std::string_view fn, const char* what, std::uint64_t want) noexcept {
    const std::uint64_t held_limit = guest_virtual_limit_held(rt);
    if (want <= held_limit && w32().vreserved <= held_limit - want) {
        return true;
    }
    try {
        char why[256];
        (void)std::snprintf(why, sizeof(why),
                            "%s of %llu bytes would exceed the guest's virtual-memory limit of %llu bytes (%llu "
                            "reserved; the console's title-accessible budget, ADR-033)",
                            what, static_cast<unsigned long long>(want),
                            static_cast<unsigned long long>(guest_virtual_limit(rt)),
                            static_cast<unsigned long long>(w32().vreserved));
        rt.record_refusal(fn, why);
    } catch (...) {
    }
    set_err(ERROR_NOT_ENOUGH_MEMORY);
    return false;
}

void charge_add(std::uint64_t bytes) noexcept {
    std::lock_guard lock{w32().m};
    w32().vreserved += bytes;
}

void charge_sub(std::uint64_t bytes) noexcept {
    std::lock_guard lock{w32().m};
    w32().vreserved -= bytes;
}

// The reservation of 64 KiB pages holding `a` (w32().vm held).
bool phys_range_at(std::uintptr_t a, std::uintptr_t* base, std::size_t* size) noexcept {
    const auto& r = w32().pranges;
    auto it = r.upper_bound(a);
    if (it == r.begin()) {
        return false;
    }
    --it;
    if (a - it->first >= it->second.size) {
        return false;
    }
    if (base != nullptr) {
        *base = it->first;
    }
    if (size != nullptr) {
        *size = it->second.size;
    }
    return true;
}

// Forgets the views of physical pages at [lo, hi) (w32().vm held; takes cm).
void forget_phys_views(std::uintptr_t lo, std::uintptr_t hi) noexcept {
    Win32State& s = w32();
    std::lock_guard lock{s.cm};
    for (auto it = s.pviews.lower_bound(lo); it != s.pviews.end() && it->first < hi;) {
        const auto [first, last] = s.pview_of.equal_range({it->second.section, it->second.index});
        for (auto v = first; v != last; ++v) {
            if (v->second == it->first) {
                s.pview_of.erase(v);
                break;
            }
        }
        it = s.pviews.erase(it);
    }
}

// Remembers the view of page `index` of section `section` at `a` (w32().vm held; takes cm). False: out of memory,
// nothing remembered.
bool remember_phys_view(std::uintptr_t a, std::uint64_t section, std::uint64_t index) noexcept {
    Win32State& s = w32();
    std::lock_guard lock{s.cm};
    try {
        const auto v = s.pview_of.emplace(std::pair{section, index}, a);
        try {
            s.pviews.insert_or_assign(a, Win32State::PhysPage{section, index});
        } catch (...) {
            s.pview_of.erase(v);
            throw;
        }
    } catch (...) {
        return false;
    }
    return true;
}

// The page at `a` of a reservation back to a placeholder, if a view is mapped there (w32().vm held).
bool unmap_phys_page(std::uintptr_t a) noexcept {
    MEMORY_BASIC_INFORMATION q{};
    if (::VirtualQuery(reinterpret_cast<const void*>(a), &q, sizeof(q)) < sizeof(q)) {
        return false;
    }
    if (q.Type != MEM_MAPPED) {
        return true;
    }
    if (placeholder_api().unmap_view2(::GetCurrentProcess(), reinterpret_cast<void*>(a), kMemPreservePlaceholder) ==
        FALSE) {
        return false;
    }
    forget_phys_views(a, a + kPhysPage);
    return true;
}

// A view of page `index` of section `id` (handle `section`) at `a`, in place of what is mapped there (w32().vm
// held): the page's placeholder is cut out of the one it lies in first.
bool map_phys_page(std::uintptr_t a, std::uint64_t id, HANDLE section, std::uint64_t index, DWORD protect) noexcept {
    if (!unmap_phys_page(a)) {
        return false;
    }
    MEMORY_BASIC_INFORMATION q{};
    if (::VirtualQuery(reinterpret_cast<const void*>(a), &q, sizeof(q)) < sizeof(q) || q.State != MEM_RESERVE) {
        set_err(ERROR_INVALID_ADDRESS);
        return false;
    }
    if (reinterpret_cast<std::uintptr_t>(q.AllocationBase) != a || q.RegionSize != kPhysPage) {
        if (::VirtualFree(reinterpret_cast<void*>(a), kPhysPage, MEM_RELEASE | kMemPreservePlaceholder) == FALSE) {
            return false;
        }
    }
    void* const v = placeholder_api().map_view3(section, ::GetCurrentProcess(), reinterpret_cast<void*>(a),
                                                index * kPhysPage, kPhysPage, kMemReplacePlaceholder, protect, nullptr,
                                                0u);
    if (v != reinterpret_cast<void*>(a)) {
        return false;
    }
    if (!remember_phys_view(a, id, index)) {
        (void)placeholder_api().unmap_view2(::GetCurrentProcess(), v, kMemPreservePlaceholder);
        ::SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    return true;
}

// Gives the host everything of the reservation [base, base + size): its views and its placeholders.
void release_phys_range(std::uintptr_t base, std::size_t size) noexcept {
    const std::uintptr_t end = base + size;
    forget_phys_views(base, end);
    std::uintptr_t cur = base;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION q{};
        if (::VirtualQuery(reinterpret_cast<const void*>(cur), &q, sizeof(q)) < sizeof(q) || q.RegionSize == 0u) {
            break;
        }
        const std::uintptr_t next = reinterpret_cast<std::uintptr_t>(q.BaseAddress) + q.RegionSize;
        if (q.State != MEM_FREE) {
            if (q.Type == MEM_MAPPED) {
                (void)placeholder_api().unmap_view2(::GetCurrentProcess(), q.AllocationBase, 0u);
            } else {
                (void)::VirtualFree(q.AllocationBase, 0, MEM_RELEASE);
            }
        }
        if (next <= cur) {
            break;
        }
        cur = next;
    }
}

// The guest's VirtualQuery inside the reservation [base, base + size): the host's answer as one private
// reservation of the guest's (its base and protection), the host's pieces of one state and protection joined.
SIZE_T query_phys_range(LPCVOID p, PMEMORY_BASIC_INFORMATION info, SIZE_T len, std::uintptr_t base, std::size_t size,
                        DWORD protect) noexcept {
    const SIZE_T r = ::VirtualQuery(p, info, len);
    if (r < sizeof(MEMORY_BASIC_INFORMATION) || info == nullptr) {
        return r;
    }
    const std::uintptr_t end = base + size;
    std::uintptr_t cur = reinterpret_cast<std::uintptr_t>(info->BaseAddress) + info->RegionSize;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION q{};
        if (::VirtualQuery(reinterpret_cast<const void*>(cur), &q, sizeof(q)) < sizeof(q) || q.RegionSize == 0u ||
            q.State != info->State || q.Protect != info->Protect) {
            break;
        }
        info->RegionSize += q.RegionSize;
        cur += q.RegionSize;
    }
    if (cur > end) {
        info->RegionSize -= cur - end;
    }
    info->AllocationBase = reinterpret_cast<PVOID>(base);
    info->AllocationProtect = protect;
    info->Type = MEM_PRIVATE;
    return r;
}

// ---- The guest memory observer (guest_memory_observation.hpp) ----
// Called only with no lock of this file held: the observer may call the services below from a notification.

GuestMemoryObserver* memory_observer() noexcept {
    return w32().observer.load(std::memory_order_acquire);
}

// The memory a guest VirtualFree(a, n, type) takes away, if it succeeds (w32().vm held): a whole reservation of
// 64 KiB pages (only VirtualFree(base, 0, MEM_RELEASE) releases one), a whole guest reservation, or the pages
// a decommit names (n == 0: from a to the end of the reservation). Nothing (*lo == *hi) for anything else.
void freed_range(std::uintptr_t a, SIZE_T n, DWORD type, std::uintptr_t* lo, std::uintptr_t* hi) noexcept {
    *lo = 0u;
    *hi = 0u;
    std::uintptr_t base = 0u;
    std::size_t size = 0u;
    if (phys_range_at(a, &base, &size)) {
        if (type == MEM_RELEASE && n == 0u && a == base) {
            *lo = base;
            *hi = base + size;
        }
        return;
    }
    if (!reservation_at(a, &base, &size)) {
        return;
    }
    const std::uintptr_t end = base + size;
    if (type == MEM_RELEASE) {
        if (n == 0u && a == base) {
            *lo = base;
            *hi = end;
        }
        return;
    }
    if (type != MEM_DECOMMIT) {
        return;
    }
    *lo = page_down(a);
    *hi = (n == 0u || n >= end - a) ? end : page_up(a + n).value_or(end);
}

// ---- Claimed pages (Win32State::claims) ----
// Helpers marked "(cm held)" are called with w32().cm held and touch no guest memory.

bool any_claims() noexcept {
    return w32().claim_runs.load(std::memory_order_acquire) != 0u;
}

void claims_changed() noexcept {  // (cm held)
    w32().claim_runs.store(w32().claims.size(), std::memory_order_release);
}

// The claim run holding `a`, or claims.end() (cm held).
std::map<std::uintptr_t, Win32State::ClaimRun>::iterator claim_at(std::uintptr_t a) noexcept {
    auto& c = w32().claims;
    auto it = c.upper_bound(a);
    if (it == c.begin()) {
        return c.end();
    }
    --it;
    return (a < it->second.end) ? it : c.end();
}

// Does a claim overlap [lo, hi) (cm held)?
bool claims_overlap(std::uintptr_t lo, std::uintptr_t hi) noexcept {
    if (lo >= hi) {
        return false;
    }
    const auto& c = w32().claims;
    auto it = c.upper_bound(lo);
    if (it != c.begin() && std::prev(it)->second.end > lo) {
        return true;
    }
    return it != c.end() && it->first < hi;
}

// A run boundary at `a`: a run holding `a` is cut there (cm held). Throws std::bad_alloc.
void claim_split(std::uintptr_t a) {
    auto& c = w32().claims;
    const auto it = claim_at(a);
    if (it == c.end() || it->first == a) {
        return;
    }
    c.emplace_hint(std::next(it), a, Win32State::ClaimRun{it->second.end, it->second.protect});
    it->second.end = a;
}

// The host protection of [lo, hi) set to `protect`, one host region at a time (the pages of a reservation of
// 64 KiB pages are views of their own: one call cannot span them).
void set_host_protection(std::uintptr_t lo, std::uintptr_t hi, DWORD protect) noexcept {
    for (std::uintptr_t cur = lo; cur < hi;) {
        MEMORY_BASIC_INFORMATION q{};
        if (::VirtualQuery(reinterpret_cast<const void*>(cur), &q, sizeof(q)) < sizeof(q) || q.RegionSize == 0u) {
            return;
        }
        const std::uintptr_t stop = std::min(hi, reinterpret_cast<std::uintptr_t>(q.BaseAddress) + q.RegionSize);
        DWORD old = 0u;
        (void)::VirtualProtect(reinterpret_cast<void*>(cur), stop - cur, protect, &old);
        cur = stop;
    }
}

// Ends the claims over [lo, hi) (cm held); `restore`: their host protection becomes the one the title sees again
// (otherwise the memory is gone or the host protection already is the title's). False (nothing changed) only
// when a run that spans [lo, hi) cannot be cut (out of memory).
bool drop_claims(std::uintptr_t lo, std::uintptr_t hi, bool restore) noexcept {
    auto& c = w32().claims;
    if (!claims_overlap(lo, hi)) {
        return true;
    }
    try {
        claim_split(lo);
        claim_split(hi);
    } catch (...) {
        return false;
    }
    auto it = c.lower_bound(lo);
    while (it != c.end() && it->first < hi) {
        if (restore) {
            set_host_protection(it->first, it->second.end, it->second.protect);
        }
        it = c.erase(it);
    }
    claims_changed();
    return true;
}

// The claims over [lo, hi) end without a protection change: the memory is gone or replaced (takes cm).
void end_claims(std::uintptr_t lo, std::uintptr_t hi) noexcept {
    if (lo >= hi || !any_claims()) {
        return;
    }
    std::lock_guard lock{w32().cm};
    if (!drop_claims(lo, hi, false)) {
        // Out of memory cutting a run: the runs touching the range end whole (the memory is gone or replaced).
        auto& c = w32().claims;
        auto it = c.upper_bound(lo);
        if (it != c.begin() && std::prev(it)->second.end > lo) {
            --it;
        }
        while (it != c.end() && it->first < hi) {
            it = c.erase(it);
        }
        claims_changed();
    }
}

// The protection the title sees on the page at `a` whose host protection is `host` (cm held).
DWORD title_protection(std::uintptr_t a, DWORD host) noexcept {
    const auto it = claim_at(a);
    return it != w32().claims.end() ? it->second.protect : host;
}

// The guest's VirtualQuery answer for `a` with the claimed pages showing the title's protection: the run from the
// page of `a` of one state and one protection as the title sees it, up to `end` (the end of the guest
// reservation), across host regions of the same allocation (`same_allocation`) or of any allocation (a
// reservation of 64 KiB pages, whose pages are views of their own). False: no claim changes the host's answer.
// (w32().vm held; takes cm.)
bool claimed_view(std::uintptr_t a, std::uintptr_t end, bool same_allocation, MEMORY_BASIC_INFORMATION* out) noexcept {
    const std::uintptr_t first = page_down(a);
    MEMORY_BASIC_INFORMATION q{};
    if (::VirtualQuery(reinterpret_cast<const void*>(first), &q, sizeof(q)) < sizeof(q) || q.State != MEM_COMMIT) {
        return false;  // claims are committed pages only
    }
    std::lock_guard lock{w32().cm};
    const auto& c = w32().claims;
    if (!claims_overlap(first, end)) {
        return false;
    }
    *out = q;
    out->BaseAddress = reinterpret_cast<PVOID>(first);
    const DWORD want = title_protection(first, q.Protect);
    std::uintptr_t cur = first;
    bool differs = false;
    while (!differs) {
        const std::uintptr_t region_end = std::min(end, reinterpret_cast<std::uintptr_t>(q.BaseAddress) + q.RegionSize);
        while (cur < region_end) {
            auto it = c.upper_bound(cur);
            if (it != c.begin() && std::prev(it)->second.end > cur) {  // a claimed run
                const auto run = std::prev(it);
                if (run->second.protect != want) {
                    differs = true;
                    break;
                }
                cur = std::min(region_end, run->second.end);
                continue;
            }
            if (q.Protect != want) {  // unclaimed pages up to the next run
                differs = true;
                break;
            }
            cur = (it != c.end()) ? std::min(region_end, it->first) : region_end;
        }
        if (differs || cur >= end) {
            break;
        }
        MEMORY_BASIC_INFORMATION next{};
        if (::VirtualQuery(reinterpret_cast<const void*>(cur), &next, sizeof(next)) < sizeof(next) ||
            next.RegionSize == 0u || next.State != MEM_COMMIT ||
            (same_allocation && next.AllocationBase != out->AllocationBase)) {
            break;
        }
        q = next;
    }
    out->RegionSize = cur - first;
    out->Protect = want;
    return true;
}

// The outcome of a guest VirtualProtect over claimed pages (protect_claimed).
struct ClaimedProtect {
    BOOL ok{FALSE};
    DWORD error{0u};
    bool write_old{false};
    DWORD old{0u};
    std::uintptr_t lo{0u};
    std::uintptr_t hi{0u};
};

// The guest's VirtualProtect(a, n, prot, old) inside the guest reservation ending at `end` when claimed pages lie
// in it (w32().vm held; takes cm): native checks and results, the claimed pages' remembered protection changed
// (their host protection is left as the observer set it), the other pages' host protection changed. False: no
// claimed page lies in the range (the caller makes the host call).
bool protect_claimed(std::uintptr_t a, SIZE_T n, DWORD prot, bool has_old, std::uintptr_t end,
                     ClaimedProtect* out) noexcept {
    const SIZE_T span = (n == 0u) ? 1u : n;
    if (span > ~std::uintptr_t{0} - a) {
        return false;
    }
    const std::uintptr_t first = page_down(a);
    const std::uintptr_t last = std::min(end, page_up(a + span).value_or(end));
    std::lock_guard lock{w32().cm};
    if (!claims_overlap(first, last)) {
        return false;
    }
    if (const DWORD b = prot & 0xFFu; n == 0u || b == 0u || (b & (b - 1u)) != 0u || b == PAGE_WRITECOPY) {
        out->error = ERROR_INVALID_PARAMETER;  // as natively on private memory: nothing changes
        out->write_old = n != 0u;
        out->old = PAGE_NOACCESS;
        return true;
    }
    // Natively: every page committed, one allocation (else ERROR_INVALID_ADDRESS, nothing changes).
    MEMORY_BASIC_INFORMATION q{};
    DWORD first_host = 0u;
    PVOID allocation = nullptr;
    for (std::uintptr_t cur = first; cur < last;) {
        if (::VirtualQuery(reinterpret_cast<const void*>(cur), &q, sizeof(q)) < sizeof(q) || q.RegionSize == 0u ||
            q.State != MEM_COMMIT || (cur != first && q.AllocationBase != allocation)) {
            out->error = ERROR_INVALID_ADDRESS;
            out->write_old = true;
            out->old = PAGE_NOACCESS;
            return true;
        }
        if (cur == first) {
            first_host = q.Protect;
            allocation = q.AllocationBase;
        }
        cur = reinterpret_cast<std::uintptr_t>(q.BaseAddress) + q.RegionSize;
    }
    if (!has_old) {
        out->error = ERROR_NOACCESS;  // as natively: no place for the old protection
        return true;
    }
    out->old = title_protection(first, first_host);
    out->write_old = true;
    try {
        claim_split(first);
        claim_split(last);
    } catch (...) {
        out->error = ERROR_NOT_ENOUGH_MEMORY;
        return true;
    }
    auto& c = w32().claims;
    for (std::uintptr_t cur = first; cur < last;) {
        if (const auto run = claim_at(cur); run != c.end()) {
            run->second.protect = prot;
            cur = run->second.end;
            continue;
        }
        const auto next = c.lower_bound(cur);
        const std::uintptr_t stop = (next != c.end()) ? std::min(last, next->first) : last;
        DWORD scratch = 0u;
        if (::VirtualProtect(reinterpret_cast<void*>(cur), stop - cur, prot, &scratch) == FALSE) {
            out->error = ::GetLastError();  // the pages before keep the change (not seen in practice)
            return true;
        }
        cur = stop;
    }
    out->ok = TRUE;
    out->lo = first;
    out->hi = last;
    return true;
}

void* pm_reserve(void* at, std::size_t size, std::uint32_t protect) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_err(ERROR_ACCESS_DENIED);
        return nullptr;
    }
    const auto a = reinterpret_cast<std::uintptr_t>(at);
    const auto rounded = granule_up(size);
    if (a == 0u || (a & (kPhysPage - 1u)) != 0u || size == 0u || !rounded.has_value() || *rounded > ~a ||
        (protect != PAGE_READWRITE && protect != PAGE_READONLY)) {
        set_err(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const PlaceholderApi& api = placeholder_api();
    if (api.virtual_alloc2 == nullptr) {
        set_err(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    Win32State& s = w32();
    std::lock_guard vlock{s.vm};
    const std::uint64_t want = held_bytes(a, *rounded);
    if (!charge_admitted(*rt, "XMemVirtualAlloc", "reservation of 64 KiB pages", want)) {
        return nullptr;
    }
    void* const r = api.virtual_alloc2(::GetCurrentProcess(), at, *rounded, MEM_RESERVE | kMemReservePlaceholder,
                                       PAGE_NOACCESS, nullptr, 0u);
    if (r == nullptr) {
        set_err(::GetLastError());  // the host's (ERROR_INVALID_ADDRESS: the range is not free)
        return nullptr;
    }
    try {
        s.pranges.emplace(a, Win32State::PhysRange{*rounded, protect});
    } catch (...) {
        (void)::VirtualFree(r, 0, MEM_RELEASE);
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    charge_add(want);
    return r;
}

bool pm_allocate(std::size_t n, std::uint64_t* numbers) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_err(ERROR_ACCESS_DENIED);
        return false;
    }
    if (n == 0u || n > kMaxPhysPages || numbers == nullptr) {
        set_err(ERROR_INVALID_PARAMETER);
        return false;
    }
    const std::uint64_t bytes = std::uint64_t{n} * kPhysPage;
    Win32State& s = w32();
    std::lock_guard vlock{s.vm};
    if (s.ppages.size() > kMaxPhysPages - n) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);  // the page numbers a title can keep are all in use
        return false;
    }
    if (!charge_admitted(*rt, "XMemAllocatePhysicalPages", "allocation of physical pages", bytes)) {
        return false;
    }
    const HANDLE h = ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
                                          static_cast<DWORD>(bytes >> 32u), static_cast<DWORD>(bytes), nullptr);
    if (h == nullptr) {
        set_err(::GetLastError());  // the host's (e.g. ERROR_COMMITMENT_LIMIT)
        return false;
    }
    const std::uint64_t id = s.next_section++;
    std::size_t done = 0u;
    try {
        s.psections.emplace(id, Win32State::PhysSection{h, n, n});
        for (; done < n; ++done) {
            std::uint64_t number = s.next_page;
            for (;;) {
                if (number < kFirstPageNumber || number >= kPageNumberEnd) {
                    number = kFirstPageNumber;
                }
                if (!s.ppages.contains(number)) {
                    break;
                }
                number += kPageNumberStep;
            }
            s.ppages.emplace(number, Win32State::PhysPage{id, done});
            numbers[done] = number;
            s.next_page = number + kPageNumberStep;
        }
    } catch (...) {
        for (std::size_t i = 0; i < done; ++i) {
            s.ppages.erase(numbers[i]);
        }
        s.psections.erase(id);
        (void)::CloseHandle(h);
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    charge_add(bytes);
    return true;
}

bool pm_free(std::size_t n, const std::uint64_t* numbers) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_err(ERROR_ACCESS_DENIED);
        return false;
    }
    if (n == 0u) {
        return true;
    }
    if (numbers == nullptr || n > kMaxPhysPages) {
        set_err(ERROR_INVALID_PARAMETER);
        return false;
    }
    Win32State& s = w32();
    std::lock_guard vlock{s.vm};
    try {
        std::vector<std::uint64_t> sorted(numbers, numbers + n);
        std::sort(sorted.begin(), sorted.end());
        if (std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end()) {
            set_err(ERROR_INVALID_PARAMETER);  // a page twice
            return false;
        }
    } catch (...) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (!s.ppages.contains(numbers[i])) {
            set_err(ERROR_INVALID_PARAMETER);  // not a page of this guest's
            return false;
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        const auto it = s.ppages.find(numbers[i]);
        if (const auto sec = s.psections.find(it->second.section); sec != s.psections.end() && --sec->second.live == 0u) {
            // The views still mapped keep the section's memory until they are unmapped.
            (void)::CloseHandle(sec->second.handle);
            s.psections.erase(sec);
        }
        s.ppages.erase(it);
    }
    charge_sub(std::uint64_t{n} * kPhysPage);
    return true;
}

bool pm_map_locked(std::uintptr_t at, std::size_t n, const std::uint64_t* numbers) noexcept;
bool pm_map_scatter_locked(const std::uintptr_t* at, std::size_t n, const std::uint64_t* numbers) noexcept;

bool pm_map(std::uintptr_t at, std::size_t n, const std::uint64_t* numbers) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_err(ERROR_ACCESS_DENIED);
        return false;
    }
    if (n == 0u) {
        return true;
    }
    if ((at & (kPhysPage - 1u)) != 0u || n > kMaxPhysPages) {
        set_err(ERROR_INVALID_PARAMETER);
        return false;
    }
    const std::uintptr_t len = n * kPhysPage;
    if (placeholder_api().map_view3 == nullptr) {
        set_err(ERROR_NOT_SUPPORTED);
        return false;
    }
    GuestMemoryObserver* const obs = memory_observer();
    if (obs != nullptr && len <= ~at) {
        obs->memory_released(at, len);  // what is mapped there now is replaced or unmapped (before any lock)
    }
    const bool ok = pm_map_locked(at, n, numbers);
    if (ok && obs != nullptr && numbers != nullptr) {
        obs->memory_mapped(at, len);
    }
    return ok;
}

bool pm_map_locked(std::uintptr_t at, std::size_t n, const std::uint64_t* numbers) noexcept {
    const std::uintptr_t len = n * kPhysPage;
    Win32State& s = w32();
    std::lock_guard vlock{s.vm};
    std::uintptr_t base = 0u;
    std::size_t size = 0u;
    if (!phys_range_at(at, &base, &size) || len > base + size - at) {
        set_err(ERROR_INVALID_ADDRESS);  // not inside one reservation of 64 KiB pages
        return false;
    }
    const DWORD protect = s.pranges.find(base)->second.protect;
    if (numbers != nullptr) {
        for (std::size_t k = 0; k < n; ++k) {
            if (!s.ppages.contains(numbers[k])) {
                set_err(ERROR_INVALID_PARAMETER);  // not a page of this guest's
                return false;
            }
        }
    }
    // Every argument is checked; a host failure from here leaves the pages before it changed.
    end_claims(at, at + len);  // what is mapped there is replaced or unmapped: its claims end
    for (std::size_t k = 0; k < n; ++k) {
        const std::uintptr_t a = at + k * kPhysPage;
        bool ok = false;
        if (numbers == nullptr) {
            ok = unmap_phys_page(a);
        } else {
            const Win32State::PhysPage page = s.ppages.find(numbers[k])->second;
            ok = map_phys_page(a, page.section, s.psections.find(page.section)->second.handle, page.index, protect);
        }
        if (!ok) {
            set_err(::GetLastError());  // the host's
            return false;
        }
    }
    return true;
}

// xmem.rs XMemMapPhysicalPagesScatter: one page at each address (page 0, or no pages: unmap).
bool pm_map_scatter(const std::uintptr_t* at, std::size_t n, const std::uint64_t* numbers) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_err(ERROR_ACCESS_DENIED);
        return false;
    }
    if (n == 0u) {
        return true;
    }
    if (at == nullptr || n > kMaxPhysPages) {
        set_err(ERROR_INVALID_PARAMETER);
        return false;
    }
    if (placeholder_api().map_view3 == nullptr) {
        set_err(ERROR_NOT_SUPPORTED);
        return false;
    }
    const auto page_of = [&](std::size_t i) noexcept { return numbers != nullptr ? numbers[i] : std::uint64_t{0}; };
    GuestMemoryObserver* const obs = memory_observer();
    if (obs != nullptr) {
        for (std::size_t i = 0; i < n; ++i) {
            if ((at[i] & (kPhysPage - 1u)) == 0u && at[i] <= ~std::uintptr_t{0} - kPhysPage) {
                obs->memory_released(at[i], kPhysPage);  // replaced or unmapped (before any lock)
            }
        }
    }
    const bool ok = pm_map_scatter_locked(at, n, numbers);
    if (ok && obs != nullptr) {
        for (std::size_t i = 0; i < n; ++i) {
            if (page_of(i) != 0u) {
                obs->memory_mapped(at[i], kPhysPage);
            }
        }
    }
    return ok;
}

bool pm_map_scatter_locked(const std::uintptr_t* at, std::size_t n, const std::uint64_t* numbers) noexcept {
    Win32State& s = w32();
    std::lock_guard vlock{s.vm};
    const auto page_of = [&](std::size_t i) noexcept { return numbers != nullptr ? numbers[i] : std::uint64_t{0}; };
    for (std::size_t i = 0; i < n; ++i) {
        if ((at[i] & (kPhysPage - 1u)) != 0u) {
            set_err(ERROR_INVALID_PARAMETER);
            return false;
        }
        if (!phys_range_at(at[i], nullptr, nullptr)) {
            set_err(ERROR_INVALID_ADDRESS);  // not inside a reservation of 64 KiB pages
            return false;
        }
        if (page_of(i) != 0u && !s.ppages.contains(page_of(i))) {
            set_err(ERROR_INVALID_PARAMETER);  // not a page of this guest's
            return false;
        }
    }
    // Every argument is checked; a host failure from here leaves the addresses before it changed.
    for (std::size_t i = 0; i < n; ++i) {
        end_claims(at[i], at[i] + kPhysPage);  // what is mapped there is replaced or unmapped: its claims end
        bool ok = false;
        if (page_of(i) == 0u) {
            ok = unmap_phys_page(at[i]);
        } else {
            std::uintptr_t base = 0u;
            (void)phys_range_at(at[i], &base, nullptr);
            const Win32State::PhysPage page = s.ppages.find(page_of(i))->second;
            ok = map_phys_page(at[i], page.section, s.psections.find(page.section)->second.handle, page.index,
                               s.pranges.find(base)->second.protect);
        }
        if (!ok) {
            set_err(::GetLastError());  // the host's
            return false;
        }
    }
    return true;
}

// VirtualAlloc's own validation of the type of a request that reserves nothing (measured: anything else fails
// with ERROR_INVALID_PARAMETER before the address is looked at).
bool commit_type_valid(DWORD type) noexcept {
    const DWORD t = type & ~static_cast<DWORD>(MEM_TOP_DOWN);
    return t == MEM_COMMIT || t == MEM_RESET || t == MEM_RESET_UNDO;
}

// The calling guest thread's stack (V3A-14, ruling a). Guest execution starts at the point its innermost anchor
// captured (GuestThreadManager::current_thread_guest_stack_top: the ADR-055 exit anchor taken just before the entry
// point is called, or a guest-callback anchor); every frame at or above it - the page holding it included - is
// the host's, and the exception dispatcher walks the guest's frames up to them to reach the host's guard. None: the
// page range [first, last) is not wholly on the calling guest thread's stack (another thread's stack is not).
enum class StackPart : std::uint8_t { None, Guest, Host };

StackPart stack_part(std::uintptr_t first, std::uintptr_t last) noexcept {
    ULONG_PTR lo = 0;
    ULONG_PTR hi = 0;
    if (!kernel::GuestThreadManager::current_thread_has_exit_anchor()) {
        return StackPart::None;
    }
    ::GetCurrentThreadStackLimits(&lo, &hi);
    if (hi <= lo || first < lo || last > hi || first >= last) {
        return StackPart::None;
    }
    const std::uintptr_t guest_top = page_down(kernel::GuestThreadManager::current_thread_guest_stack_top());
    return (guest_top != 0u && last <= guest_top) ? StackPart::Guest : StackPart::Host;
}

constexpr const char* kHostStackFrames =
    "pages of the guest thread's stack that hold the host's entry frames (at or above the point where guest "
    "execution starts; the exception dispatcher walks the guest's frames up to them to reach the host's guard)";

// Natively a VirtualProtect that fails on free memory still writes PAGE_NOACCESS to the old protection (measured);
// a bad pointer is ignored here.
void write_old_protect(PDWORD old, DWORD v) noexcept {
    if (old == nullptr) {
        return;
    }
    __try {
        *old = v;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// ---- The guest's images (V3A-8, V3A-9) ----
// The project loader maps an image as one section view per region (headers, then each PE section), so the host
// describes every view as its own MEM_MAPPED allocation. The guest is answered as natively: one MEM_IMAGE
// allocation from the image base, AllocationProtect PAGE_EXECUTE_WRITECOPY, each region the run of pages with
// the same state and protection (the protections are the views' real ones, so changes the guest made show).

struct GuestImage {
    std::uintptr_t base{0};
    std::uintptr_t end{0};
    exec::ModuleHandle handle{};
};

// The guest EXE or private runtime module image holding `a`.
bool guest_image_at(GuestRuntime& rt, std::uintptr_t a, GuestImage* img) noexcept {
    if (rt.image_base != 0u && a >= rt.image_base && a - rt.image_base < rt.image_size) {
        img->base = rt.image_base;
        img->end = rt.image_base + static_cast<std::uintptr_t>(rt.image_size);
        img->handle = rt.exe_module;
        return true;
    }
    if (const PrivateModule* m = private_module_for(rt, reinterpret_cast<const void*>(a));
        m != nullptr && a >= m->base && a - m->base < m->size) {
        img->base = m->base;
        img->end = m->base + static_cast<std::uintptr_t>(m->size);
        img->handle = m->handle;
        return true;
    }
    return false;
}

SIZE_T query_image(const GuestImage& img, LPCVOID p, PMEMORY_BASIC_INFORMATION info, SIZE_T len) noexcept {
    const SIZE_T r = ::VirtualQuery(p, info, len);  // the native validation of the buffer and its length
    if (r < sizeof(MEMORY_BASIC_INFORMATION)) {
        return r;
    }
    const std::uintptr_t first = page_down(reinterpret_cast<std::uintptr_t>(p));
    MEMORY_BASIC_INFORMATION q{};
    if (::VirtualQuery(reinterpret_cast<const void*>(first), &q, sizeof(q)) < sizeof(q)) {
        return r;
    }
    const DWORD state = q.State;
    const DWORD prot = q.Protect;
    std::uintptr_t cur = first;
    while (cur < img.end && ::VirtualQuery(reinterpret_cast<const void*>(cur), &q, sizeof(q)) >= sizeof(q) &&
           q.State == state && q.Protect == prot && q.RegionSize != 0u) {
        cur = reinterpret_cast<std::uintptr_t>(q.BaseAddress) + q.RegionSize;
    }
    info->BaseAddress = reinterpret_cast<PVOID>(first);
    info->AllocationBase = reinterpret_cast<PVOID>(img.base);
    info->AllocationProtect = PAGE_EXECUTE_WRITECOPY;
    info->RegionSize = std::min(cur, img.end) - first;
    info->State = state;
    info->Protect = prot;
    info->Type = MEM_IMAGE;
    return r;
}

// Bytes of the page range [first, last) that lie in an executable section of the image; false when the loader
// does not know the module.
bool image_exec_bytes(GuestRuntime& rt, const GuestImage& img, std::uintptr_t first, std::uintptr_t last,
                      std::uint64_t* bytes) noexcept {
    if (rt.loader == nullptr) {
        return false;
    }
    try {
        const auto info = rt.loader->query_module(img.handle);
        if (!info.has_value()) {
            return false;
        }
        std::uint64_t n = 0u;
        for (const exec::LoadedSectionInfo& s : info->sections) {
            if (s.access != platform::vm::PageAccess::ExecuteRead &&
                s.access != platform::vm::PageAccess::ExecuteReadWrite) {
                continue;
            }
            const auto lo = static_cast<std::uintptr_t>(s.host_base.value());
            const auto hi = page_up(lo + static_cast<std::uintptr_t>(s.mapped_size.value())).value_or(lo);
            const std::uintptr_t b = std::max(lo, first);
            const std::uintptr_t e = std::min(hi, last);
            if (b < e) {
                n += e - b;
            }
        }
        *bytes = n;
        return true;
    } catch (...) {
        return false;
    }
}

// ---- Unwind data of the guest's images (V3A-14) ----
// Guest faults are contained by frame-based guards (exec/seh_guard.cpp, kernel/guest_thread.cpp): the exception
// dispatcher must read the guest's unwind data to walk the guest's frames up to the host's. A page of an image that
// holds unwind data therefore never loses read access (PAGE_NOACCESS, the PAGE_GUARD modifier); measured: a
// PAGE_EXECUTE page of a host view stays readable, so PAGE_EXECUTE does not count as taking read access. The pages
// are those of the image's exception directory (.pdata) and of every UNWIND_INFO an entry references (chained
// RUNTIME_FUNCTIONs and chained unwind info followed, the exception handler's RVA and the handler data after it:
// a scope table's count and entries when the data reads as one inside the image, its first 4 bytes otherwise).
// They are computed once per image, at the first protection change on it - before any change through this runtime,
// and the headers, directory and unwind data lie in read-only views that only this runtime could make writable -
// from the mapped image with checked arithmetic, every RVA bounded by the image. When the data cannot be followed
// (a value out of bounds, a chain too deep, an unreadable page) every page of the image counts.

// Copies n bytes from src; false when a page is not readable.
bool copy_guarded(const void* src, void* dst, std::size_t n) noexcept {
    __try {
        std::memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct UnwindScan {
    std::uintptr_t base{0};
    std::uint64_t size{0};
    std::vector<std::uint32_t> pages;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> code;  // [begin, end) RVAs of the executable sections
    bool bad{false};
};

bool scan_in_code(const UnwindScan& s, std::uint64_t rva) noexcept {
    for (const auto& [lo, hi] : s.code) {
        if (rva >= lo && rva < hi) {
            return true;
        }
    }
    return false;
}

bool scan_read(const UnwindScan& s, std::uint64_t rva, void* out, std::size_t n) noexcept {
    if (rva > s.size || n > s.size - rva) {
        return false;
    }
    return copy_guarded(reinterpret_cast<const void*>(s.base + static_cast<std::uintptr_t>(rva)), out, n);
}

bool scan_u32(const UnwindScan& s, std::uint64_t rva, std::uint32_t* v) noexcept {
    return scan_read(s, rva, v, sizeof(*v));
}

void scan_add(UnwindScan& s, std::uint64_t rva, std::uint64_t n) {
    if (n == 0u) {
        return;
    }
    if (rva > s.size || n > s.size - rva) {
        s.bad = true;
        return;
    }
    // Consecutive duplicates are dropped as they come (entries of a table mostly share a few UNWIND_INFO
    // pages), so the list stays near the number of distinct pages before the final sort and unique.
    for (std::uint64_t pg = rva / kPage; pg <= (rva + n - 1u) / kPage; ++pg) {
        if (s.pages.empty() || s.pages.back() != static_cast<std::uint32_t>(pg)) {
            s.pages.push_back(static_cast<std::uint32_t>(pg));
        }
    }
}

void scan_unwind_info(UnwindScan& s, std::uint32_t rva, unsigned depth) {
    constexpr unsigned kMaxDepth = 32u;
    if (s.bad || depth > kMaxDepth) {
        s.bad = true;
        return;
    }
    if ((rva & 1u) != 0u) {
        // UnwindData of a RUNTIME_FUNCTION that points at another RUNTIME_FUNCTION (chained, indirect).
        const std::uint64_t rf = rva & ~std::uint32_t{1u};
        std::uint32_t next = 0u;
        scan_add(s, rf, 12u);
        if (!scan_u32(s, rf + 8u, &next)) {
            s.bad = true;
            return;
        }
        scan_unwind_info(s, next, depth + 1u);
        return;
    }
    std::uint8_t hdr[4] = {};
    if (!scan_read(s, rva, hdr, sizeof(hdr))) {
        s.bad = true;
        return;
    }
    constexpr std::uint8_t kEHandler = 0x1u;
    constexpr std::uint8_t kUHandler = 0x2u;
    constexpr std::uint8_t kChainInfo = 0x4u;
    const auto flags = static_cast<std::uint8_t>(hdr[0] >> 3u);
    const std::uint64_t codes = ((static_cast<std::uint64_t>(hdr[2]) + 1u) & ~std::uint64_t{1u}) * 2u;
    scan_add(s, rva, 4u + codes);
    const std::uint64_t tail = std::uint64_t{rva} + 4u + codes;
    if ((flags & kChainInfo) != 0u) {
        std::uint32_t next = 0u;
        scan_add(s, tail, 12u);
        if (!scan_u32(s, tail + 8u, &next)) {
            s.bad = true;
            return;
        }
        scan_unwind_info(s, next, depth + 1u);
    } else if ((flags & (kEHandler | kUHandler)) != 0u) {
        scan_add(s, tail, 4u);  // the handler's RVA
        // The handler data that follows. Its layout is the handler's own: a C scope table (a count, then entries of
        // four RVAs: begin, end, handler or 1, jump target or 0) for __C_specific_handler, else (C++ EH, the GS
        // check) one or two 32-bit fields. A count is taken as a scope table only when every entry is one - begin
        // and end ordered in an executable section, the handler 1 or code, the target 0 or code - so other data
        // is not misread as a table of thousands of entries (measured: a GS cookie offset read as a count).
        constexpr std::uint32_t kMaxScopes = 4096u;
        std::uint32_t count = 0u;
        bool table = scan_u32(s, tail + 4u, &count) && count != 0u && count <= kMaxScopes &&
                     tail + 8u + 16ull * count <= s.size;
        for (std::uint32_t i = 0u; table && i < count; ++i) {
            std::uint32_t e[4] = {};
            table = scan_read(s, tail + 8u + 16ull * i, e, sizeof(e)) && e[0] < e[1] && scan_in_code(s, e[0]) &&
                    scan_in_code(s, e[1] - 1u) && (e[2] == 1u || scan_in_code(s, e[2])) &&
                    (e[3] == 0u || scan_in_code(s, e[3]));
        }
        // The table and the GS field that may follow it, or the two fields.
        const std::uint64_t at = tail + 4u;
        const std::uint64_t want = table ? 8u + 16ull * count : 8u;
        scan_add(s, at, at < s.size ? std::min(want, s.size - at) : want);
    }
}

// The page numbers of the image [base, base + size) that hold unwind data, sorted and unique; `whole` when the
// data cannot be followed (every page then counts).
std::vector<std::uint32_t> scan_unwind_pages(std::uintptr_t base, std::uint64_t size, bool* whole) {
    UnwindScan s{};
    s.base = base;
    s.size = size;
    *whole = false;
    constexpr std::uint32_t kPeSignature = 0x00004550u;  // "PE\0\0"
    constexpr std::uint16_t kPe32Plus = 0x20Bu;
    constexpr std::uint32_t kExceptionDirectory = 3u;
    std::uint32_t lfanew = 0u;
    std::uint32_t sig = 0u;
    std::uint16_t magic = 0u;
    std::uint32_t dirs = 0u;
    if (!scan_u32(s, 0x3Cu, &lfanew) || !scan_u32(s, lfanew, &sig) || sig != kPeSignature ||
        !scan_read(s, std::uint64_t{lfanew} + 24u, &magic, sizeof(magic)) || magic != kPe32Plus ||
        !scan_u32(s, std::uint64_t{lfanew} + 24u + 108u, &dirs)) {
        *whole = true;
        return {};
    }
    // The executable sections (scope-table validation, scan_unwind_info).
    std::uint16_t sections = 0u;
    std::uint16_t optional_size = 0u;
    constexpr std::uint16_t kMaxSections = 96u;
    constexpr std::uint32_t kScnMemExecute = 0x20000000u;
    if (!scan_read(s, std::uint64_t{lfanew} + 6u, &sections, sizeof(sections)) ||
        !scan_read(s, std::uint64_t{lfanew} + 20u, &optional_size, sizeof(optional_size)) || sections > kMaxSections) {
        *whole = true;
        return {};
    }
    for (std::uint16_t i = 0u; i < sections; ++i) {
        const std::uint64_t h = std::uint64_t{lfanew} + 24u + optional_size + 40ull * i;
        std::uint32_t vsize = 0u;
        std::uint32_t vaddr = 0u;
        std::uint32_t characteristics = 0u;
        if (!scan_u32(s, h + 8u, &vsize) || !scan_u32(s, h + 12u, &vaddr) || !scan_u32(s, h + 36u, &characteristics)) {
            *whole = true;
            return {};
        }
        if ((characteristics & kScnMemExecute) != 0u && vaddr < size) {
            s.code.emplace_back(vaddr, std::min<std::uint64_t>(std::uint64_t{vaddr} + vsize, size));
        }
    }
    if (dirs <= kExceptionDirectory) {
        return {};
    }
    const std::uint64_t entry = std::uint64_t{lfanew} + 24u + 112u + 8u * kExceptionDirectory;
    std::uint32_t dir_rva = 0u;
    std::uint32_t dir_size = 0u;
    if (!scan_u32(s, entry, &dir_rva) || !scan_u32(s, entry + 4u, &dir_size)) {
        *whole = true;
        return {};
    }
    if (dir_size == 0u) {
        return {};
    }
    // No fixed function count: the directory must lie inside the image (scan_add marks the scan bad
    // otherwise, and the loop below does not start), so the entry count is bounded by the image itself,
    // size / 12. Legitimate images hold well over a million entries (measured: 1,598,833 in a large DLL).
    if (dir_size % 12u != 0u) {
        *whole = true;
        return {};
    }
    scan_add(s, dir_rva, dir_size);
    for (std::uint32_t i = 0u; i < dir_size / 12u && !s.bad; ++i) {
        std::uint32_t unwind = 0u;
        if (!scan_u32(s, std::uint64_t{dir_rva} + 12ull * i + 8u, &unwind)) {
            s.bad = true;
            break;
        }
        scan_unwind_info(s, unwind, 0u);
    }
    if (s.bad) {
        *whole = true;
        return {};
    }
    std::sort(s.pages.begin(), s.pages.end());
    s.pages.erase(std::unique(s.pages.begin(), s.pages.end()), s.pages.end());
    return std::move(s.pages);
}

// Does a page of [first, last) of the image hold unwind data? True also when that cannot be determined.
bool touches_unwind_data(const GuestImage& img, std::uintptr_t first, std::uintptr_t last) noexcept {
    constexpr std::uint32_t kWholeImage = ~std::uint32_t{0};
    try {
        Win32State& s = w32();
        std::lock_guard lock{s.m};
        auto it = s.unwind_pages.find(img.base);
        if (it == s.unwind_pages.end()) {
            bool whole = false;
            std::vector<std::uint32_t> pages = scan_unwind_pages(img.base, img.end - img.base, &whole);
            if (whole) {
                pages.assign(1u, kWholeImage);
            }
            it = s.unwind_pages.emplace(img.base, std::move(pages)).first;
        }
        const std::vector<std::uint32_t>& pages = it->second;
        if (!pages.empty() && pages.front() == kWholeImage) {
            return true;
        }
        const auto lo = static_cast<std::uint32_t>((first - img.base) / kPage);
        const auto hi = static_cast<std::uint32_t>((last - img.base + kPage - 1u) / kPage);
        const auto at = std::lower_bound(pages.begin(), pages.end(), lo);
        return at != pages.end() && *at < hi;
    } catch (...) {
        return true;
    }
}

// VirtualProtect on the guest's image (V3A-9): image code is immutable - no page of an executable section becomes
// writable (refused, ERROR_ACCESS_DENIED); executable protections are given back only to pages of executable
// sections; every other transition is the native one, applied to each section view the range covers.
BOOL image_protect(GuestRuntime& rt, const GuestImage& img, LPVOID p, SIZE_T n, DWORD prot, PDWORD old) noexcept {
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    const DWORD base = prot & 0xFFu;
    if (n == 0u || base == 0u || (base & (base - 1u)) != 0u || n > ~std::uintptr_t{0} - a) {
        set_err(ERROR_INVALID_PARAMETER);  // measured: zero size, no or two base protections
        return FALSE;
    }
    const std::uintptr_t first = page_down(a);
    const auto last = page_up(a + n);
    if (!last.has_value()) {
        set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (*last > img.end) {
        // The range leaves the image: natively ERROR_INVALID_ADDRESS (old protection PAGE_NOACCESS). The host
        // fails it the same way, nothing changed: one call never spans two allocations, and the range starts in
        // the image's last section view.
        return ::VirtualProtect(p, n, prot, old);
    }
    // Evaluated (and the image's unwind pages computed) before this or any later call changes a protection.
    const bool unwind_pages = touches_unwind_data(img, first, *last);
    std::uint64_t exec_bytes = 0u;
    if (!image_exec_bytes(rt, img, first, *last, &exec_bytes)) {
        return refuse("VirtualProtect", "image range whose sections the loader does not report");
    }
    const bool writable = base == PAGE_READWRITE || base == PAGE_WRITECOPY || base == PAGE_EXECUTE_READWRITE ||
                          base == PAGE_EXECUTE_WRITECOPY;
    const bool executable =
        (base & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0u;
    if (writable && exec_bytes != 0u) {
        char why[200];
        (void)std::snprintf(why, sizeof(why),
                            "protection 0x%lX requested on a page of an executable image section: image code is "
                            "immutable (ADR-014; self-modifying code is not supported)",
                            static_cast<unsigned long>(prot));
        return refuse("VirtualProtect", why);
    }
    if (executable && exec_bytes != *last - first) {
        refuse_exec_protection("VirtualProtect", prot);
        return FALSE;
    }
    if ((base == PAGE_NOACCESS || (prot & PAGE_GUARD) != 0u) && unwind_pages) {
        char why[256];
        (void)std::snprintf(why, sizeof(why),
                            "protection 0x%lX would take read access from a page holding the image's unwind data "
                            "(its exception directory or an UNWIND_INFO): the exception dispatcher reads it to walk "
                            "the guest's frames to the host's guard",
                            static_cast<unsigned long>(prot));
        return refuse("VirtualProtect", why);
    }
    // Each section view is its own host allocation: one host call per region of the range. The first call takes
    // the guest's pointer (the native validation of it, and the old protection of the first page).
    std::uintptr_t cur = first;
    bool first_piece = true;
    while (cur < *last) {
        MEMORY_BASIC_INFORMATION q{};
        if (::VirtualQuery(reinterpret_cast<const void*>(cur), &q, sizeof(q)) < sizeof(q) || q.RegionSize == 0u) {
            set_err(ERROR_INVALID_ADDRESS);
            return FALSE;
        }
        const std::uintptr_t stop = std::min(*last, reinterpret_cast<std::uintptr_t>(q.BaseAddress) + q.RegionSize);
        DWORD scratch = 0u;
        void* const at = first_piece ? p : reinterpret_cast<void*>(cur);
        const SIZE_T len = stop - (first_piece ? a : cur);
        // Natively an image page made writable is copy-on-write: PAGE_READWRITE is granted as PAGE_WRITECOPY
        // (measured: the page then shows PAGE_WRITECOPY until it is written). The read-only views of the guest's
        // image take write-copy only; its data views take both.
        const DWORD want = (base == PAGE_READWRITE) ? ((prot & ~0xFFu) | PAGE_WRITECOPY) : prot;
        BOOL ok = ::VirtualProtect(at, len, want, first_piece ? old : &scratch);
        if (ok == FALSE && (base == PAGE_READWRITE || base == PAGE_WRITECOPY) &&
            ::GetLastError() == ERROR_INVALID_PARAMETER) {
            // A view that does not take write-copy: the guest's image pages are its own copy already, read-write
            // (documented difference: the page then shows PAGE_READWRITE before it is written).
            ok = ::VirtualProtect(at, len, (prot & ~0xFFu) | PAGE_READWRITE, first_piece ? old : &scratch);
        }
        if (ok == FALSE) {
            return FALSE;  // a later view refused: the earlier ones keep the change (not seen in practice)
        }
        first_piece = false;
        cur = stop;
    }
    return TRUE;
}

}  // namespace

bool guest_memory_range(const void* p, std::size_t n, GuestRangeUse use, const void** base, std::size_t* size) noexcept {
    GuestRuntime* const rt = current_runtime();
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    if (rt == nullptr || n == 0u || n > ~std::uintptr_t{0} - a) {
        return false;
    }
    if (use != GuestRangeUse::Query) {
        // The runtime is about to read or write it for the title: the observer makes it accessible first.
        (void)prepare_guest_access(p, n, use == GuestRangeUse::Read ? GuestMemoryAccess::Read : GuestMemoryAccess::Write);
    }
    const std::uintptr_t end = a + n;
    std::uintptr_t lo = 0u;
    std::uintptr_t hi = 0u;
    const auto inside = [&](std::uintptr_t b, std::uint64_t sz) noexcept {
        if (b == 0u || sz == 0u || sz > ~std::uintptr_t{0} - b || a < b || end > b + sz) {
            return false;
        }
        lo = b;
        hi = b + static_cast<std::uintptr_t>(sz);
        return true;
    };
    bool found = false;
    ULONG_PTR s_lo = 0;
    ULONG_PTR s_hi = 0;
    if (kernel::GuestThreadManager::current_thread_has_exit_anchor()) {  // a guest thread: its own stack
        ::GetCurrentThreadStackLimits(&s_lo, &s_hi);
    }
    if (s_hi > s_lo && inside(s_lo, s_hi - s_lo)) {
        found = true;
    } else if (inside(rt->image_base, rt->image_size)) {
        found = true;
    } else if (const PrivateModule* m = private_module_for(*rt, p); m != nullptr && inside(m->base, m->size)) {
        found = true;
    } else {
        // A guest reservation: only its committed, accessible pages (the run holding `a`) - reserved, guard and
        // no-access pages, and released ones, cannot be read.
        bool reserved = false;
        {
            std::lock_guard lock{w32().m};
            reserved = reservation_at(a, nullptr, nullptr);
        }
        MEMORY_BASIC_INFORMATION q{};
        if (reserved && ::VirtualQuery(p, &q, sizeof(q)) >= sizeof(q) && q.State == MEM_COMMIT &&
            (q.Protect & 0xFFu) != PAGE_NOACCESS && (q.Protect & PAGE_GUARD) == 0u) {
            found = inside(reinterpret_cast<std::uintptr_t>(q.BaseAddress), q.RegionSize);
        }
        // A reservation of 64 KiB pages: the run of mapped pages holding `a` (one view per page).
        std::uintptr_t pbase = 0u;
        std::size_t psize = 0u;
        if (!reserved) {
            std::lock_guard vlock{w32().vm};
            if (phys_range_at(a, &pbase, &psize)) {
                MEMORY_BASIC_INFORMATION run{};
                if (query_phys_range(p, &run, sizeof(run), pbase, psize, 0u) >= sizeof(run) && run.State == MEM_COMMIT &&
                    (run.Protect & 0xFFu) != PAGE_NOACCESS && (run.Protect & PAGE_GUARD) == 0u) {
                    found = inside(reinterpret_cast<std::uintptr_t>(run.BaseAddress), run.RegionSize);
                }
            }
        }
    }
    if (!found) {
        found = guest_heap_range(a, end, &lo, &hi);
    }
    if (found) {
        if (base != nullptr) {
            *base = reinterpret_cast<const void*>(lo);
        }
        if (size != nullptr) {
            *size = hi - lo;
        }
    }
    return found;
}

// The VirtualAlloc family (V3A-8). Reservations are real host reservations made for the guest (no shim, no
// section-backed memory): every request the kernel can only answer about the guest's own allocations - a new
// reservation, or a commit / reset / decommit / release / protection change / query inside one of the guest's
// reservations - goes to the host as made and has the native result. A new reservation counts against
// kGuestVirtualLimit first (over it: recorded refusal, ERROR_NOT_ENOUGH_MEMORY). Free address space is answered
// natively without a host call that could act on it. Memory the guest did not allocate (host memory, the heap,
// stacks) is refused and recorded - except a commit that leaves the pages of the guest's own part of the calling
// thread's stack read-write (V3A-14, _resetstkoflw). w32().vm serializes each lookup with the host call it admits, so a range
// released meanwhile (and reused by the host) is never acted on.

LPVOID WINAPI p_VirtualAlloc(LPVOID p, SIZE_T n, DWORD type, DWORD prot) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_err(ERROR_ACCESS_DENIED);
        return nullptr;
    }
    switch (classify_exec_protection(prot, /*image_pages=*/false)) {
    case ExecProtection::Invalid:
        set_err(ERROR_INVALID_PARAMETER);
        return nullptr;
    case ExecProtection::Refused:
        refuse_exec_protection("VirtualAlloc", prot);
        return nullptr;
    case ExecProtection::None:
        break;
    }
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    // A commit (it sets the protection of pages already committed) or a reset over claimed pages: the observer
    // prepares them first (Read; Write for a reset, whose contents may be discarded), and their claims end once
    // the host call succeeded (the host protection is then the one the title asked for).
    std::uintptr_t claimed_lo = 0u;
    std::uintptr_t claimed_hi = 0u;
    if (p != nullptr && (type & MEM_RESERVE) == 0u && n != 0u && n <= ~std::uintptr_t{0} - a && any_claims()) {
        claimed_lo = page_down(a);
        claimed_hi = page_up(a + n).value_or(claimed_lo);
        bool overlap = false;
        {
            std::lock_guard lock{w32().cm};
            overlap = claims_overlap(claimed_lo, claimed_hi);
        }
        if (!overlap) {
            claimed_hi = claimed_lo;
        } else if (GuestMemoryObserver* const obs = memory_observer(); obs != nullptr) {
            (void)obs->prepare_cpu_access(claimed_lo, claimed_hi - claimed_lo,
                                          (type & MEM_RESET) != 0u ? GuestMemoryAccess::Write : GuestMemoryAccess::Read);
        }
    }
    Win32State& s = w32();
    std::lock_guard vlock{s.vm};
    if (p != nullptr && (type & MEM_RESERVE) == 0u && phys_range_at(a, nullptr, nullptr)) {
        (void)refuse("VirtualAlloc", "a commit inside a reservation of 64 KiB pages for physical pages (its pages are "
                                     "mapped with XMemMapPhysicalPages)");
        return nullptr;
    }
    if (p == nullptr || (type & MEM_RESERVE) != 0u) {
        // A new allocation, or the native failure: a reservation never takes pages that are in use.
        const std::uint64_t want = reservation_estimate(a, n);
        const std::uint64_t held_limit = guest_virtual_limit_held(*rt);
        if (want != 0u && (want > held_limit || s.vreserved > held_limit - want)) {
            try {
                char why[256];
                (void)std::snprintf(why, sizeof(why),
                                    "reservation of %llu bytes would exceed the guest's virtual-memory limit of "
                                    "%llu bytes (%llu reserved; the console's title-accessible budget, ADR-033)",
                                    static_cast<unsigned long long>(want),
                                    static_cast<unsigned long long>(guest_virtual_limit(*rt)),
                                    static_cast<unsigned long long>(s.vreserved));
                rt->record_refusal("VirtualAlloc", why);
            } catch (...) {
            }
            set_err(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
        void* const r = ::VirtualAlloc(p, n, type, prot);
        if (r == nullptr) {
            return nullptr;
        }
        if (!track_reservation(r)) {
            (void)::VirtualFree(r, 0, MEM_RELEASE);
            set_err(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
        return r;
    }
    if (reservation_at(a, nullptr, nullptr)) {
        void* const r = ::VirtualAlloc(p, n, type, prot);  // confined by the kernel to this allocation
        if (r != nullptr) {
            end_claims(claimed_lo, claimed_hi);
        }
        return r;
    }
    if (!commit_type_valid(type) || n == 0u) {
        set_err(ERROR_INVALID_PARAMETER);  // measured: the native check precedes the address
        return nullptr;
    }
    if (GuestImage img{}; guest_image_at(*rt, a, &img) || initializer_loops_owner(*rt, p) != nullptr) {
        // measured: a commit over an image fails natively with this code. The page of the initializer loops answers
        // as code of the private ucrtbase (V3A-22 (c)) and is never changed.
        set_err(ERROR_ACCESS_DENIED);
        return nullptr;
    }
    // The calling guest thread's stack (V3A-14, ruling a): the CRT's _resetstkoflw re-commits the pages below the
    // stack pointer and re-arms the guard page there. On the guest's own part of the stack a commit that leaves the
    // pages read-write (PAGE_READWRITE, with or without PAGE_GUARD) is served - the calling thread's own stack, so
    // no other thread changes it; any other request on it, and any request on the host's part, is refused.
    if (const auto end = (a <= ~std::uintptr_t{0} - n) ? page_up(a + n) : std::optional<std::uintptr_t>{};
        end.has_value()) {
        if (const StackPart part = stack_part(page_down(a), *end); part == StackPart::Host) {
            (void)refuse("VirtualAlloc", kHostStackFrames);
            return nullptr;
        } else if (part == StackPart::Guest) {
            if ((type & ~static_cast<DWORD>(MEM_TOP_DOWN)) == MEM_COMMIT &&
                (prot == PAGE_READWRITE || prot == (PAGE_READWRITE | PAGE_GUARD))) {
                return ::VirtualAlloc(p, n, type, prot);
            }
            (void)refuse("VirtualAlloc", "request on the guest thread's stack other than a commit that leaves its "
                                         "pages read-write (PAGE_READWRITE, with or without PAGE_GUARD)");
            return nullptr;
        }
    }
    MEMORY_BASIC_INFORMATION q{};
    if (::VirtualQuery(p, &q, sizeof(q)) < sizeof(q)) {
        set_err(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    if (q.State == MEM_FREE) {
        set_err(ERROR_INVALID_ADDRESS);  // measured: nothing reserved there
        return nullptr;
    }
    (void)refuse("VirtualAlloc", "commit or reset of memory the guest did not reserve");
    return nullptr;
}

BOOL WINAPI p_VirtualFree(LPVOID p, SIZE_T n, DWORD type) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_err(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    if (GuestMemoryObserver* const obs = memory_observer(); obs != nullptr) {
        std::uintptr_t lo = 0u;
        std::uintptr_t hi = 0u;
        {
            std::lock_guard vlock{w32().vm};
            freed_range(a, n, type, &lo, &hi);
        }
        if (hi > lo) {
            obs->memory_released(lo, hi - lo);  // no lock held: the observer may call the services
        }
    }
    std::lock_guard vlock{w32().vm};
    {
        std::uintptr_t pbase = 0u;
        std::size_t psize = 0u;
        if (phys_range_at(a, &pbase, &psize)) {
            if (type != MEM_RELEASE || n != 0u || a != pbase) {
                return refuse("VirtualFree", "a decommit, a partial release or a split inside a reservation of 64 KiB "
                                             "pages for physical pages (VirtualFree(base, 0, MEM_RELEASE) releases it)");
            }
            release_phys_range(pbase, psize);
            w32().pranges.erase(pbase);
            charge_sub(held_bytes(pbase, psize));
            end_claims(pbase, pbase + psize);
            return TRUE;
        }
    }
    if (std::uintptr_t base = 0u; reservation_at(a, &base, nullptr)) {
        std::uintptr_t lo = 0u;
        std::uintptr_t hi = 0u;
        freed_range(a, n, type, &lo, &hi);
        const BOOL ok = ::VirtualFree(p, n, type);
        if (ok != FALSE && (type & MEM_RELEASE) != 0u) {
            untrack_reservation(base);
        }
        if (ok != FALSE) {
            end_claims(lo, hi);  // the claims end with the memory
        }
        return ok;
    }
    const bool release = type == MEM_RELEASE;
    const bool decommit = type == MEM_DECOMMIT;
    if (initializer_loops_owner(*rt, p) != nullptr) {
        // The initializer loops' page answers as code of the private ucrtbase and is never freed by the guest
        // (teardown releases it). Measured on ucrtbase's code page natively: a release there (not the allocation
        // base) fails with ERROR_INVALID_ADDRESS, a decommit with ERROR_INVALID_PARAMETER.
        set_err(release && n == 0u ? ERROR_INVALID_ADDRESS : ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (GuestImage img{}; guest_image_at(*rt, a, &img)) {
        set_err(ERROR_INVALID_PARAMETER);  // measured: releasing or decommitting image pages
        return FALSE;
    }
    if (!(release || decommit) || (release && n != 0u)) {
        set_err(ERROR_INVALID_PARAMETER);  // measured: the native check precedes the address
        return FALSE;
    }
    MEMORY_BASIC_INFORMATION q{};
    if (::VirtualQuery(p, &q, sizeof(q)) < sizeof(q)) {
        set_err(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (q.State == MEM_FREE) {
        set_err(ERROR_INVALID_ADDRESS);  // measured: nothing allocated there (NULL included)
        return FALSE;
    }
    return refuse("VirtualFree", "memory the guest did not allocate with VirtualAlloc");
}

SIZE_T WINAPI p_VirtualQuery(LPCVOID p, PMEMORY_BASIC_INFORMATION info, SIZE_T len) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_err(ERROR_ACCESS_DENIED);
        return 0u;
    }
    (void)prepare_guest_access(info, std::min<SIZE_T>(len, sizeof(MEMORY_BASIC_INFORMATION)), GuestMemoryAccess::Write);
    const auto addr = reinterpret_cast<std::uintptr_t>(p);
    if (const PrivateModule* m = initializer_loops_owner(*rt, p); m != nullptr) {
        // V3A-22 (c): the generated initializer loops answer as code of the private ucrtbase: a committed
        // execute-read page of its MEM_IMAGE allocation.
        const SIZE_T r = ::VirtualQuery(p, info, len);  // the native validation of the buffer and its length
        if (r >= sizeof(MEMORY_BASIC_INFORMATION) && info != nullptr) {
            const std::uintptr_t first = page_down(addr);
            info->BaseAddress = reinterpret_cast<PVOID>(first);
            info->AllocationBase = reinterpret_cast<PVOID>(m->base);
            info->AllocationProtect = PAGE_EXECUTE_WRITECOPY;
            info->RegionSize = rt->priv->init_loops + kInitLoopsBlockSize - first;
            info->State = MEM_COMMIT;
            info->Protect = PAGE_EXECUTE_READ;
            info->Type = MEM_IMAGE;
        }
        return r;
    }
    // Claimed pages show the protection the title sees (claimed_view); the answer is written after vm is released
    // (an observer may have to make `info` accessible from its fault path).
    MEMORY_BASIC_INFORMATION shown{};
    SIZE_T shown_r = 0u;
    {
        std::lock_guard vlock{w32().vm};
        std::uintptr_t rbase = 0u;
        std::size_t rsize = 0u;
        if (reservation_at(addr, &rbase, &rsize)) {
            const SIZE_T r = ::VirtualQuery(p, info, len);
            if (r < sizeof(MEMORY_BASIC_INFORMATION) || info == nullptr || !any_claims() ||
                !claimed_view(addr, rbase + rsize, /*same_allocation=*/true, &shown)) {
                return r;
            }
            shown_r = r;
        } else if (std::uintptr_t pbase = 0u, psize = 0u; phys_range_at(addr, &pbase, &psize)) {
            const DWORD protect = w32().pranges.find(pbase)->second.protect;
            const SIZE_T r = query_phys_range(p, info, len, pbase, psize, protect);
            if (r < sizeof(MEMORY_BASIC_INFORMATION) || info == nullptr || !any_claims() ||
                !claimed_view(addr, pbase + psize, /*same_allocation=*/false, &shown)) {
                return r;
            }
            shown.AllocationBase = reinterpret_cast<PVOID>(pbase);
            shown.AllocationProtect = protect;
            shown.Type = MEM_PRIVATE;
            shown_r = r;
        }
    }
    if (shown_r != 0u) {
        std::memcpy(info, &shown, sizeof(shown));
        return shown_r;
    }
    if (GuestImage img{}; guest_image_at(*rt, addr, &img)) {
        return query_image(img, p, info, len);
    }
    const void* base = nullptr;
    std::size_t size = 0u;
    if (!guest_memory_range(p, 1u, GuestRangeUse::Query, &base, &size)) {
        MEMORY_BASIC_INFORMATION q{};
        if (::VirtualQuery(p, &q, sizeof(q)) < sizeof(q) || q.State == MEM_FREE) {
            // Not a user-mode address, or free address space: the native answer. A range the host takes in
            // between is never described.
            const SIZE_T r = ::VirtualQuery(p, info, len);
            if (r < sizeof(MEMORY_BASIC_INFORMATION) || info->State == MEM_FREE) {
                return r;
            }
            std::memset(info, 0, sizeof(MEMORY_BASIC_INFORMATION));
        }
        (void)refuse("VirtualQuery", "address of memory the guest does not own (host memory)");
        return 0u;
    }
    const auto lo = reinterpret_cast<std::uintptr_t>(base);
    const std::uintptr_t hi = lo + size;
    const SIZE_T r = ::VirtualQuery(p, info, len);
    if (r >= sizeof(MEMORY_BASIC_INFORMATION) && info != nullptr) {
        // Never describe memory outside the guest region.
        auto b = reinterpret_cast<std::uintptr_t>(info->BaseAddress);
        if (b < lo) {
            const std::uintptr_t cut = lo - b;
            info->BaseAddress = reinterpret_cast<PVOID>(lo);
            info->RegionSize = (info->RegionSize > cut) ? info->RegionSize - cut : 0u;
            b = lo;
        }
        if (b < hi && info->RegionSize > hi - b) {
            info->RegionSize = hi - b;
        }
        if (reinterpret_cast<std::uintptr_t>(info->AllocationBase) < lo) {
            info->AllocationBase = reinterpret_cast<PVOID>(lo);
        }
    }
    return r;
}

BOOL WINAPI p_VirtualProtect(LPVOID p, SIZE_T n, DWORD prot, PDWORD old) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        set_err(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    (void)prepare_guest_access(old, sizeof(DWORD), GuestMemoryAccess::Write);
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    // Claimed pages in the range (protect_claimed): the title's protection is remembered, the old one and the
    // observer's notification are written and made after vm is released.
    ClaimedProtect claimed{};
    bool over_claims = false;
    {
        std::lock_guard vlock{w32().vm};
        if (std::uintptr_t rbase = 0u, rsize = 0u; reservation_at(a, &rbase, &rsize)) {
            switch (classify_exec_protection(prot, /*image_pages=*/false)) {
            case ExecProtection::Invalid:
                set_err(ERROR_INVALID_PARAMETER);
                return FALSE;
            case ExecProtection::Refused:
                refuse_exec_protection("VirtualProtect", prot);
                return FALSE;
            case ExecProtection::None:
                break;
            }
            over_claims = any_claims() && protect_claimed(a, n, prot, old != nullptr, rbase + rsize, &claimed);
            if (!over_claims) {
                return ::VirtualProtect(p, n, prot, old);  // confined by the kernel to this allocation
            }
        }
        if (!over_claims && phys_range_at(a, nullptr, nullptr)) {
            return refuse("VirtualProtect", "a reservation of 64 KiB pages for physical pages: the pages mapped there "
                                            "keep the protection the reservation was made with");
        }
    }
    if (over_claims) {
        if (claimed.write_old) {
            write_old_protect(old, claimed.old);
        }
        if (claimed.ok == FALSE) {
            set_err(claimed.error);
            return FALSE;
        }
        if (GuestMemoryObserver* const obs = memory_observer(); obs != nullptr) {
            obs->claimed_protection_changed(claimed.lo, claimed.hi - claimed.lo, prot);
        }
        return TRUE;
    }
    if (GuestImage img{}; guest_image_at(*rt, a, &img)) {
        return image_protect(*rt, img, p, n, prot, old);
    }
    if (initializer_loops_owner(*rt, p) != nullptr) {
        // Natively a change of ucrtbase's code pages succeeds; the loops' page is host-generated code shared by
        // every _initterm / _initterm_e call of the guest and stays execute-read (a known difference, recorded).
        return refuse("VirtualProtect", "the page of _initterm / _initterm_e (initializer loops the host generated as "
                                        "code of the private ucrtbase): it stays execute-read");
    }
    // The stack and the heap: the pages the call changes must all be guest memory of one region.
    const std::uintptr_t first = page_down(a);
    const SIZE_T span = (n == 0u) ? 1u : n;  // a zero size names (at most) the page holding p
    const auto last = (span > ~std::uintptr_t{0} - a) ? std::optional<std::uintptr_t>{} : page_up(a + span);
    const auto exec_refused = [&]() noexcept {
        switch (classify_exec_protection(prot, /*image_pages=*/false)) {
        case ExecProtection::Invalid:
            write_old_protect(old, PAGE_NOACCESS);  // measured: an invalid protection writes PAGE_NOACCESS there
            set_err(ERROR_INVALID_PARAMETER);
            return true;
        case ExecProtection::Refused:
            refuse_exec_protection("VirtualProtect", prot);
            return true;
        case ExecProtection::None:
            break;
        }
        return false;
    };
    // The calling guest thread's stack (V3A-14, ruling a). The host's entry frames lie above the point where guest
    // execution starts (GuestThreadManager::current_thread_guest_stack_top: the anchor taken before the entry is
    // called); the exception dispatcher walks the guest's frames up to them to reach the host's guard. Only the
    // part below them is the guest's, and there only protections that keep the pages read-write are served -
    // PAGE_READWRITE, with or without PAGE_GUARD (stack probing and _resetstkoflw). Another thread's stack is not
    // the calling thread's: it is refused below like any memory outside the guest's regions.
    if (const StackPart part = last.has_value() ? stack_part(first, *last) : StackPart::None; part != StackPart::None) {
        if (exec_refused()) {
            return FALSE;
        }
        if (part == StackPart::Host) {
            return refuse("VirtualProtect", kHostStackFrames);
        }
        if (const DWORD b = prot & 0xFFu; b == 0u || (b & (b - 1u)) != 0u || b == PAGE_WRITECOPY) {
            write_old_protect(old, PAGE_NOACCESS);  // measured: invalid on private memory (no change), old written
            set_err(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        if (prot != PAGE_READWRITE && prot != (PAGE_READWRITE | PAGE_GUARD)) {
            char why[256];
            (void)std::snprintf(why, sizeof(why),
                                "protection 0x%lX requested on the guest thread's stack: its pages stay read-write "
                                "(PAGE_READWRITE, with or without PAGE_GUARD) - the exception dispatcher walks the "
                                "guest's frames to reach the host's guard",
                                static_cast<unsigned long>(prot));
            return refuse("VirtualProtect", why);
        }
        return ::VirtualProtect(p, n, prot, old);  // the calling thread's own stack: no other thread changes it
    }
    // The guest heap (V3A-13): the runtime releases the heap in-process (HeapDestroy at teardown), so its pages -
    // any page of a segment or a large block, metadata or not - stay read-write. A request that leaves them so
    // (PAGE_READWRITE, no modifier) is answered from the pages' state without a host call - nothing changes, so a
    // HeapFree / HeapDestroy of the guest running meanwhile can never make the call act on memory that is no
    // longer the guest's; every other protection is refused.
    if (std::uintptr_t lo = 0u, hi = 0u; last.has_value() && guest_heap_range(first, *last, &lo, &hi)) {
        if (exec_refused()) {
            return FALSE;
        }
        const auto refuse_heap = [&]() noexcept {
            char why[200];
            (void)std::snprintf(why, sizeof(why),
                                "protection 0x%lX requested on the guest heap: the guest heap's pages stay "
                                "read-write (the runtime releases the heap in-process)",
                                static_cast<unsigned long>(prot));
            return refuse("VirtualProtect", why);
        };
        if (prot != PAGE_READWRITE) {
            return refuse_heap();
        }
        if (n == 0u) {
            set_err(ERROR_INVALID_PARAMETER);  // measured: a zero size
            return FALSE;
        }
        DWORD first_prot = 0u;
        for (std::uintptr_t cur = first; cur < *last;) {
            MEMORY_BASIC_INFORMATION q{};
            if (::VirtualQuery(reinterpret_cast<const void*>(cur), &q, sizeof(q)) < sizeof(q) || q.RegionSize == 0u) {
                set_err(ERROR_INVALID_ADDRESS);
                return FALSE;
            }
            if (q.State != MEM_COMMIT) {
                write_old_protect(old, PAGE_NOACCESS);  // measured: uncommitted heap pages, ERROR_INVALID_ADDRESS
                set_err(ERROR_INVALID_ADDRESS);
                return FALSE;
            }
            if (q.Protect != PAGE_READWRITE) {
                return refuse_heap();  // not read-write any more: it would take a host call to change
            }
            if (cur == first) {
                first_prot = q.Protect;
            }
            cur = reinterpret_cast<std::uintptr_t>(q.BaseAddress) + q.RegionSize;
        }
        if (old == nullptr) {
            set_err(ERROR_NOACCESS);  // measured: no place for the old protection
            return FALSE;
        }
        write_old_protect(old, first_prot);
        return TRUE;
    }
    MEMORY_BASIC_INFORMATION q{};
    if (::VirtualQuery(p, &q, sizeof(q)) >= sizeof(q) && q.State == MEM_FREE) {
        write_old_protect(old, PAGE_NOACCESS);  // measured: free memory, ERROR_INVALID_ADDRESS
        set_err(ERROR_INVALID_ADDRESS);
        return FALSE;
    }
    return refuse("VirtualProtect", "address range outside one region of the guest's memory");
}

// The stack guarantee of the calling thread (the CRT's _resetstkoflw queries it to place the guard page again;
// V3A-14 ruling a). It acts on the calling thread only: the query is served on any thread, a change only on a
// guest thread - a thread created for the guest and ended with it - and refused on a host thread.
BOOL WINAPI p_SetThreadStackGuarantee(PULONG size) noexcept {
    ULONG want = 0u;
    __try {
        want = (size != nullptr) ? *size : 0u;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        set_err(ERROR_NOACCESS);
        return FALSE;
    }
    if (size != nullptr && want != 0u && kernel::GuestThreadManager::current_guest_thread() == nullptr) {
        return refuse("SetThreadStackGuarantee", "changes the stack guarantee of a host thread");
    }
    return ::SetThreadStackGuarantee(size);
}

// ---- WaitOnAddress: a cancellation point -------------------------------------------------------------------

BOOL WINAPI p_WaitOnAddress(volatile VOID* addr, PVOID cmp, SIZE_T size, DWORD ms) noexcept {
    // Bound at run time (the import library is not linked): KERNELBASE exports it.
    using WaitFn = BOOL(WINAPI*)(volatile VOID*, PVOID, SIZE_T, DWORD);
    static const WaitFn wait_on_address = [] {
        const HMODULE kb = ::GetModuleHandleW(L"kernelbase.dll");
        return (kb != nullptr) ? reinterpret_cast<WaitFn>(::GetProcAddress(kb, "WaitOnAddress")) : nullptr;
    }();
    if (wait_on_address == nullptr) {
        set_err(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    constexpr DWORD kSlice = 50u;
    const ULONGLONG start = ::GetTickCount64();
    for (;;) {
        exit_thread_if_cancelled();
        DWORD slice = kSlice;
        if (ms != INFINITE) {
            const ULONGLONG spent = ::GetTickCount64() - start;
            if (spent >= ms) {
                set_err(ERROR_TIMEOUT);
                return FALSE;
            }
            slice = static_cast<DWORD>(std::min<ULONGLONG>(kSlice, ms - spent));
        }
        if (wait_on_address(addr, cmp, size, slice)) {
            return TRUE;
        }
        if (::GetLastError() != ERROR_TIMEOUT) {
            set_err(::GetLastError());
            return FALSE;
        }
    }
}

// ---- Thread-pool timers and waits: persistent pool workers, cancellable ------------------------------------------
// Each armed object occupies one persistent guest worker of the pool (private_sync.cpp) while it is armed; its
// waits are cancellation points, so the guest's exit ends it. Callbacks get no callback instance (nullptr).

struct PzTpObj {
    bool is_timer{true};
    void* cb{nullptr};
    PVOID ctx{nullptr};
    HANDLE wake{nullptr};  // auto-reset: re-evaluate the state
    HANDLE idle{nullptr};  // manual-reset: no callback in progress
    // guarded by w32().m
    bool armed{false};
    bool running{false};  // a worker thread exists
    bool closed{false};
    bool in_cb{false};
    long waiters{0};   // threads inside WaitForThreadpool*Callbacks
    ULONGLONG due{0};  // GetTickCount64 deadline; ~0 = none (wait without timeout)
    DWORD period{0};
    HANDLE target{nullptr};
};

namespace {

constexpr ULONGLONG kNoDeadline = ~ULONGLONG{0};

// Values of destroyed timers / waits of the current guest (bounded, cleared with the guest's state): their
// later use raises STATUS_INVALID_PARAMETER as natively. Guarded by w32().m.
constexpr std::size_t kMaxRetiredTpObjs = 4096u;
std::unordered_set<const void*>& retired_tp_objs() noexcept {
    static std::unordered_set<const void*> r;
    return r;
}

// Under w32().m: a closed object nothing uses any more leaves the live set; the caller frees it unlocked.
bool tp_obj_take_if_unused(PzTpObj* o) noexcept {
    if (!o->closed || o->running || o->in_cb || o->waiters != 0) {
        return false;
    }
    w32().tp_objs.erase(o);
    auto& r = retired_tp_objs();
    if (r.size() >= kMaxRetiredTpObjs) {
        r.clear();
    }
    try {
        r.insert(o);
    } catch (...) {
    }
    return true;
}

// `o` is no longer in w32().tp_objs.
void tp_obj_free(PzTpObj* o) noexcept {
    if (o->wake != nullptr) {
        (void)::CloseHandle(o->wake);
    }
    if (o->idle != nullptr) {
        (void)::CloseHandle(o->idle);
    }
    delete o;
}

// Under w32().m: is `o` a live (not closed) object of this guest of the requested kind? Only a member is
// ever dereferenced.
bool tp_obj_member(PzTpObj* o, bool timer) noexcept {
    return w32().tp_objs.contains(o) && !o->closed && o->is_timer == timer;
}

// A timer / wait value that is not a live object of the right kind (V3A-1 / V3A-2). No lock held.
[[noreturn]] void refuse_tp_obj(std::string_view function, const void* value, bool timer) noexcept {
    bool known = false;
    {
        std::lock_guard lock{w32().m};
        // A closed object, or a live object of the other kind, is readable memory of the process natively.
        known = retired_tp_objs().contains(value) ||
                w32().tp_objs.contains(static_cast<PzTpObj*>(const_cast<void*>(value)));
    }
    // NULL: STATUS_INVALID_PARAMETER in the timer functions, an access violation in the wait functions.
    refuse_tp_object(function, value, /*null_faults=*/!timer, known);
}

}  // namespace

bool tp_obj_value_known(const void* v) noexcept {
    std::lock_guard lock{w32().m};
    return retired_tp_objs().contains(v) || w32().tp_objs.contains(static_cast<PzTpObj*>(const_cast<void*>(v)));
}

namespace {

// Deadline (GetTickCount64) of a thread-pool FILETIME: negative = relative 100 ns units, positive =
// absolute system time, nullptr = none.
ULONGLONG tp_deadline(const FILETIME* ft) noexcept {
    if (ft == nullptr) {
        return kNoDeadline;
    }
    const auto v = static_cast<LONGLONG>((static_cast<ULONGLONG>(ft->dwHighDateTime) << 32) | ft->dwLowDateTime);
    const ULONGLONG now = ::GetTickCount64();
    if (v < 0) {
        const ULONGLONG ms = static_cast<ULONGLONG>(-(v + 1)) / 10'000u + 1u;
        return now + ms;
    }
    FILETIME sys{};
    ::GetSystemTimeAsFileTime(&sys);
    const auto s = static_cast<LONGLONG>((static_cast<ULONGLONG>(sys.dwHighDateTime) << 32) | sys.dwLowDateTime);
    return (v <= s) ? now : now + static_cast<ULONGLONG>(v - s) / 10'000u;
}

// The worker keeps `o` alive (running) until it returns; a callback may close its own object. Not
// noexcept, and nothing with a destructor is live around the guest callback.
std::uint64_t tp_obj_worker(std::uint64_t arg, std::uint64_t) {
    auto* const o = reinterpret_cast<PzTpObj*>(arg);
    for (;;) {
        void* hs[2] = {o->wake, nullptr};
        std::uint32_t n = 1u;
        DWORD wait_ms = INFINITE;
        bool done = false;
        bool del = false;
        {
            std::lock_guard lock{w32().m};
            if (!o->armed || o->closed) {
                o->running = false;
                del = tp_obj_take_if_unused(o);
                done = true;
            } else {
                if (!o->is_timer && o->target != nullptr) {
                    hs[1] = o->target;
                    n = 2u;
                }
                if (o->due != kNoDeadline) {
                    const ULONGLONG now = ::GetTickCount64();
                    wait_ms = (o->due <= now) ? 0u : static_cast<DWORD>(std::min<ULONGLONG>(o->due - now, 0xFFFF'FFFEu));
                }
            }
        }
        if (done) {
            if (del) {
                tp_obj_free(o);
            }
            return 0u;
        }
        const std::uint32_t w = cancellable_wait(hs, n, false, wait_ms, false);
        DWORD result = WAIT_TIMEOUT;
        bool fire = false;
        {
            std::lock_guard lock{w32().m};
            if (!o->armed || o->closed || w == WAIT_OBJECT_0) {
                // re-evaluate (re-armed, cancelled or closed)
            } else if (w == WAIT_OBJECT_0 + 1u) {
                result = WAIT_OBJECT_0;
                fire = true;
            } else if (w == WAIT_TIMEOUT) {
                fire = ::GetTickCount64() >= o->due;
            } else {
                o->armed = false;  // the waited handle became invalid
            }
            if (fire) {
                if (o->is_timer && o->period != 0u) {
                    o->due = ::GetTickCount64() + o->period;
                } else {
                    o->armed = false;
                }
                o->in_cb = true;
                (void)::ResetEvent(o->idle);
            }
        }
        if (!fire) {
            continue;
        }
        if (o->is_timer) {
            reinterpret_cast<PTP_TIMER_CALLBACK>(o->cb)(nullptr, o->ctx, reinterpret_cast<PTP_TIMER>(o));
        } else {
            reinterpret_cast<PTP_WAIT_CALLBACK>(o->cb)(nullptr, o->ctx, reinterpret_cast<PTP_WAIT>(o), result);
        }
        {
            std::lock_guard lock{w32().m};
            o->in_cb = false;
            (void)::SetEvent(o->idle);
        }
    }
}

PzTpObj* tp_obj_create(bool is_timer, void* cb, PVOID ctx, PTP_CALLBACK_ENVIRON env, std::string_view what) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (cb == nullptr || rt == nullptr) {
        set_err(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    if (env != nullptr) {
        rt->record_refusal(what, "callback environment ignored (guest threads are used)");  // never dereferenced
    }
    auto* const o = new (std::nothrow) PzTpObj{};
    if (o == nullptr) {
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    o->is_timer = is_timer;
    o->cb = cb;
    o->ctx = ctx;
    o->wake = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    o->idle = ::CreateEventW(nullptr, TRUE, TRUE, nullptr);
    bool inserted = false;
    if (o->wake != nullptr && o->idle != nullptr) {
        std::lock_guard lock{w32().m};
        try {
            inserted = w32().tp_objs.insert(o).second;
            retired_tp_objs().erase(o);
        } catch (...) {
        }
    }
    if (!inserted) {
        tp_obj_free(o);
        set_err(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    return o;
}

// Under w32().m, `o` a member: arms (or disarms) it. Returns true when a worker must be started.
bool tp_obj_arm_locked(PzTpObj* o, bool arm, ULONGLONG due, DWORD period, HANDLE target) noexcept {
    o->armed = arm;
    o->due = due;
    o->period = period;
    o->target = target;
    (void)::SetEvent(o->wake);
    if (arm && !o->running) {
        o->running = true;
        return true;
    }
    return false;
}

// `o` is kept alive by running == true (set under the lock by tp_obj_arm_locked).
void tp_obj_start_worker(PzTpObj* o, std::string_view what) noexcept {
    // T4-1: the object's wait and its callbacks run on a persistent worker of the guest's pool (private_sync.cpp),
    // which returns to the pool when the object is disarmed or closed.
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr && tp_pool_submit(*rt, &tp_obj_worker, reinterpret_cast<std::uint64_t>(o), what)) {
        return;
    }
    bool del = false;
    {
        std::lock_guard lock{w32().m};
        o->running = false;
        o->armed = false;
        del = tp_obj_take_if_unused(o);
    }
    if (del) {
        tp_obj_free(o);
    }
}

void tp_obj_wait_callbacks(PzTpObj* o, BOOL cancel, bool timer, std::string_view what) noexcept {
    HANDLE idle = nullptr;
    {
        std::lock_guard lock{w32().m};
        if (tp_obj_member(o, timer) && o->waiters < LONG_MAX) {
            ++o->waiters;  // keeps the object and its event alive while this thread waits
            idle = o->idle;
            if (cancel) {
                o->armed = false;
                (void)::SetEvent(o->wake);
            }
        }
    }
    if (idle == nullptr) {
        refuse_tp_obj(what, o, timer);
    }
    void* h[1] = {idle};
    (void)cancellable_wait(h, 1u, false, INFINITE, false);  // a cancelled waiter leaves the object to teardown
    bool del = false;
    {
        std::lock_guard lock{w32().m};
        --o->waiters;
        del = tp_obj_take_if_unused(o);
    }
    if (del) {
        tp_obj_free(o);
    }
}

void tp_obj_close(PzTpObj* o, bool timer, std::string_view what) noexcept {
    bool member = false;
    bool del = false;
    {
        std::lock_guard lock{w32().m};
        if (tp_obj_member(o, timer)) {
            member = true;
            o->closed = true;
            o->armed = false;
            (void)::SetEvent(o->wake);
            del = tp_obj_take_if_unused(o);
        }
    }
    if (!member) {
        refuse_tp_obj(what, o, timer);
    }
    if (del) {
        tp_obj_free(o);
    }
}

}  // namespace

PTP_TIMER WINAPI p_CreateThreadpoolTimer(PTP_TIMER_CALLBACK cb, PVOID ctx, PTP_CALLBACK_ENVIRON env) noexcept {
    return reinterpret_cast<PTP_TIMER>(
        tp_obj_create(true, reinterpret_cast<void*>(cb), ctx, env, "CreateThreadpoolTimer"));
}

void WINAPI p_SetThreadpoolTimer(PTP_TIMER t, PFILETIME due, DWORD period, DWORD) noexcept {
    auto* const o = reinterpret_cast<PzTpObj*>(t);
    bool member = false;
    bool start = false;
    {
        std::lock_guard lock{w32().m};
        if (tp_obj_member(o, true)) {
            member = true;
            start = tp_obj_arm_locked(o, due != nullptr, tp_deadline(due), period, nullptr);
        }
    }
    if (!member) {
        refuse_tp_obj("SetThreadpoolTimer", t, true);
    }
    if (start) {
        tp_obj_start_worker(o, "SetThreadpoolTimer");
    }
}

void WINAPI p_WaitForThreadpoolTimerCallbacks(PTP_TIMER t, BOOL cancel) noexcept {
    tp_obj_wait_callbacks(reinterpret_cast<PzTpObj*>(t), cancel, true, "WaitForThreadpoolTimerCallbacks");
}

void WINAPI p_CloseThreadpoolTimer(PTP_TIMER t) noexcept {
    tp_obj_close(reinterpret_cast<PzTpObj*>(t), true, "CloseThreadpoolTimer");
}

PTP_WAIT WINAPI p_CreateThreadpoolWait(PTP_WAIT_CALLBACK cb, PVOID ctx, PTP_CALLBACK_ENVIRON env) noexcept {
    return reinterpret_cast<PTP_WAIT>(
        tp_obj_create(false, reinterpret_cast<void*>(cb), ctx, env, "CreateThreadpoolWait"));
}

void WINAPI p_SetThreadpoolWait(PTP_WAIT w, HANDLE h, PFILETIME timeout) noexcept {
    auto* const o = reinterpret_cast<PzTpObj*>(w);
    bool member = false;
    {
        std::lock_guard lock{w32().m};
        member = tp_obj_member(o, false);
    }
    if (!member) {
        refuse_tp_obj("SetThreadpoolWait", w, false);
    }
    // A foreign handle is refused (recorded) and the wait is not armed.
    const bool admitted = (h != nullptr) && is_real_guest_handle(admit("SetThreadpoolWait", h));
    bool start = false;
    {
        std::lock_guard lock{w32().m};
        member = tp_obj_member(o, false);  // again: another guest thread may have closed it meanwhile
        if (member) {
            start = admitted ? tp_obj_arm_locked(o, true, tp_deadline(timeout), 0u, h)
                             : tp_obj_arm_locked(o, false, kNoDeadline, 0u, nullptr);
        }
    }
    if (!member) {
        refuse_tp_obj("SetThreadpoolWait", w, false);
    }
    if (start) {
        tp_obj_start_worker(o, "SetThreadpoolWait");
    }
}

void WINAPI p_WaitForThreadpoolWaitCallbacks(PTP_WAIT w, BOOL cancel) noexcept {
    tp_obj_wait_callbacks(reinterpret_cast<PzTpObj*>(w), cancel, false, "WaitForThreadpoolWaitCallbacks");
}

void WINAPI p_CloseThreadpoolWait(PTP_WAIT w) noexcept {
    tp_obj_close(reinterpret_cast<PzTpObj*>(w), false, "CloseThreadpoolWait");
}

// ---- ADVAPI32 registry: a guest-private view ------------------------------------------------------------------
// msvcp140_atomic_wait.dll reads one value (measured: its only registry strings): the leap-second
// table HKLM\SYSTEM\CurrentControlSet\Control\LeapSecondInformation\LeapSeconds. The guest's view
// holds that key with the value measured on this machine (REG_BINARY, 0 bytes: no leap seconds);
// it is never read from the host registry. Any other key is refused (recorded).

namespace {

constexpr std::wstring_view kLeapKey = L"SYSTEM\\CurrentControlSet\\Control\\LeapSecondInformation";
constexpr std::wstring_view kLeapValue = L"LeapSeconds";
constexpr std::uintptr_t kGuestKeyBase = 0x505A'5245'0000'0000u;  // never a kernel handle value

bool wiequal(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto l = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c; };
        if (l(a[i]) != l(b[i])) {
            return false;
        }
    }
    return true;
}

bool guest_key(HKEY k) noexcept {
    std::lock_guard lock{w32().m};
    return w32().reg_keys.contains(reinterpret_cast<std::uintptr_t>(k));
}

}  // namespace

LSTATUS WINAPI p_RegOpenKeyExW(HKEY root, LPCWSTR sub, DWORD, REGSAM sam, PHKEY out) noexcept {
    if (out == nullptr) {
        return ERROR_INVALID_PARAMETER;
    }
    *out = nullptr;
    constexpr REGSAM kWrite = KEY_SET_VALUE | KEY_CREATE_SUB_KEY | KEY_CREATE_LINK | WRITE_DAC | WRITE_OWNER | DELETE;
    if (root == HKEY_LOCAL_MACHINE && sub != nullptr && wiequal(sub, kLeapKey) && (sam & kWrite) == 0u) {
        std::lock_guard lock{w32().m};
        try {
            const std::uintptr_t k = kGuestKeyBase + (++w32().next_key) * 4u;
            w32().reg_keys.insert(k);
            *out = reinterpret_cast<HKEY>(k);
            return ERROR_SUCCESS;
        } catch (...) {
            return ERROR_NOT_ENOUGH_MEMORY;
        }
    }
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        try {
            rt->record_refusal("RegOpenKeyExW", "registry key outside the guest-private view: " +
                                                    narrow_utf8(sub != nullptr ? sub : L""));
        } catch (...) {
        }
    }
    return ERROR_ACCESS_DENIED;
}

LSTATUS WINAPI p_RegQueryValueExW(HKEY key, LPCWSTR name, LPDWORD reserved, LPDWORD type, LPBYTE data,
                                  LPDWORD size) noexcept {
    if (!guest_key(key)) {
        refuse_foreign_handle("RegQueryValueExW", reinterpret_cast<HANDLE>(key));
        return ERROR_INVALID_HANDLE;
    }
    if (reserved != nullptr || (data != nullptr && size == nullptr)) {
        return ERROR_INVALID_PARAMETER;
    }
    if (name == nullptr || !wiequal(name, kLeapValue)) {
        return ERROR_FILE_NOT_FOUND;  // measured for a value the key does not hold
    }
    if (type != nullptr) {
        *type = REG_BINARY;
    }
    if (size != nullptr) {
        *size = 0u;
    }
    return ERROR_SUCCESS;
}

// The predefined keys (HKEY_CLASSES_ROOT .. HKEY_CURRENT_USER_LOCAL_SETTINGS, HKEY_PERFORMANCE_TEXT,
// HKEY_PERFORMANCE_NLSTEXT: sign-extended 0x8000000x values). Closing one succeeds natively and changes
// nothing (measured, V3A-7); no other value is a predefined key.
bool predefined_key(HKEY key) noexcept {
    const auto v = reinterpret_cast<std::uintptr_t>(key);
    constexpr std::uintptr_t kBase = static_cast<std::uintptr_t>(static_cast<std::intptr_t>(static_cast<LONG>(0x80000000u)));
    return (v >= kBase && v <= kBase + 7u) || v == kBase + 0x50u || v == kBase + 0x60u;
}

LSTATUS WINAPI p_RegCloseKey(HKEY key) noexcept {
    if (predefined_key(key)) {
        return ERROR_SUCCESS;
    }
    {
        std::lock_guard lock{w32().m};
        if (w32().reg_keys.erase(reinterpret_cast<std::uintptr_t>(key)) != 0u) {
            return ERROR_SUCCESS;
        }
    }
    refuse_foreign_handle("RegCloseKey", reinterpret_cast<HANDLE>(key));
    return ERROR_INVALID_HANDLE;  // measured for a key value that is not open
}

// ---- App-model policy (ucrtbase probes api-ms-win-appmodel-runtime-l1-1-2) ------------------------------------
// The guest is an unpackaged desktop process: the answers measured natively for one on this machine
// (termination ExitProcess, no thread initialization, developer diagnostics ShowUI, ClassicDesktop).
// Only the token pseudo handles name the guest's own token; any other value is refused as natively
// (STATUS_INVALID_HANDLE, measured) and recorded.

namespace {

constexpr LONG kStatusInvalidHandle = static_cast<LONG>(0xC0000008u);

template <typename T>
LONG app_policy(std::string_view what, HANDLE token, T* out, T value) noexcept {
    const auto t = reinterpret_cast<std::intptr_t>(token);
    if (t != -4 && t != -5 && t != -6) {  // GetCurrentProcessToken / ThreadToken / ThreadEffectiveToken
        refuse_foreign_handle(what, token);
        return kStatusInvalidHandle;
    }
    if (out == nullptr) {
        return ERROR_INVALID_PARAMETER;
    }
    *out = value;
    return ERROR_SUCCESS;
}

}  // namespace

LONG WINAPI p_AppPolicyGetProcessTerminationMethod(HANDLE token, int* out) noexcept {
    return app_policy("AppPolicyGetProcessTerminationMethod", token, out, 0);  // ExitProcess
}
LONG WINAPI p_AppPolicyGetThreadInitializationType(HANDLE token, int* out) noexcept {
    return app_policy("AppPolicyGetThreadInitializationType", token, out, 0);  // None
}
LONG WINAPI p_AppPolicyGetShowDeveloperDiagnostic(HANDLE token, int* out) noexcept {
    return app_policy("AppPolicyGetShowDeveloperDiagnostic", token, out, 1);  // ShowUI
}
LONG WINAPI p_AppPolicyGetWindowingModel(HANDLE token, int* out) noexcept {
    return app_policy("AppPolicyGetWindowingModel", token, out, 2);  // ClassicDesktop
}

// ---- The policy table --------------------------------------------------------------------------------------------
// Every import the blanket fallback used to bind, and every run-time lookup the runtime makes that was
// refused, has one explicit disposition here with its reason.

namespace {

struct PolicyEntry {
    std::string_view module;  // registry DLL
    std::string_view name;
    std::uintptr_t fn;        // Interposed: the function; HostForwarded: 0 (resolved from the host)
    std::uintptr_t Win32State::*prev;  // binding the wrapper delegates to (captured before registering)
    std::string_view reason;
};

constexpr std::string_view kK32 = "KERNEL32.dll";
constexpr std::string_view kAdv = "ADVAPI32.dll";
constexpr std::string_view kAppModel = "api-ms-win-appmodel-runtime-l1-1-2.dll";

const std::vector<PolicyEntry>& interposed_policy() {
    static const std::vector<PolicyEntry> k = {
        {kK32, "CreateFileW", fp(&p_CreateFileW), &Win32State::prev_create_file_w,
         "opens in the guest's sandbox; the guest owns a real read-only handle"},
        {kK32, "CreateFileA", fp(&p_CreateFileA), nullptr, "as CreateFileW"},
        {kK32, "SetFilePointerEx", fp(&p_SetFilePointerEx), &Win32State::prev_set_file_pointer_ex, "handle provenance"},
        {kK32, "GetFileSizeEx", fp(&p_GetFileSizeEx), &Win32State::prev_get_file_size_ex, "handle provenance"},
        {kK32, "SetEvent", fp(&p_SetEvent), &Win32State::prev_set_event, "handle provenance"},
        {kK32, "ResetEvent", fp(&p_ResetEvent), &Win32State::prev_reset_event, "handle provenance"},
        {kK32, "PeekNamedPipe", fp(&p_PeekNamedPipe), nullptr, "handle provenance"},
        {kK32, "ResumeThread", fp(&p_ResumeThread), nullptr,
         "handle provenance: the guest's own threads only; starts CREATE_SUSPENDED threads"},
        {kK32, "SuspendThread", fp(&p_SuspendThread), nullptr,
         "handle provenance: the guest's own threads only; every thread it suspended is resumed when its exit is "
         "signalled"},
        {kK32, "GetThreadContext", fp(&p_GetThreadContext), nullptr, "handle provenance: the guest's own threads only"},
        {kK32, "GetThreadPriority", fp(&p_GetThreadPriority), nullptr, "handle provenance"},
        {kK32, "SetThreadPriority", fp(&p_SetThreadPriority), nullptr, "handle provenance: the guest's own threads only"},
        {kK32, "GetThreadTimes", fp(&p_GetThreadTimes), nullptr, "handle provenance"},
        {kK32, "GetThreadGroupAffinity", fp(&p_GetThreadGroupAffinity), nullptr, "handle provenance"},
        {kK32, "SetThreadGroupAffinity", fp(&p_SetThreadGroupAffinity), nullptr, "handle provenance: own threads only"},
        {kK32, "SignalObjectAndWait", fp(&p_SignalObjectAndWait), nullptr, "handle provenance; cancellable wait"},
        {kK32, "AreFileApisANSI", fp(&p_AreFileApisANSI), nullptr, "process-wide file-API code page: guest view ANSI"},
        {kK32, "GetConsoleCP", fp(&p_GetConsoleCP), nullptr, "process-wide console code page: snapshot at guest start"},
        {kK32, "GetConsoleOutputCP", fp(&p_GetConsoleOutputCP), nullptr, "as GetConsoleCP"},
        {kK32, "GetProcessAffinityMask", fp(&p_GetProcessAffinityMask), nullptr,
         "process affinity: snapshot at guest start, own process only"},
        {kK32, "SetProcessAffinityMask", fp(&p_SetProcessAffinityMask), nullptr,
         "changes the host process's affinity: call-time refusal"},
        {kK32, "Beep", fp(&p_Beep), nullptr, "host sound device: call-time refusal"},
        {kK32, "FlsGetValue2", fp(&p_FlsGetValue2), nullptr, "the guest's own FLS slots"},
        {kK32, "GetTempPath2W", fp(&p_GetTempPath2W), nullptr, "guest temporary directory = package root"},
        {kK32, "FormatMessageA", fp(&p_FormatMessageA), nullptr,
         "system/string messages; allocated buffers tracked per guest; module tables refused"},
        {kK32, "LocalFree", fp(&p_LocalFree), nullptr, "frees only buffers FormatMessageA allocated for the guest"},
        {kK32, "VirtualAlloc", fp(&p_VirtualAlloc), nullptr,
         "native semantics on the guest's own reservations (tracked, limited, released at teardown); "
         "executable protections refused"},
        {kK32, "VirtualFree", fp(&p_VirtualFree), nullptr, "the guest's own reservations only"},
        {kK32, "VirtualQuery", fp(&p_VirtualQuery), nullptr,
         "guest memory (reservations, images as MEM_IMAGE, stack, heap) and free address space"},
        {kK32, "VirtualProtect", fp(&p_VirtualProtect), nullptr,
         "the guest's own memory; image code never becomes writable"},
        {kK32, "SetThreadStackGuarantee", fp(&p_SetThreadStackGuarantee), nullptr,
         "the calling thread's own guarantee (_resetstkoflw): queried anywhere, changed on guest threads only"},
        {kK32, "WaitOnAddress", fp(&p_WaitOnAddress), nullptr, "blocking: cancellable slices"},
        {kK32, "CreateThreadpoolTimer", fp(&p_CreateThreadpoolTimer), nullptr, "timer callbacks on guest threads"},
        {kK32, "SetThreadpoolTimer", fp(&p_SetThreadpoolTimer), nullptr, "as CreateThreadpoolTimer"},
        {kK32, "WaitForThreadpoolTimerCallbacks", fp(&p_WaitForThreadpoolTimerCallbacks), nullptr, "cancellable wait"},
        {kK32, "CloseThreadpoolTimer", fp(&p_CloseThreadpoolTimer), nullptr, "as CreateThreadpoolTimer"},
        {kK32, "CreateThreadpoolWait", fp(&p_CreateThreadpoolWait), nullptr, "wait callbacks on guest threads"},
        {kK32, "SetThreadpoolWait", fp(&p_SetThreadpoolWait), nullptr, "handle provenance; cancellable wait"},
        {kK32, "WaitForThreadpoolWaitCallbacks", fp(&p_WaitForThreadpoolWaitCallbacks), nullptr, "cancellable wait"},
        {kK32, "CloseThreadpoolWait", fp(&p_CloseThreadpoolWait), nullptr, "as CreateThreadpoolWait"},
        {kAdv, "RegOpenKeyExW", fp(&p_RegOpenKeyExW), nullptr, "guest-private registry view (leap-second key only)"},
        {kAdv, "RegQueryValueExW", fp(&p_RegQueryValueExW), nullptr, "guest-private registry view"},
        {kAdv, "RegCloseKey", fp(&p_RegCloseKey), nullptr, "guest-private registry view"},
        {kAppModel, "AppPolicyGetProcessTerminationMethod", fp(&p_AppPolicyGetProcessTerminationMethod), nullptr,
         "process token policy: measured desktop answer"},
        {kAppModel, "AppPolicyGetThreadInitializationType", fp(&p_AppPolicyGetThreadInitializationType), nullptr,
         "as above"},
        {kAppModel, "AppPolicyGetShowDeveloperDiagnostic", fp(&p_AppPolicyGetShowDeveloperDiagnostic), nullptr,
         "as above"},
        {kAppModel, "AppPolicyGetWindowingModel", fp(&p_AppPolicyGetWindowingModel), nullptr, "as above"},
    };
    return k;
}

// HostForwarded in private mode: stateless, or touching only memory the guest passes.
struct ForwardEntry {
    std::string_view module;
    std::string_view name;
    std::string_view reason;
};
constexpr ForwardEntry kHostForwarded[] = {
    {kK32, "EnumSystemLocalesW", "locale enumeration (stateless; callback runs on the calling thread)"},
    {kK32, "EnumSystemLocalesEx", "as EnumSystemLocalesW"},
    {kK32, "GetDateFormatW", "formatting into guest memory"},
    {kK32, "GetDateFormatEx", "formatting into guest memory"},
    {kK32, "GetTimeFormatW", "formatting into guest memory"},
    {kK32, "GetTimeFormatEx", "formatting into guest memory"},
    {kK32, "GetCurrentProcessorNumberEx", "stateless query"},
    {kK32, "GetLogicalProcessorInformationEx", "stateless query into guest memory"},
    {kK32, "GetNumaHighestNodeNumber", "stateless query"},
    {kK32, "IsThreadAFiber", "query of the calling thread"},
    {kK32, "TzSpecificLocalTimeToSystemTime", "conversion of guest memory"},
    {kK32, "VerSetConditionMask", "pure computation"},
    {kK32, "VerifyVersionInfoW", "stateless query"},
    {kK32, "WakeByAddressAll", "wakes waiters on a guest address"},
    {kK32, "WakeByAddressSingle", "wakes a waiter on a guest address"},
    {kAdv, "SystemFunction036", "random bytes into guest memory (rand_s)"},
};

core::Result<core::HostVirtAddr> reject_advapi32(GuestRuntime& rt, const exec::ModuleImportRequest& req) {
    rt.record_import(kProviderPrivate, req.module_name, req.symbol_name, req.ordinal, req.by_ordinal,
                     ImportDisposition::Rejected, 0u);
    return std::unexpected(core::Error::make(core::ErrorCategory::UnsupportedFeature,
                                             "ADVAPI32 import not served to private-runtime guests"));
}

}  // namespace

bool install_private_import_policy(GuestRuntime& rt, exec::HostImportRegistry& reg) noexcept {
    try {
        (void)suspend_apis();  // resolved here, never under SuspendLock (X12)
        (void)now_us();        // its clock frequency too
        {
            SuspendLock lock;
            susp().exit_resumed = false;  // a new guest: its threads may be suspended until its exit
            susp().exit_resumed_threads = 0u;
            reset_safepoint_notes(susp());
        }
        rt.on_exit_signalled = &resume_guest_threads_at_exit;
        Win32State& s = w32();
        {
            std::lock_guard lock{s.m};
            s.console_cp = ::GetConsoleCP();
            s.console_output_cp = ::GetConsoleOutputCP();
            if (::GetProcessAffinityMask(::GetCurrentProcess(), &s.process_affinity, &s.system_affinity) == FALSE) {
                s.process_affinity = 0u;
                s.system_affinity = 0u;
            }
        }
        const auto attribute = [&](std::uintptr_t addr, ImportDisposition d) {
            std::lock_guard lock{rt.mutex};
            rt.address_dispositions[addr] = {d, std::string{kProviderPrivate}};
        };
        // The runtime's own overrides (registered before this call) are attributed too, so api-set
        // imports that re-resolve through KERNEL32 report them correctly.
        for (const auto& o : overrides()) {
            attribute(o.fn, ImportDisposition::Interposed);
        }
        for (const auto& e : interposed_policy()) {
            if (e.prev != nullptr) {
                const auto r = reg.resolve(e.module, e.name);
                std::lock_guard lock{s.m};
                s.*(e.prev) = r.has_value() ? static_cast<std::uintptr_t>(r->value()) : 0u;
            }
            const bool k32 = e.module == kK32;
            for (const std::string_view mod : {e.module, k32 ? std::string_view{"KERNELBASE.dll"} : std::string_view{}}) {
                if (mod.empty()) {
                    continue;
                }
                if (!reg.register_symbol(mod, e.name, core::HostVirtAddr{e.fn}).has_value()) {
                    return false;
                }
                rt.record_import(kProviderPrivate, mod, e.name, 0u, false, ImportDisposition::Interposed, e.fn);
            }
            attribute(e.fn, ImportDisposition::Interposed);
        }
        const HMODULE kernel32 = ::GetModuleHandleW(L"kernel32.dll");
        const HMODULE kernelbase = ::GetModuleHandleW(L"kernelbase.dll");
        for (const auto& e : kHostForwarded) {
            const std::string n{e.name};
            FARPROC p = nullptr;
            if (e.module == kAdv) {
                if (HMODULE a = ::GetModuleHandleW(L"advapi32.dll"); a != nullptr) {
                    p = ::GetProcAddress(a, n.c_str());
                }
            } else {
                p = (kernel32 != nullptr) ? ::GetProcAddress(kernel32, n.c_str()) : nullptr;
                if (p == nullptr && kernelbase != nullptr) {
                    p = ::GetProcAddress(kernelbase, n.c_str());
                }
            }
            if (p == nullptr) {
                continue;  // not exported by this host: the import stays Rejected
            }
            const auto addr = reinterpret_cast<std::uintptr_t>(p);
            const bool k32 = e.module == kK32;
            for (const std::string_view mod : {e.module, k32 ? std::string_view{"KERNELBASE.dll"} : std::string_view{}}) {
                if (mod.empty()) {
                    continue;
                }
                if (!reg.register_symbol(mod, e.name, core::HostVirtAddr{addr}).has_value()) {
                    return false;
                }
                rt.record_import(kProviderPrivate, mod, e.name, 0u, false, ImportDisposition::HostForwarded, addr);
            }
            attribute(addr, ImportDisposition::HostForwarded);
        }
        // The guest's console physical pages, for xmem.dll (guest_physical_memory.hpp): registry-only, no import
        // record (no DLL of that name exists to import from).
        {
            namespace gpm = guest_physical_memory;
            const std::pair<std::string_view, std::uintptr_t> phys[] = {
                {gpm::kReserve, reinterpret_cast<std::uintptr_t>(static_cast<gpm::ReserveFn>(&pm_reserve))},
                {gpm::kAllocate, reinterpret_cast<std::uintptr_t>(static_cast<gpm::AllocateFn>(&pm_allocate))},
                {gpm::kFree, reinterpret_cast<std::uintptr_t>(static_cast<gpm::FreeFn>(&pm_free))},
                {gpm::kMap, reinterpret_cast<std::uintptr_t>(static_cast<gpm::MapFn>(&pm_map))},
                {gpm::kMapScatter, reinterpret_cast<std::uintptr_t>(static_cast<gpm::MapScatterFn>(&pm_map_scatter))},
            };
            for (const auto& [name, addr] : phys) {
                if (!reg.register_symbol(gpm::kModule, name, core::HostVirtAddr{addr}).has_value()) {
                    return false;
                }
            }
        }
        // Every other ADVAPI32 import is Rejected (the load of the importing module fails visibly).
        GuestRuntime* const prt = &rt;
        if (!reg.register_module_resolver("ADVAPI32.dll", exec::ModuleResolverMatch::ExactName,
                                          [prt](const exec::ModuleImportRequest& req) { return reject_advapi32(*prt, req); })
                 .has_value()) {
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

void release_private_win32_state() noexcept {
    Win32State& s = w32();
    std::vector<PzTpObj*> objs;
    std::array<HMODULE, kVirtualModuleCount> mods{};
    std::vector<void*> bufs;
    std::vector<PzSuspendedStart*> never_started;
    std::vector<HANDLE> suspended_threads;
    bool reserved = false;
    try {
        // Allocated before SuspendLock is taken (X12: nothing allocates under it).
        never_started.reserve(kSuspendTableSlots);
        suspended_threads.reserve(kSuspendTableSlots);
        reserved = true;
    } catch (...) {
        // Out of memory: the records and handles are leaked (every guest thread has ended).
    }
    {
        SuspendLock lock;
        SuspendState& ss = susp();
        if (reserved) {
            for (std::size_t i = 0; i < ss.not_started_count; ++i) {
                never_started.push_back(ss.not_started[i].rec);
            }
            for (std::size_t i = 0; i < ss.thread_count; ++i) {
                suspended_threads.push_back(ss.threads[i].h);
            }
        }
        ss.not_started.fill(NotStartedRecord{});
        ss.not_started_count = 0u;
        ss.threads.fill(RememberedThread{});
        ss.thread_count = 0u;
        ss.self_pending.fill(SelfPendingRecord{});
        ss.self_pending_count = 0u;
        ss.exit_resumed_threads = 0u;
        reset_safepoint_notes(ss);
    }
    for (HANDLE h : suspended_threads) {
        (void)::CloseHandle(h);
    }
    std::map<std::uintptr_t, std::size_t> reservations;
    std::map<std::uintptr_t, Win32State::PhysRange> phys_ranges;
    std::map<std::uint64_t, Win32State::PhysSection> phys_sections;
    std::map<std::uintptr_t, void*> host_views;
    {
        std::lock_guard vlock{s.vm};
        std::lock_guard lock{s.m};
        reservations.swap(s.vregions);
        phys_ranges.swap(s.pranges);
        phys_sections.swap(s.psections);
        s.ppages.clear();
        s.next_section = 0u;
        s.next_page = 0u;
        s.vreserved = 0u;
        s.observer.store(nullptr, std::memory_order_release);  // the registration ends with the guest process
        std::lock_guard clock{s.cm};
        s.claims.clear();
        s.claim_runs.store(0u, std::memory_order_release);
        s.pviews.clear();
        s.pview_of.clear();
        host_views.swap(s.hviews);
    }
    for (const auto& [at, view] : host_views) {
        (void)at;
        (void)::UnmapViewOfFile(view);  // a provider's host-only views end with the guest process
    }
    for (const auto& [base, size] : reservations) {
        // Every guest thread has stopped (a quarantined guest never gets here: its memory stays).
        (void)size;
        (void)::VirtualFree(reinterpret_cast<void*>(base), 0, MEM_RELEASE);
    }
    for (const auto& [base, range] : phys_ranges) {
        release_phys_range(base, range.size);
    }
    for (const auto& [id, section] : phys_sections) {
        (void)id;
        (void)::CloseHandle(section.handle);
    }
    {
        std::lock_guard lock{s.m};
        try {
            objs.assign(s.tp_objs.begin(), s.tp_objs.end());
            bufs.assign(s.fm_buffers.begin(), s.fm_buffers.end());
        } catch (...) {
        }
        s.tp_objs.clear();
        s.fm_buffers.clear();
        s.unwind_pages.clear();
        s.reg_keys.clear();
        s.next_key = 0u;
        retired_tp_objs().clear();
        mods = s.vmods;
        s.vmods = {};
        s.prev_create_file_w = 0u;
        s.prev_set_event = 0u;
        s.prev_reset_event = 0u;
        s.prev_set_file_pointer_ex = 0u;
        s.prev_get_file_size_ex = 0u;
    }
    release_private_sync_state();
    for (PzSuspendedStart* rec : never_started) {  // their threads ended in the start wait
        (void)::CloseHandle(rec->go);
        delete rec;
    }
    for (PzTpObj* o : objs) {  // every guest thread has stopped: no worker uses them
        if (o->wake != nullptr) {
            (void)::CloseHandle(o->wake);
        }
        if (o->idle != nullptr) {
            (void)::CloseHandle(o->idle);
        }
        delete o;
    }
    for (void* p : bufs) {
        (void)::LocalFree(p);
    }
    for (HMODULE h : mods) {
        if (h != nullptr) {
            (void)::FreeLibrary(h);
        }
    }
}

// ---- Override table ---------------------------------------------------------------------------------------------------

const std::vector<Override>& overrides() {
    static const std::vector<Override> k = {
        // per-guest heap
        {"GetProcessHeap", fp(&p_GetProcessHeap)},
        {"HeapAlloc", fp(&p_HeapAlloc)},
        {"HeapReAlloc", fp(&p_HeapReAlloc)},
        {"HeapFree", fp(&p_HeapFree)},
        {"HeapSize", fp(&p_HeapSize)},
        {"HeapValidate", fp(&p_HeapValidate)},
        {"HeapCompact", fp(&p_HeapCompact)},
        {"HeapWalk", fp(&p_HeapWalk)},
        {"HeapQueryInformation", fp(&p_HeapQueryInformation)},
        // guest standard handles and guest-owned real handles
        {"GetStdHandle", fp(&p_GetStdHandle)},
        {"SetStdHandle", fp(&p_SetStdHandle)},
        {"WriteFile", fp(&p_WriteFile)},
        {"ReadFile", fp(&p_ReadFile)},
        {"GetFileType", fp(&p_GetFileType)},
        {"CloseHandle", fp(&p_CloseHandle)},
        {"DuplicateHandle", fp(&p_DuplicateHandle)},
        {"GetConsoleMode", fp(&p_GetConsoleMode)},
        {"SetConsoleMode", fp(&p_SetConsoleMode)},
        {"WriteConsoleW", fp(&p_WriteConsoleW)},
        {"ReadConsoleW", fp(&p_ReadConsoleW)},
        {"ReadConsoleInputW", fp(&p_ReadConsoleInputW)},
        {"PeekConsoleInputA", fp(&p_PeekConsoleInputA)},
        {"GetNumberOfConsoleInputEvents", fp(&p_GetNumberOfConsoleInputEvents)},
        {"FlushFileBuffers", fp(&p_FlushFileBuffers)},
        {"GetFileInformationByHandle", fp(&p_GetFileInformationByHandle)},
        {"GetFileInformationByHandleEx", fp(&p_GetFileInformationByHandleEx)},
        // process-global state kept per guest
        {"SetConsoleCtrlHandler", fp(&p_SetConsoleCtrlHandler)},
        {"SetErrorMode", fp(&p_SetErrorMode)},
        {"IsProcessorFeaturePresent", fp(&p_IsProcessorFeaturePresent)},
        {"RtlPcToFileHeader", fp(&p_RtlPcToFileHeader)},
        // fast-fail fallback of the runtime
        {"SetUnhandledExceptionFilter", fp(&p_SetUnhandledExceptionFilter)},
        {"UnhandledExceptionFilter", fp(&p_UnhandledExceptionFilter)},
        {"TerminateProcess", fp(&p_TerminateProcess)},
        // exit / module identity
        {"FreeLibraryAndExitThread", fp(&p_FreeLibraryAndExitThread)},
        {"DisableThreadLibraryCalls", fp(&p_DisableThreadLibraryCalls)},
        {"GetModuleHandleW", fp(&p_GetModuleHandleW)},
        {"GetModuleHandleA", fp(&p_GetModuleHandleA)},
        {"GetModuleHandleExW", fp(&p_GetModuleHandleExW)},
        {"GetModuleHandleExA", fp(&p_GetModuleHandleExA)},
        {"GetModuleFileNameW", fp(&p_GetModuleFileNameW)},
        {"GetModuleFileNameA", fp(&p_GetModuleFileNameA)},
        {"LoadLibraryExW", fp(&p_LoadLibraryExW)},
        {"LoadLibraryW", fp(&p_LoadLibraryW)},
        {"LoadLibraryExA", fp(&p_LoadLibraryExA)},
        {"LoadLibraryA", fp(&p_LoadLibraryA)},
        {"FreeLibrary", fp(&p_FreeLibrary)},
        {"GetProcAddress", fp(&p_GetProcAddress)},
        // file system: refused writes, virtualized queries
        {"CreateDirectoryW", fp(&p_CreateDirectoryW)},
        {"RemoveDirectoryW", fp(&p_RemoveDirectoryW)},
        {"DeleteFileW", fp(&p_DeleteFileW)},
        {"MoveFileExW", fp(&p_MoveFileExW)},
        {"SetFileAttributesW", fp(&p_SetFileAttributesW)},
        {"SetFileTime", fp(&p_SetFileTime)},
        {"SetEndOfFile", fp(&p_SetEndOfFile)},
        {"LockFileEx", fp(&p_LockFileEx)},
        {"UnlockFileEx", fp(&p_UnlockFileEx)},
        {"CreatePipe", fp(&p_CreatePipe)},
        {"CreateProcessW", fp(&p_CreateProcessW)},
        {"GetExitCodeProcess", fp(&p_GetExitCodeProcess)},
        {"SetCurrentDirectoryW", fp(&p_SetCurrentDirectoryW)},
        {"SetLocalTime", fp(&p_SetLocalTime)},
        {"CreateSymbolicLinkW", fp(&p_CreateSymbolicLinkW)},
        {"CreateHardLinkW", fp(&p_CreateHardLinkW)},
        {"CopyFile2", fp(&p_CopyFile2)},
        {"SetFileInformationByHandle", fp(&p_SetFileInformationByHandle)},
        {"GetDiskFreeSpaceW", fp(&p_GetDiskFreeSpaceW)},
        {"GetDiskFreeSpaceExW", fp(&p_GetDiskFreeSpaceExW)},
        {"GetTempPathW", fp(&p_GetTempPathW)},
        {"CreateFile2", fp(&p_CreateFile2)},
        {"GetCurrentDirectoryW", fp(&p_GetCurrentDirectoryW)},
        {"GetFullPathNameW", fp(&p_GetFullPathNameW)},
        {"GetDriveTypeW", fp(&p_GetDriveTypeW)},
        {"GetLogicalDrives", fp(&p_GetLogicalDrives)},
        // locks: cancellation points
        {"EnterCriticalSection", fp(&p_EnterCriticalSection)},
        {"AcquireSRWLockExclusive", fp(&p_AcquireSRWLockExclusive)},
        {"AcquireSRWLockShared", fp(&p_AcquireSRWLockShared)},
        // releases and (re-)initialisation wake the contended waiters of the address (X8)
        {"LeaveCriticalSection", fp(&p_LeaveCriticalSection)},
        {"ReleaseSRWLockExclusive", fp(&p_ReleaseSRWLockExclusive)},
        {"ReleaseSRWLockShared", fp(&p_ReleaseSRWLockShared)},
        {"InitializeCriticalSection", fp(&p_InitializeCriticalSection)},
        {"InitializeCriticalSectionAndSpinCount", fp(&p_InitializeCriticalSectionAndSpinCount)},
        {"InitializeCriticalSectionEx", fp(&p_InitializeCriticalSectionEx)},
        {"InitializeSRWLock", fp(&p_InitializeSRWLock)},
        // thread pool work -> guest threads
        {"CreateThreadpoolWork", fp(&p_CreateThreadpoolWork)},
        {"SubmitThreadpoolWork", fp(&p_SubmitThreadpoolWork)},
        {"WaitForThreadpoolWorkCallbacks", fp(&p_WaitForThreadpoolWorkCallbacks)},
        {"CloseThreadpoolWork", fp(&p_CloseThreadpoolWork)},
        {"FreeLibraryWhenCallbackReturns", fp(&p_FreeLibraryWhenCallbackReturns)},
        {"TrySubmitThreadpoolCallback", fp(&p_TrySubmitThreadpoolCallback)},
        {"InitOnceInitialize", fp(&p_InitOnceInitialize)},
        {"InitOnceBeginInitialize", fp(&p_InitOnceBeginInitialize)},
        {"InitOnceComplete", fp(&p_InitOnceComplete)},
        {"InitOnceExecuteOnce", fp(&p_InitOnceExecuteOnce)},
    };
    return k;
}

}  // namespace pz::abi::detail::priv

// ---- The guest memory observer and the guest-memory services (guest_memory_observation.hpp) -------------------
namespace pz::abi::detail {

core::Status set_guest_memory_observer(GuestMemoryObserver* observer) noexcept {
    std::atomic<GuestMemoryObserver*>& slot = priv::w32().observer;
    if (observer == nullptr) {
        slot.store(nullptr, std::memory_order_release);
        return core::Status{};
    }
    GuestMemoryObserver* expected = nullptr;
    if (!slot.compare_exchange_strong(expected, observer, std::memory_order_acq_rel) && expected != observer) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState,
                                                 "another guest memory observer is registered"));
    }
    return core::Status{};
}

bool prepare_guest_access(const void* p, std::size_t n, GuestMemoryAccess access) noexcept {
    GuestMemoryObserver* const obs = priv::w32().observer.load(std::memory_order_acquire);
    if (obs == nullptr || n == 0u || p == nullptr) {
        return true;
    }
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    return obs->prepare_cpu_access(a, std::min<std::uint64_t>(n, ~std::uintptr_t{0} - a), access);
}

namespace {

// [address, address + size) rounded out to whole 4 KiB pages; false for an empty or overflowing range.
bool page_range(std::uintptr_t address, std::uint64_t size, std::uintptr_t* lo, std::uintptr_t* hi) noexcept {
    if (size == 0u || size > ~std::uintptr_t{0} - address) {
        return false;
    }
    const auto end = priv::page_up(address + static_cast<std::uintptr_t>(size));
    if (!end.has_value()) {
        return false;
    }
    *lo = priv::page_down(address);
    *hi = *end;
    return true;
}

core::Error memory_error(core::ErrorCategory c, const char* what) {
    return core::Error::make(c, what);
}

}  // namespace

core::Status claim_guest_memory(std::uintptr_t address, std::uint64_t size) noexcept {
    std::uintptr_t lo = 0u;
    std::uintptr_t hi = 0u;
    if (!page_range(address, size, &lo, &hi)) {
        return std::unexpected(memory_error(core::ErrorCategory::InvalidArgument, "an empty or overflowing range"));
    }
    priv::Win32State& s = priv::w32();
    std::lock_guard vlock{s.vm};
    // Only the title's own memory - its reservations and its reservations of 64 KiB pages - and committed pages.
    for (std::uintptr_t cur = lo; cur < hi;) {
        MEMORY_BASIC_INFORMATION q{};
        if (::VirtualQuery(reinterpret_cast<const void*>(cur), &q, sizeof(q)) < sizeof(q) || q.RegionSize == 0u) {
            return std::unexpected(memory_error(core::ErrorCategory::InvalidArgument, "not a user-mode address"));
        }
        if (!priv::reservation_at(cur, nullptr, nullptr) && !priv::phys_range_at(cur, nullptr, nullptr)) {
            return std::unexpected(memory_error(core::ErrorCategory::PermissionDenied,
                                                "not memory of a guest VirtualAlloc reservation or of physical pages"));
        }
        if (q.State != MEM_COMMIT) {
            return std::unexpected(memory_error(core::ErrorCategory::InvalidArgument, "pages not committed or mapped"));
        }
        cur = reinterpret_cast<std::uintptr_t>(q.BaseAddress) + q.RegionSize;
    }
    std::lock_guard lock{s.cm};
    auto& c = s.claims;
    try {
        // The pages not claimed yet take their current host protection as the title's.
        for (std::uintptr_t cur = lo; cur < hi;) {
            if (const auto run = priv::claim_at(cur); run != c.end()) {
                cur = run->second.end;
                continue;
            }
            const auto next = c.lower_bound(cur);
            MEMORY_BASIC_INFORMATION q{};
            if (::VirtualQuery(reinterpret_cast<const void*>(cur), &q, sizeof(q)) < sizeof(q) || q.RegionSize == 0u) {
                break;  // checked above under vm: not reached
            }
            std::uintptr_t stop = std::min(hi, reinterpret_cast<std::uintptr_t>(q.BaseAddress) + q.RegionSize);
            if (next != c.end()) {
                stop = std::min(stop, next->first);
            }
            c.emplace_hint(next, cur, priv::Win32State::ClaimRun{stop, q.Protect});
            cur = stop;
        }
    } catch (...) {
        priv::claims_changed();
        return std::unexpected(memory_error(core::ErrorCategory::OutOfMemory,
                                            "out of memory claiming guest memory (the pages claimed so far stay so)"));
    }
    priv::claims_changed();
    return core::Status{};
}

core::Status unclaim_guest_memory(std::uintptr_t address, std::uint64_t size) noexcept {
    std::uintptr_t lo = 0u;
    std::uintptr_t hi = 0u;
    if (!page_range(address, size, &lo, &hi)) {
        return std::unexpected(memory_error(core::ErrorCategory::InvalidArgument, "an empty or overflowing range"));
    }
    priv::Win32State& s = priv::w32();
    std::lock_guard lock{s.cm};  // not vm: an observer's fault path calls this
    if (!priv::drop_claims(lo, hi, /*restore=*/true)) {
        return std::unexpected(memory_error(core::ErrorCategory::OutOfMemory,
                                            "out of memory unclaiming guest memory (nothing changed)"));
    }
    return core::Status{};
}

core::Status guest_memory_backing(std::uintptr_t address, std::uint64_t size,
                                  std::vector<GuestBackingPage>& pages) noexcept {
    std::uintptr_t lo = 0u;
    std::uintptr_t hi = 0u;
    if (!page_range(address, size, &lo, &hi)) {
        return std::unexpected(memory_error(core::ErrorCategory::InvalidArgument, "an empty or overflowing range"));
    }
    pages.clear();
    try {
        pages.reserve((hi - lo) / kGuestMemoryPage);
    } catch (...) {
        return std::unexpected(memory_error(core::ErrorCategory::OutOfMemory, "out of memory listing the backing"));
    }
    priv::Win32State& s = priv::w32();
    std::lock_guard vlock{s.vm};
    std::lock_guard lock{s.cm};
    for (std::uintptr_t cur = lo; cur < hi; cur += kGuestMemoryPage) {
        GuestBackingPage b{};
        std::uintptr_t base = 0u;
        if (priv::reservation_at(cur, &base, nullptr)) {
            b = GuestBackingPage{base, cur - base};
        } else if (priv::phys_range_at(cur, nullptr, nullptr)) {
            const std::uintptr_t within = cur & (priv::kPhysPage - 1u);
            if (const auto v = s.pviews.find(cur - within); v != s.pviews.end()) {
                b = GuestBackingPage{kGuestPhysicalBacking | v->second.section,
                                     v->second.index * priv::kPhysPage + within};
            }
        }
        pages.push_back(b);  // reserved: does not throw
    }
    return core::Status{};
}

core::Status guest_memory_views(const GuestBackingPage& page, std::vector<std::uintptr_t>& addresses) noexcept {
    addresses.clear();
    priv::Win32State& s = priv::w32();
    if ((page.backing & kGuestPhysicalBacking) != 0u) {
        const std::uint64_t section = page.backing & ~kGuestPhysicalBacking;
        const std::uint64_t index = page.offset / priv::kPhysPage;
        const std::uintptr_t within = static_cast<std::uintptr_t>(page.offset % priv::kPhysPage);
        std::lock_guard lock{s.cm};  // not vm: an observer's fault path calls this
        try {
            const auto [first, last] = s.pview_of.equal_range({section, index});
            for (auto v = first; v != last; ++v) {
                addresses.push_back(v->second + within);
            }
        } catch (...) {
            addresses.clear();
            return std::unexpected(memory_error(core::ErrorCategory::OutOfMemory, "out of memory listing the views"));
        }
        std::sort(addresses.begin(), addresses.end());
        return core::Status{};
    }
    if (page.backing == 0u) {
        return core::Status{};
    }
    std::lock_guard vlock{s.vm};
    std::uintptr_t base = 0u;
    std::size_t size = 0u;
    if (priv::reservation_at(static_cast<std::uintptr_t>(page.backing), &base, &size) && base == page.backing &&
        page.offset < size) {
        try {
            addresses.push_back(base + static_cast<std::uintptr_t>(page.offset));
        } catch (...) {
            return std::unexpected(memory_error(core::ErrorCategory::OutOfMemory, "out of memory listing the views"));
        }
    }
    return core::Status{};
}

core::Result<std::uint8_t*> map_guest_host_view(const GuestBackingPage& page, std::uint64_t size) noexcept {
    if ((page.backing & kGuestPhysicalBacking) == 0u || size == 0u) {
        return std::unexpected(memory_error(core::ErrorCategory::InvalidArgument,
                                            "a host view is of a non-empty range of physical pages"));
    }
    const std::uint64_t section = page.backing & ~kGuestPhysicalBacking;
    priv::Win32State& s = priv::w32();
    void* view = nullptr;
    std::uint64_t first = 0u;
    {
        std::lock_guard vlock{s.vm};
        const auto sec = s.psections.find(section);
        if (sec == s.psections.end()) {
            return std::unexpected(memory_error(core::ErrorCategory::InvalidArgument,
                                                "not a section of physical pages with pages not yet freed"));
        }
        const std::uint64_t total = std::uint64_t{sec->second.pages} * priv::kPhysPage;
        if (page.offset >= total || size > total - page.offset) {
            return std::unexpected(memory_error(core::ErrorCategory::InvalidArgument, "a range outside the section"));
        }
        first = page.offset & ~std::uint64_t{priv::kPhysPage - 1u};
        view = ::MapViewOfFile(sec->second.handle, FILE_MAP_READ | FILE_MAP_WRITE, static_cast<DWORD>(first >> 32u),
                               static_cast<DWORD>(first), static_cast<SIZE_T>(page.offset + size - first));
    }
    if (view == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "MapViewOfFile of physical pages",
                                                 ::GetLastError()));
    }
    std::uint8_t* const at = static_cast<std::uint8_t*>(view) + (page.offset - first);
    try {
        std::lock_guard lock{s.cm};
        s.hviews.emplace(reinterpret_cast<std::uintptr_t>(at), view);
    } catch (...) {
        (void)::UnmapViewOfFile(view);
        return std::unexpected(memory_error(core::ErrorCategory::OutOfMemory, "out of memory mapping a host view"));
    }
    return at;
}

core::Status unmap_guest_host_view(std::uint8_t* view) noexcept {
    priv::Win32State& s = priv::w32();
    void* base = nullptr;
    {
        std::lock_guard lock{s.cm};
        const auto it = s.hviews.find(reinterpret_cast<std::uintptr_t>(view));
        if (it == s.hviews.end()) {
            return std::unexpected(memory_error(core::ErrorCategory::InvalidArgument,
                                                "not a host view map_guest_host_view returned"));
        }
        base = it->second;
        s.hviews.erase(it);
    }
    (void)::UnmapViewOfFile(base);
    return core::Status{};
}

core::Status harvest_guest_written_pages(std::uintptr_t address, std::uint64_t size,
                                         std::vector<std::uintptr_t>& written) noexcept {
    std::uintptr_t lo = 0u;
    std::uintptr_t hi = 0u;
    if (!page_range(address, size, &lo, &hi)) {
        return std::unexpected(memory_error(core::ErrorCategory::InvalidArgument, "an empty or overflowing range"));
    }
    written.clear();
    try {
        written.resize((hi - lo) / kGuestMemoryPage);
    } catch (...) {
        return std::unexpected(memory_error(core::ErrorCategory::OutOfMemory, "out of memory harvesting written pages"));
    }
    priv::Win32State& s = priv::w32();
    std::lock_guard vlock{s.vm};  // the reservation stays while the host reads its watch
    std::uintptr_t base = 0u;
    std::size_t reserved = 0u;
    if (!priv::reservation_at(lo, &base, &reserved) || hi - base > reserved) {
        written.clear();
        return std::unexpected(memory_error(core::ErrorCategory::InvalidArgument,
                                            "not a range inside one guest VirtualAlloc reservation"));
    }
    ULONG_PTR count = written.size();
    ULONG granularity = 0u;
    static_assert(sizeof(ULONG_PTR) == sizeof(std::uintptr_t));
    if (::GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<void*>(lo), hi - lo,
                        reinterpret_cast<PVOID*>(written.data()), &count, &granularity) != 0u) {
        const DWORD code = ::GetLastError();
        written.clear();
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument,
                                                 "the reservation is not write-watched (MEM_WRITE_WATCH)", code));
    }
    written.resize(count);  // shrinks: does not throw
    return core::Status{};
}

}  // namespace pz::abi::detail
