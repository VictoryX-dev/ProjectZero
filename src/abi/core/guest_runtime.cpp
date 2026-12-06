// SPDX-License-Identifier: GPL-3.0-or-later
#include "guest_runtime.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <intrin.h>

#include <algorithm>
#include <bitset>
#include <cstring>
#include <limits>
#include <optional>
#include <system_error>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/exec/static_tls.hpp"
#include "pz/exec/win32_shim_internal.hpp"
#include "pz/kernel/handle_table.hpp"
#include "private_runtime.hpp"
#include "private_internal.hpp"  // V3B-2: run_exit_owner_phase

namespace pz::abi::detail {

namespace {

thread_local GuestRuntime* t_runtime = nullptr;
thread_local bool t_is_guest_main = false;
// X8 (V3B-14): this thread is inside the loader's DLL_THREAD_DETACH notifications - the static-TLS callbacks
// (thread_local destructors included) and DllMain(DLL_THREAD_DETACH) of guest DLLs and private modules, after
// its FLS callbacks. Set by hook_tls_exit, cleared by hook_on_finish.
thread_local bool t_in_thread_detach = false;
std::atomic<GuestRuntime*> g_active_runtime{nullptr};

thread_local std::array<void*, kMaxFlsSlots> t_fls_values{};
// X13 (V3B-24): the FLS slots whose callback this thread is running (its thread-exit pass, the exit owner's pass,
// FlsFree - nested calls included). Reset by bind_thread_runtime.
thread_local std::bitset<kMaxFlsSlots> t_fls_running{};
// X13 (review point 1): the allocation of the slot (FlsSlot::generation) each of this thread's values was set in. A
// value set before the slot was freed reads as NULL and gets no callback once the slot is allocated again (natively
// FlsFree takes every thread's value out of the slot).
thread_local std::array<std::uint32_t, kMaxFlsSlots> t_fls_generations{};

// Frees a slot: the next allocation of the index gets a new generation.
void release_fls_slot(FlsSlot& slot) noexcept {
    const std::uint32_t next = slot.generation + 1u;
    slot = FlsSlot{};
    slot.generation = next;
}

[[nodiscard]] char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] wchar_t wascii_lower(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
}

// True for a path component that Win32 maps to a DOS device in any directory (ADR-061, F15):
// NUL, CON, PRN, AUX, COM1-9, LPT1-9 (superscript 1-3 included), CONIN$, CONOUT$ - with or
// without an extension and with trailing spaces or dots, compared case-insensitively.
[[nodiscard]] bool is_dos_device_component(std::wstring_view comp) noexcept {
    std::wstring_view base = comp.substr(0, comp.find(L'.'));
    while (!base.empty() && (base.back() == L' ' || base.back() == L'.')) {
        base.remove_suffix(1);
    }
    if (base.size() < 3u || base.size() > 7u) {
        return false;
    }
    wchar_t lower[8]{};
    for (std::size_t i = 0; i < base.size(); ++i) {
        lower[i] = wascii_lower(base[i]);
    }
    const std::wstring_view b{lower, base.size()};
    if (b == L"nul" || b == L"con" || b == L"prn" || b == L"aux" || b == L"conin$" || b == L"conout$") {
        return true;
    }
    if (b.size() == 4u && (b.starts_with(L"com") || b.starts_with(L"lpt"))) {
        const wchar_t d = b[3];
        // Superscript one, two and three (U+00B9, U+00B2, U+00B3) are device digits too.
        return (d >= L'1' && d <= L'9') || d == wchar_t{0x00B9} || d == wchar_t{0x00B2} || d == wchar_t{0x00B3};
    }
    return false;
}

// Command-line quoting compatible with the documented CommandLineToArgvW / CRT parsing rules.
void append_quoted_argument(std::wstring& out, std::wstring_view arg) {
    const bool needs_quotes = arg.empty() || arg.find_first_of(L" \t\n\v\"") != std::wstring_view::npos;
    if (!needs_quotes) {
        out.append(arg);
        return;
    }
    out.push_back(L'"');
    std::size_t backslashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            out.append(backslashes * 2u + 1u, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(ch);
        }
        backslashes = 0;
    }
    out.append(backslashes * 2u, L'\\');
    out.push_back(L'"');
}

[[nodiscard]] std::uint32_t cancellation_exit_code(GuestRuntime& rt) noexcept {
    return rt.exit_code_snapshot();
}

// --- Guest thread hooks ------------------------------------------------------------------------

void hook_on_start(void* context) noexcept {
    auto* const hc = static_cast<ThreadHookContext*>(context);
    bind_thread_runtime(hc->rt);
    t_is_guest_main = hc->is_main;
    if (hc->is_main) {
        hc->rt->main_host_thread_id.store(GetCurrentThreadId(), std::memory_order_relaxed);
        hc->rt->main_thread_started.store(true, std::memory_order_release);
    }
    exec::shim_internal::set_thread_active_context(hc->rt->shim);
}

// Private runtime (ADR-062): DLL_PROCESS_ATTACH of its
// modules on the guest main thread, DLL_THREAD_ATTACH on every other guest thread - before the
// EXE's TLS callbacks and its entry point, as the native loader does.
std::uint32_t hook_on_init(void* context) noexcept {
    auto* const hc = static_cast<ThreadHookContext*>(context);
    return private_on_thread_init(*hc->rt, hc->is_main);
}

// X11: the host ended the guest (GuestProcess::run's time limit; guest_process.hpp: "on expiry the guest is
// cancelled"). Every guest thread still running then was cancelled by that end - the thread that had claimed the
// exit and was still inside it (an atexit handler or a destructor that never finished) included - and a cancelled
// thread receives no FLS callback, TLS callback or DLL notification (spec section 9.3; hook_tls_exit's rules).
// Without this, that thread went on as the exit owner after the host's decision: its FLS callbacks, the EXE's
// static-TLS DLL_PROCESS_DETACH (a second run of main's thread_local destructors) and the private modules'
// DllMain(DLL_PROCESS_DETACH) ran, and one that blocked or spun stranded the thread and quarantined the host.
bool ended_by_host(GuestRuntime& rt) noexcept {
    return rt.exit_status.load().cause == ExitCause::Timeout;
}

void hook_on_finish(void* context, const kernel::GuestThreadExitInfo& info) noexcept {
    auto* const hc = static_cast<ThreadHookContext*>(context);
    GuestRuntime& rt = *hc->rt;
    // X8 follow-up: the static-TLS callbacks of the exit owner are over (the private modules' DLL_PROCESS_DETACH
    // below has a phase of its own).
    exec::set_exit_owner_callback_runner(nullptr);
    // Private runtime: its modules get DLL_THREAD_DETACH exactly when hook_tls_exit gave
    // the thread DLL_THREAD_DETACH (never after a fatal end, never on a thread cancelled by the
    // process exit), after the FLS callbacks and the EXE's TLS callbacks.
    // X4: with the guest-callback anchor still armed (hook_tls_exit); none of them runs if a static-TLS
    // DLL_THREAD_DETACH callback already ended the thread.
    bool owner_after_cut_short = false;
    if (info.tls_exit == kernel::GuestThreadTlsExit::ThreadDetach) {
        if (rt.priv != nullptr) {
            private_on_thread_detach(rt);
        }
        t_in_thread_detach = false;
        if (exec::guest_callback_ended()) {
            // As after_cut_short_exit_phase: an exit path taken inside one of those callbacks made this
            // thread the exit owner. Its modules' DLL_PROCESS_DETACH follows below (the EXE's static-TLS
            // DLL_PROCESS_DETACH callbacks, which the kernel runs before this hook, are not delivered).
            exec::arm_guest_callback_anchor(false);
            owner_after_cut_short = !rt.fatal_end.load(std::memory_order_acquire) && !ended_by_host(rt) &&
                                    rt.exit_owner_tid.load(std::memory_order_acquire) == GetCurrentThreadId();
        }
    }
    // No guest frame of this thread is left (its FLS and TLS callbacks, if any, already ran in
    // hook_tls_exit and the loader). Providers release what they tied to the thread before the
    // thread is reported finished, so teardown never races this (the drain waits for the hook).
    rt.notify_thread_exit();
    if (info.faulted && !info.ended_by_exit_path) {
        rt.fatal_end.store(true, std::memory_order_release);
        // An unhandled fault on any guest thread ends the guest process (as natively). A fault
        // during the exit phase (atexit handler, static or thread_local destructor, or another
        // thread while those run) replaces the status the exit path recorded: natively the process
        // dies of that fault. After cancellation was signalled the process is already over.
        if (!rt.claim_exit(ExitCause::UnhandledFault, info.seh_code, info.seh_code) && rt.exit_phase_in_progress()) {
            rt.replace_exit_status(ExitCause::UnhandledFault, info.seh_code, info.seh_code);
        }
        rt.signal_exit();  // every terminal path signals (the exit callbacks were abandoned)
    } else if (hc->is_main) {
        // The guest main thread finishing ends the guest process; ExitThread on the main thread is
        // treated as a process exit with that code (documented M11-A deviation).
        (void)rt.claim_exit(
            info.ended_by_exit_path ? ExitCause::ExitRequested : ExitCause::ReturnedFromEntry,
            static_cast<std::uint32_t>(info.exit_code));
    }
    if (hc->is_main) {
        rt.main_thread_finish_faulted.store(info.faulted && !info.ended_by_exit_path, std::memory_order_relaxed);
        rt.main_thread_finished.store(true, std::memory_order_release);
        rt.signal_exit();
    }
    // Private runtime: the thread that ends the guest process normally delivers its
    // modules' DLL_PROCESS_DETACH, after the exit was signalled to every other guest thread.
    if (rt.priv != nullptr && (info.tls_exit == kernel::GuestThreadTlsExit::ProcessDetach || owner_after_cut_short)) {
        private_on_process_exit(rt);
    }
    t_is_guest_main = false;
    exec::shim_internal::set_thread_active_context(nullptr);
    bind_thread_runtime(nullptr);
}

// Records the first unhandled fault of the guest process. Runs inside an SEH filter on the
// faulting thread: no locks, no allocation.
void capture_fault(GuestRuntime& rt, const EXCEPTION_POINTERS* ep) noexcept {
    if (ep == nullptr || ep->ExceptionRecord == nullptr) {
        return;
    }
    int expected = 0;
    if (!rt.fault_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        return;
    }
    const EXCEPTION_RECORD& er = *ep->ExceptionRecord;
    FaultCapture& f = rt.first_fault;
    f.code = static_cast<std::uint32_t>(er.ExceptionCode);
    f.address = reinterpret_cast<std::uint64_t>(er.ExceptionAddress);
    f.parameter_count = static_cast<std::uint32_t>(std::min<DWORD>(er.NumberParameters, 2u));
    for (std::uint32_t i = 0; i < f.parameter_count; ++i) {
        f.parameters[i] = static_cast<std::uint64_t>(er.ExceptionInformation[i]);
    }
    f.host_thread_id = GetCurrentThreadId();
    f.on_main_thread = t_is_guest_main;
    rt.fault_state.store(2, std::memory_order_release);
}

std::int32_t hook_fault_filter(void* context, void* exception_pointers) noexcept {
    auto* const hc = static_cast<ThreadHookContext*>(context);
    GuestRuntime& rt = *hc->rt;
    auto* const ep = static_cast<EXCEPTION_POINTERS*>(exception_pointers);
    if (hc->is_main) {
        rt.main_thread_fault_filtered.store(true, std::memory_order_relaxed);
    }
    void* const filter = rt.unhandled_exception_filter.load(std::memory_order_acquire);
    LONG verdict = EXCEPTION_CONTINUE_SEARCH;
    if (filter != nullptr) {
        using Filter = LONG(WINAPI*)(EXCEPTION_POINTERS*);
        verdict = reinterpret_cast<Filter>(filter)(ep);
    }
    if (verdict != EXCEPTION_CONTINUE_EXECUTION) {
        capture_fault(rt, ep);  // the fault ends the thread (and the guest process)
    }
    return static_cast<std::int32_t>(verdict);
}

// Filter of a guarded FLS callback: the guest's unhandled-exception filter and the fault capture
// run as for any other unhandled guest fault.
int fls_fault_filter(ThreadHookContext* hc, EXCEPTION_POINTERS* ep, std::uint32_t* code) noexcept {
    if (hook_fault_filter(hc, ep) == EXCEPTION_CONTINUE_EXECUTION) {
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    *code = (ep != nullptr && ep->ExceptionRecord != nullptr)
                ? static_cast<std::uint32_t>(ep->ExceptionRecord->ExceptionCode)
                : 0u;
    return EXCEPTION_EXECUTE_HANDLER;
}

// POD (C2712-safe): one FLS callback under SEH. False when it raised an unhandled exception.
bool invoke_fls_callback_guarded(ThreadHookContext* hc, void (*cb)(void*) noexcept, void* value,
                                 std::uint32_t* code) noexcept {
    __try {
        cb(value);
    } __except (fls_fault_filter(hc, GetExceptionInformation(), code)) {
        return false;
    }
    return true;
}

struct FlsCall {
    ThreadHookContext* hc;
    void (*cb)(void*) noexcept;
    void* value;
    std::uint32_t* code;
    bool ok;
};

void fls_call(void* p) noexcept {
    auto* const c = static_cast<FlsCall*>(p);
    c->ok = invoke_fls_callback_guarded(c->hc, c->cb, c->value, c->code);
}

// Runs the calling thread's FLS callbacks for its non-null values and clears them. False when a
// callback raised an unhandled exception (natively that ends the process, measured). With the
// guest-callback anchor armed (X4) each callback runs under it; a callback that ended the thread
// stops the loop (true is returned and exec::guest_callback_ended() tells).
// Slots in index order; the value stays visible to its callback and is cleared when the callback returns (a
// value the callback set again for its own slot is dropped without a call), as natively (X13 measurements).
// FlsFree of the slot inside its callback: free_fls_slot. A value of an earlier allocation of the slot (freed since)
// gets no call.
bool run_thread_fls_callbacks(ThreadHookContext* hc, std::uint32_t* code) noexcept {
    GuestRuntime& rt = *hc->rt;
    std::array<FlsSlot, kMaxFlsSlots> slots{};
    {
        std::lock_guard lock{rt.mutex};
        slots = rt.fls_slots;
    }
    void** const values = thread_fls_values();
    for (std::size_t i = 0; i < kMaxFlsSlots; ++i) {
        void* const v = values[i];
        if (v != nullptr && slots[i].in_use && slots[i].callback != nullptr &&
            t_fls_generations[i] == slots[i].generation) {
            FlsCall call{hc, slots[i].callback, v, code, true};
            t_fls_running.set(i);
            const bool ended = exec::run_anchored_guest_callback(&fls_call, &call);
            t_fls_running.reset(i);
            if (ended) {
                // Ended inside its exit phase: no further callback runs. X11 (V3B-21): the slot keeps its value,
                // as natively - when the callback's own exit path made this thread the exit owner, the owner's
                // FLS pass at process exit calls it again (measured: m11_x8_app `xe flsjoin <path>`).
                return true;
            }
            values[i] = nullptr;
            if (!call.ok) {
                return false;
            }
        } else {
            values[i] = nullptr;
        }
    }
    return true;
}

// The exiting thread's FLS callbacks (V3B-2: under an anchor of their own; a lock orphaned by a thread the exit
// ended ends the guest there - nothing further runs, the recorded status stands), then DLL_PROCESS_DETACH.
kernel::GuestThreadTlsExit run_exit_owner_fls_phase(ThreadHookContext* hc) noexcept;

// X4: an anchored callback of this thread's exit phase ended the thread (a cancellation point after the
// guest's exit was signalled, ExitThread, or an exit path the callback took). Natively the thread is dead
// there: no further callback of its exit phase runs. If the callback's own exit path made this thread the
// one that ends the guest process (exit, ExitProcess, ... from inside the callback) and the end is not
// fatal, the thread goes on as the exit owner: its remaining FLS callbacks, then DLL_PROCESS_DETACH.
kernel::GuestThreadTlsExit after_cut_short_exit_phase(ThreadHookContext* hc) noexcept {
    GuestRuntime& rt = *hc->rt;
    exec::arm_guest_callback_anchor(false);
    if (!rt.fatal_end.load(std::memory_order_acquire) && !ended_by_host(rt) &&
        rt.exit_owner_tid.load(std::memory_order_acquire) == GetCurrentThreadId()) {
        return run_exit_owner_fls_phase(hc);
    }
    return kernel::GuestThreadTlsExit::None;
}

// X13: the anchored callback that cut a non-owner thread's exit phase short ended the thread by itself - ExitThread
// (or FreeLibraryAndExitThread, _endthreadex) - and not by a cancellation point after the guest's exit was signalled,
// an exit path that made this thread the exit owner, or a fatal end. (An exit path that loses the claim to another
// thread waits for cancellation or signals it before the thread ends.)
bool ended_by_exit_thread(GuestRuntime& rt) noexcept {
    return !rt.fatal_end.load(std::memory_order_acquire) && !rt.exit_requested() && !ended_by_host(rt) &&
           rt.exit_owner_tid.load(std::memory_order_acquire) != GetCurrentThreadId();
}

// X13 (review point 2): how many times ExitThread inside an FLS callback restarts a thread's exit before the stack
// a native thread nests those restarts on is exhausted (the median of the measured 2215-2219, default 1 MiB stack).
constexpr std::uint32_t kNativeExitThreadNesting = 2217u;
constexpr std::uint32_t kStatusStackOverflow = 0xC00000FDu;

// The fatal outcome of an FLS callback that raised an unhandled exception.
kernel::GuestThreadTlsExit fls_callback_fault(GuestRuntime& rt, std::uint32_t code) noexcept {
    rt.fatal_end.store(true, std::memory_order_release);
    if (!rt.claim_exit(ExitCause::UnhandledFault, code, code, /*signal=*/false)) {
        rt.replace_exit_status(ExitCause::UnhandledFault, code, code);
    }
    rt.signal_exit();
    return kernel::GuestThreadTlsExit::None;
}

// X8 follow-up: the runner of the exit owner's static-TLS callbacks (exec::set_exit_owner_callback_runner). The
// kernel runs them after run_exit_owner_fls_phase returned ProcessDetach and before hook_on_finish - the EXE's
// DLL_PROCESS_DETACH callbacks (and so the main thread's thread_local destructors when the exit path did not run
// them) and DLL_THREAD_DETACH of the other static-TLS modules. Each runs in an exit-owner phase: a lock orphaned
// by a thread the exit ended abandons the phase as in the FLS phase (V3B-2). Once the guest ended (that or any
// other fatal end) no further callback runs.
bool exit_owner_static_tls_callback(void (*fn)(void*) noexcept, void* arg) noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt == nullptr) {
        fn(arg);
        return false;
    }
    if (rt->fatal_end.load(std::memory_order_acquire)) {
        return true;
    }
    return priv::run_exit_owner_phase(*rt, "the static-TLS detach callbacks of the exiting thread", fn, arg);
}

kernel::GuestThreadTlsExit run_exit_owner_fls_phase(ThreadHookContext* hc) noexcept {
    GuestRuntime& rt = *hc->rt;
    struct FlsPhase {
        ThreadHookContext* hc;
        std::uint32_t code;
        bool ok;
    } phase{hc, 0u, true};
    if (priv::run_exit_owner_phase(
            rt, "the FLS callbacks of the exiting thread",
            [](void* p) noexcept {
                auto* const f = static_cast<FlsPhase*>(p);
                f->ok = run_thread_fls_callbacks(f->hc, &f->code);
            },
            &phase)) {
        return kernel::GuestThreadTlsExit::None;
    }
    if (phase.ok) {
        exec::set_exit_owner_callback_runner(&exit_owner_static_tls_callback);  // removed by hook_on_finish
        return kernel::GuestThreadTlsExit::ProcessDetach;
    }
    return fls_callback_fault(rt, phase.code);
}

// WP-E3 (W2A-6, W2A-9): decides what a guest thread runs when it ends, in the native order (FLS
// callbacks, then the loader's TLS callbacks - measured with m11_e3_exit_app natively):
//  - after a fatal end (unhandled fault, __fastfail, TerminateProcess(self), heap corruption):
//    nothing, on every thread;
//  - the thread that ends the process normally (exit, quick_exit, _exit, ExitProcess, abort
//    without _CALL_REPORTFAULT, the main thread returning): its FLS callbacks, then
//    DLL_PROCESS_DETACH;
//  - a thread still running when the process ended (cancelled or stranded): nothing - natively
//    ExitProcess kills it without any notification;
//  - any other thread exit: its FLS callbacks, then DLL_THREAD_DETACH. X4: natively ExitProcess
//    kills such a thread wherever it is, inside its own exit callbacks too. Its exit phase - FLS
//    callbacks, the static-TLS DLL_THREAD_DETACH callbacks (kernel), DllMain(DLL_THREAD_DETACH) of the
//    private modules (hook_on_finish) - therefore runs with the guest-callback anchor armed
//    (exec/static_tls.hpp): every cancellation point inside it (lock acquisition, condition-variable
//    wait, INIT_ONCE, heap entry, cancellable wait/sleep/I/O) ends the thread once the guest's exit was
//    signalled. The rule is "exit signalled -> the thread ends at once": no fatal end, the recorded
//    exit status is untouched (unlike the exit owner's abandonment, V3B-2), the rest of the phase is
//    skipped, and the call that ended holds no lock it took (cancellation points are checked before a
//    lock is taken; a condition-variable wait ends without its lock). The kernel disarms the anchor.
kernel::GuestThreadTlsExit hook_tls_exit(void* context, kernel::GuestThreadExitInfo& info) noexcept {
    using kernel::GuestThreadTlsExit;
    auto* const hc = static_cast<ThreadHookContext*>(context);
    GuestRuntime& rt = *hc->rt;
    if (info.faulted && !info.ended_by_exit_path) {
        rt.fatal_end.store(true, std::memory_order_release);  // recorded by hook_on_finish
        return GuestThreadTlsExit::None;
    }
    if (rt.fatal_end.load(std::memory_order_acquire)) {
        return GuestThreadTlsExit::None;
    }
    GuestThreadTlsExit tls_exit = GuestThreadTlsExit::ThreadDetach;
    if (rt.exit_claimed.load(std::memory_order_acquire)) {
        if (rt.exit_owner_tid.load(std::memory_order_acquire) == GetCurrentThreadId()) {
            if (ended_by_host(rt)) {
                return GuestThreadTlsExit::None;  // X11: cancelled by the host's end, as every other thread
            }
            tls_exit = GuestThreadTlsExit::ProcessDetach;
        } else if (rt.exit_requested()) {
            return GuestThreadTlsExit::None;
        }
    } else if (hc->is_main) {
        // The guest main thread ending ends the guest process (documented M11-A deviation).
        tls_exit = GuestThreadTlsExit::ProcessDetach;
    }
    if (tls_exit == GuestThreadTlsExit::ProcessDetach) {
        return run_exit_owner_fls_phase(hc);
    }
    // A thread that ends on its own and does not own the exit (X4: the guest-callback anchor).
    for (std::uint32_t restarts = 0u;; ++restarts) {
        if (restarts == kNativeExitThreadNesting) {
            // Natively each restart is nested in the previous ExitThread call on the thread's stack: a callback that
            // calls ExitThread every time ends the process with a stack overflow (measured: m11_x13_app
            // `ff join exitthreadall`, 5 runs, 0xC00000FD after 2215-2219 calls on a 1 MiB stack). The guest's
            // restarts reuse the frame, so the bound is that depth; then the process ends as natively.
            return fls_callback_fault(rt, kStatusStackOverflow);
        }
        exec::arm_guest_callback_anchor(true);
        std::uint32_t code = 0u;
        if (!run_thread_fls_callbacks(hc, &code)) {
            exec::arm_guest_callback_anchor(false);
            return fls_callback_fault(rt, code);
        }
        if (!exec::guest_callback_ended()) {
            t_in_thread_detach = true;  // until hook_on_finish (the loader's DLL_THREAD_DETACH notifications)
            return tls_exit;  // still armed: the static-TLS and DllMain DLL_THREAD_DETACH calls follow
        }
        if (!ended_by_exit_thread(rt)) {
            return after_cut_short_exit_phase(hc);
        }
        // X13 (V3B-23): ExitThread inside one of the callbacks. Measured natively (m11_x13_app `ff join exitthread`,
        // 5 runs): the thread's exit starts over with the new code - the callbacks run again for every value still
        // set (the interrupted callback's slot keeps its value, so it is called a second time for it), then
        // DLL_THREAD_DETACH, and GetExitCodeThread returns ExitThread's code.
        info.exit_code = exec::guest_callback_end_code();
    }
}

}  // namespace

// ---- Utilities -----------------------------------------------------------------------------------

std::wstring widen_acp(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int n = MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    (void)MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

namespace {
[[nodiscard]] std::string narrow_cp(std::wstring_view s, UINT cp) {
    if (s.empty()) {
        return {};
    }
    const int n = WideCharToMultiByte(cp, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(n), '\0');
    (void)WideCharToMultiByte(cp, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}
}  // namespace

std::string narrow_acp(std::wstring_view s) {
    return narrow_cp(s, CP_ACP);
}

std::string narrow_utf8(std::wstring_view s) {
    return narrow_cp(s, CP_UTF8);
}

bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(a[i]) != ascii_lower(b[i])) {
            return false;
        }
    }
    return true;
}

bool istarts_with_ascii(std::string_view s, std::string_view prefix) noexcept {
    return s.size() >= prefix.size() && iequals_ascii(s.substr(0, prefix.size()), prefix);
}

std::string normalize_dll_name(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (const char c : name) {
        out.push_back(ascii_lower(c));
    }
    if (out.size() > 4u && out.ends_with(".dll")) {
        out.resize(out.size() - 4u);
    }
    return out;
}

bool is_allow_listed_host_module(std::string_view n) noexcept {
    static constexpr std::string_view kExact[] = {
        "ucrtbase", "vcruntime140", "vcruntime140_1", "msvcp140", "msvcp140_1", "msvcp140_2",
        "msvcp140_atomic_wait", "msvcp140_codecvt_ids", "user32", "gdi32", "d3d12", "dxgi",
        "d3dcompiler_47", "kernel32", "kernelbase", "ntdll",
    };
    for (const auto e : kExact) {
        if (n == e) {
            return true;
        }
    }
    return n.starts_with("api-ms-win-crt-") || n.starts_with("api-ms-win-core-");
}

// Console runtime modules (ADR-063). They exist on the console only: no host DLL is ever loaded for
// them. A module of this list is served when - and only when - an ABI provider registered imports
// under its name (pz/abi/console_runtime.hpp). The list grows only with what a provider serves.
bool is_provider_only_module(std::string_view n) noexcept {
    static constexpr std::string_view kExact[] = {"xgameruntime", "d3d12_xs", "gameinput", "xmem", "xg_xs"};
    for (const auto e : kExact) {
        if (n == e) {
            return true;
        }
    }
    return false;
}

// ---- Binding ---------------------------------------------------------------------------------------

GuestRuntime* current_runtime() noexcept {
    if (t_runtime != nullptr) {
        return t_runtime;
    }
    return g_active_runtime.load(std::memory_order_acquire);
}

void bind_thread_runtime(GuestRuntime* rt) noexcept {
    t_runtime = rt;
    t_fls_running.reset();
}

bool on_guest_main_thread() noexcept {
    return t_is_guest_main;
}

void note_service_call(ServiceKind kind) noexcept {
    if (GuestRuntime* const rt = current_runtime(); rt != nullptr) {
        rt->note_service(kind);
    }
}

void GuestRuntime::note_service(ServiceKind kind) const noexcept {
    service_calls[static_cast<std::size_t>(kind)].fetch_add(1u, std::memory_order_relaxed);
    if (!first_service_event.load(std::memory_order_relaxed)) {
        first_service_event.store(true, std::memory_order_release);
    }
    note_main_thread_activity();
}

void GuestRuntime::note_main_thread_activity() const noexcept {
    if (t_is_guest_main && !main_thread_import_activity.load(std::memory_order_relaxed)) {
        main_thread_import_activity.store(true, std::memory_order_release);
    }
}

void GuestRuntime::notify_thread_exit() const noexcept {
    std::shared_lock lock{provider_notify_mutex};
    if (thread_exit_notifications.load(std::memory_order_acquire)) {
        for (AbiProvider* const p : thread_exit_providers) {
            p->on_guest_thread_exit();
        }
    }
}

void GuestRuntime::notify_exit_begin() const noexcept {
    if (exit_begin_notified.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    std::shared_lock lock{provider_notify_mutex};
    if (thread_exit_notifications.load(std::memory_order_acquire)) {
        for (AbiProvider* const p : thread_exit_providers) {
            p->on_guest_exit_begin();
        }
    }
}

bool activate_runtime(GuestRuntime* rt) noexcept {
    GuestRuntime* expected = nullptr;
    if (g_active_runtime.compare_exchange_strong(expected, rt, std::memory_order_acq_rel)) {
        return true;
    }
    return expected == rt;
}

void deactivate_runtime(GuestRuntime* rt) noexcept {
    GuestRuntime* expected = rt;
    (void)g_active_runtime.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

void** thread_fls_values() noexcept {
    return t_fls_values.data();
}

// X13 (V3B-24): FlsFree. Measured natively (m11_x13_app `ff`, release /MD, 5 runs per cell):
//  - not inside the slot's own callback: the callback runs for the calling thread's value, which is cleared before
//    the call (FlsGetValue of the slot inside the callback returns NULL, error 0); FlsSetValue of the slot inside it
//    succeeds and FlsFree calls the callback again with that value; then the slot is free. FlsFree of another slot
//    inside the callback works the same way, nested.
//  - inside the slot's own callback - the thread's exit pass, the exit owner's pass or an outer FlsFree of the slot:
//    the callback never runs a second time for its value. During the exit owner's pass the process ends there with
//    its recorded status (nothing further runs: the owner phase ends, as for an exit path). On a thread's exit or
//    under an outer FlsFree a native FlsFree never returns (the thread hangs); here the slot is freed (by the outer
//    FlsFree once the callback returns) and TRUE is returned - the thread goes on where a native one hangs.
// Only the calling thread's value is passed to the callback (documented M11-A limitation; natively FlsFree runs it
// for every thread's value, on the calling thread). Every other thread's value - one set while the slot was being
// freed included - belongs to the freed allocation (t_fls_generations): it reads as NULL and gets no callback, in
// a later allocation of the index too, as natively (measured: m11_x13_app `reuse`).
bool free_fls_slot(GuestRuntime& rt, std::size_t i) noexcept {
    void (*cb)(void*) noexcept = nullptr;
    std::uint32_t generation = 0u;
    const bool own_callback = t_fls_running.test(i);
    const bool owner_phase = priv::exit_owner_phase_running();
    {
        std::lock_guard lock{rt.mutex};
        FlsSlot& slot = rt.fls_slots[i];
        if (!slot.in_use) {
            return false;
        }
        if (!own_callback) {
            if (slot.freeing) {
                return false;  // another thread is freeing it (the slot is free once that FlsFree returns)
            }
            slot.freeing = true;
            cb = slot.callback;
            generation = slot.generation;
        } else if (!slot.freeing && !owner_phase) {
            release_fls_slot(slot);  // the exit pass's callback: the pass clears the value when the callback returns
        }
    }
    if (own_callback) {
        if (owner_phase) {
            priv::end_exit_owner_phase("FlsFree of the slot whose FLS callback runs");
        }
        return true;
    }
    void** const values = thread_fls_values();
    while (cb != nullptr && values[i] != nullptr && t_fls_generations[i] == generation) {
        void* const v = values[i];
        values[i] = nullptr;
        t_fls_running.set(i);
        cb(v);
        t_fls_running.reset(i);
    }
    values[i] = nullptr;
    std::lock_guard lock{rt.mutex};
    release_fls_slot(rt.fls_slots[i]);
    return true;
}

bool thread_fls_get(GuestRuntime& rt, std::size_t i, void** value) noexcept {
    std::lock_guard lock{rt.mutex};
    const FlsSlot& slot = rt.fls_slots[i];
    if (!slot.in_use) {
        return false;
    }
    *value = t_fls_generations[i] == slot.generation ? t_fls_values[i] : nullptr;
    return true;
}

bool thread_fls_set(GuestRuntime& rt, std::size_t i, void* value) noexcept {
    std::lock_guard lock{rt.mutex};
    const FlsSlot& slot = rt.fls_slots[i];
    if (!slot.in_use) {
        return false;
    }
    t_fls_values[i] = value;
    t_fls_generations[i] = slot.generation;
    return true;
}

// ---- GuestRuntime members ------------------------------------------------------------------------------

namespace {

[[nodiscard]] long long exit_status_low(const ExitStatus& s) noexcept {
    return static_cast<long long>(static_cast<std::uint64_t>(s.code) |
                                  (static_cast<std::uint64_t>(static_cast<std::uint8_t>(s.cause)) << 32u));
}

}  // namespace

bool ExitStatusCell::store_if_unset(const ExitStatus& s) noexcept {
    long long expected[2] = {0, 0};
    return _InterlockedCompareExchange128(words, static_cast<long long>(s.fault), exit_status_low(s), expected) != 0;
}

void ExitStatusCell::store(const ExitStatus& s) noexcept {
    long long expected[2] = {0, 0};  // a guess; each failed exchange loads the current value into it
    while (_InterlockedCompareExchange128(words, static_cast<long long>(s.fault), exit_status_low(s), expected) == 0) {
    }
}

ExitStatus ExitStatusCell::load() const noexcept {
    // A compare-exchange with an all-zero comparand and exchange value reads the cell atomically and changes
    // nothing (it writes zero only where zero already is).
    long long v[2] = {0, 0};
    (void)_InterlockedCompareExchange128(words, 0, 0, v);
    const auto low = static_cast<std::uint64_t>(v[0]);
    return ExitStatus{.cause = static_cast<ExitCause>(static_cast<std::uint8_t>(low >> 32u)),
                      .code = static_cast<std::uint32_t>(low),
                      .fault = static_cast<std::uint32_t>(static_cast<std::uint64_t>(v[1]))};
}

// Lock-free (X12, V3B-28): the claim is exit_claimed's compare-exchange, the status one 128-bit exchange. A
// replace_exit_status that ran between the claim and the status write (it sees exit_claimed and an exit phase in
// progress) wins: the claim's status is stored only if nothing is recorded yet. Exactly one cause results.
bool GuestRuntime::claim_exit(ExitCause cause, std::uint32_t code, std::uint32_t fault, bool signal) noexcept {
    bool expected = false;
    if (!exit_claimed.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return false;
    }
    (void)exit_status.store_if_unset(ExitStatus{.cause = cause, .code = code, .fault = fault});
    if (signal) {
        signal_exit();
    }
    return true;
}

void GuestRuntime::replace_exit_status(ExitCause cause, std::uint32_t code, std::uint32_t fault) noexcept {
    exit_claimed.store(true, std::memory_order_release);
    exit_status.store(ExitStatus{.cause = cause, .code = code, .fault = fault});
}

void GuestRuntime::signal_exit() noexcept {
    cancellation_signalled.store(true, std::memory_order_release);
    if (exit_event != nullptr) {
        (void)SetEvent(static_cast<HANDLE>(exit_event));
    }
    if (on_exit_signalled != nullptr) {
        on_exit_signalled(*this);  // V3B-13: suspended guest threads are resumed so they reach a cancellation point
    }
}

namespace {

// Records why a guest path was refused (diagnostic) and returns the PermissionDenied error every
// path-taking service maps to a refusal.
[[nodiscard]] core::Error deny_guest_path(std::wstring_view guest_path, std::string_view why) noexcept {
    try {
        std::string detail = "guest path outside the guest package root (";
        detail.append(why);
        detail.append("): ");
        detail.append(narrow_utf8(guest_path));
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedPeFeature, core::ErrorCategory::PermissionDenied,
            kRuntimeDiagSubsystem, detail);
    } catch (...) {
    }
    return core::Error::make(core::ErrorCategory::PermissionDenied, "guest path escapes the guest package root");
}

}  // namespace

bool GuestRuntime::names_writable_drive(std::wstring_view guest_path) const noexcept {
    const wchar_t letter = writable_drive_letter();
    return letter != 0 && guest_path.size() >= 2u && guest_path[1] == L':' &&
           wascii_lower(guest_path[0]) == wascii_lower(letter);
}

core::Result<std::filesystem::path> GuestRuntime::resolve_guest_read_path(std::wstring_view guest_path) const noexcept {
    if (names_writable_drive(guest_path)) {
        // Not a package path: refused exactly as any other drive (the writable drive has its own services).
        note_service(ServiceKind::File);
        return std::unexpected(deny_guest_path(guest_path, "foreign drive"));
    }
    auto r = resolve_guest_path(guest_path);
    if (!r.has_value()) {
        return std::unexpected(r.error());
    }
    if (r->area != GuestArea::Package) {
        return std::unexpected(deny_guest_path(guest_path, "foreign drive"));
    }
    return std::move(r->rel);
}

core::Result<std::filesystem::path> GuestRuntime::resolve_guest_any_host_path(std::wstring_view guest_path) const noexcept {
    auto r = resolve_guest_path(guest_path);
    if (!r.has_value()) {
        return std::unexpected(r.error());
    }
    return area_host_path(r->area, r->rel);
}

core::Result<GuestRuntime::GuestPathRef> GuestRuntime::resolve_guest_path(std::wstring_view guest_path) const noexcept {
    note_service(ServiceKind::File);  // every path-taking file service passes through here
    auto deny = [&](std::string_view why) -> core::Result<GuestPathRef> {
        return std::unexpected(deny_guest_path(guest_path, why));
    };
    try {
        std::wstring p{guest_path};
        std::replace(p.begin(), p.end(), L'/', L'\\');
        if (p.empty()) {
            return deny("empty");
        }
        if (p.starts_with(L"\\\\") || p.starts_with(L"\\??\\")) {
            return deny("device or UNC path");
        }
        std::wstring_view rest{p};
        const std::wstring_view root{guest_root};  // "G:\"
        const wchar_t writable = writable_drive_letter();
        GuestArea area = GuestArea::Package;  // relative and rooted paths: the current directory is the package root
        const bool has_drive = p.size() >= 2u && p[1] == L':';
        if (has_drive) {
            const bool drive_root_form = p.size() == 2u || p[2] == L'\\';
            if (p.size() >= root.size() && wascii_lower(p[0]) == wascii_lower(root[0]) && p[1] == L':' &&
                drive_root_form) {
                rest = (p.size() == 2u) ? std::wstring_view{} : rest.substr(3);
            } else if (writable != 0 && wascii_lower(p[0]) == wascii_lower(writable) && drive_root_form) {
                area = GuestArea::Writable;
                rest = (p.size() == 2u) ? std::wstring_view{} : rest.substr(3);
            } else {
                return deny("foreign drive");
            }
        } else if (!p.empty() && p[0] == L'\\') {
            rest = rest.substr(1);  // rooted on the current drive, which is the guest root drive
        }
        // Win32 path normalization (V3A-6, V3A-10; the documented order, measured natively):
        //  1. the relative components "." and ".." are resolved first, on the components as written
        //     ("dir..\..\f" is "f", "...\..\f" is "f"); ".." above the package root is refused;
        //  2. a directory component loses one trailing period ("dir.\f" opens "dir\f"); what is left
        //     ending in a period or a space ("dir..", "dir. ", "dir ", "...", ". ") names a directory
        //     Win32 cannot create: the path is not found (ERROR_PATH_NOT_FOUND, not an escape);
        //  3. the last component loses all trailing periods and spaces (only at the end of the path:
        //     "name . ." opens "name"; a last component of only periods and spaces is refused);
        //  4. a component with a wildcard or an invalid character ("*?\"<>|", control characters) fails
        //     with ERROR_INVALID_NAME once the directory before it exists (else ERROR_PATH_NOT_FOUND) -
        //     a name the file system rejects, not a refusal. ':' (streams, drives) stays refused.
        // The first component that fails decides. A DOS device name is checked with periods and spaces
        // stripped, so "aux " and "PRN." stay DOS device names (refused).
        struct RawComp {
            std::wstring_view text;
            bool last{false};
        };
        std::vector<RawComp> kept;
        bool trailing_separator = false;
        for (std::size_t pos = 0;;) {
            const std::size_t next = rest.find(L'\\', pos);
            const std::wstring_view raw =
                rest.substr(pos, (next == std::wstring_view::npos) ? std::wstring_view::npos : next - pos);
            const bool last = next == std::wstring_view::npos;
            if (raw == L"..") {
                if (kept.empty()) {
                    return deny("parent traversal");
                }
                kept.pop_back();
            } else if (raw.empty()) {
                trailing_separator = last && pos != 0u;
            } else if (raw != L".") {
                kept.push_back(RawComp{raw, last});
            }
            if (last) {
                break;
            }
            pos = next + 1u;
        }
        // The component that ends the path is the last one kept unless the path ends with a separator.
        if (!kept.empty() && !trailing_separator) {
            kept.back().last = true;
        }
        std::vector<std::wstring> parts;
        // The first component that fails (step 2 or 4) decides: ERROR_PATH_NOT_FOUND when it is not found or
        // a directory before it is missing, ERROR_INVALID_NAME when the name itself is invalid.
        const auto fail_at = [&](bool invalid_name) -> core::Result<GuestPathRef> {
            DWORD code = ERROR_PATH_NOT_FOUND;
            if (invalid_name) {
                std::filesystem::path prefix;
                for (const auto& c : parts) {
                    prefix /= c;
                }
                const auto host = area_host_path(area, prefix);  // the directory before the name, same root
                const DWORD saved = GetLastError();
                const DWORD a = host.has_value() ? GetFileAttributesW(host->c_str()) : INVALID_FILE_ATTRIBUTES;
                SetLastError(saved);
                if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
                    code = ERROR_INVALID_NAME;
                }
            }
            core::Error e = core::Error::make(core::ErrorCategory::PlatformWin32,
                                              invalid_name ? "invalid name" : "directory component Win32 cannot name");
            e.os_code = code;
            return std::unexpected(e);
        };
        const auto has_invalid_char = [](std::wstring_view s) noexcept {
            for (const wchar_t c : s) {
                if (c < 0x20 || c == L'*' || c == L'?' || c == L'"' || c == L'<' || c == L'>' || c == L'|') {
                    return true;
                }
            }
            return false;
        };
        for (const RawComp& rc : kept) {
            const std::wstring_view raw = rc.text;
            const bool last = rc.last;
            std::wstring_view comp = raw;
            std::wstring_view bare = raw;  // without trailing dots and spaces
            if (last && priv::has_default_stream_suffix(raw)) {
                // "name::$DATA" (any case; after the end-of-path normalization, so "name::$DATA." too) is the
                // file itself (measured). The suffix is stripped and every check below applies to the name,
                // which is not normalized again: "name.::$DATA" names "name." (natively not found).
                const std::wstring_view name =
                    raw.substr(0, raw.find_last_not_of(L". ") + 1u - priv::kDefaultStreamSuffixLength);
                if (name.empty() || name == L"." || name == L"..") {
                    return deny("stream of a directory");
                }
                if (name.back() == L'.' || name.back() == L' ') {
                    core::Error e = core::Error::make(core::ErrorCategory::PlatformWin32,
                                                      "stream name with a trailing dot or space");
                    e.os_code = ERROR_FILE_NOT_FOUND;
                    return std::unexpected(e);
                }
                if (name.find_first_of(L":*?\"<>|") != std::wstring_view::npos) {
                    return deny("invalid characters");
                }
                if (is_dos_device_component(name)) {
                    return deny("DOS device name");
                }
                parts.emplace_back(name);
                break;
            }
            const std::size_t keep = raw.find_last_not_of(L". ");
            if (last) {
                if (keep == std::wstring_view::npos) {
                    // Only periods and spaces (".. .", "..."): natively it names the directory it is in (measured,
                    // not the parent), but it stays refused as before (M11X1 DotAndSpaceEscapesStayRefused).
                    return deny("component of only dots and spaces");
                }
                comp = bare = raw.substr(0, keep + 1u);
            } else {
                comp = (raw.back() == L'.') ? raw.substr(0, raw.size() - 1u) : raw;  // one trailing period
                if (keep != std::wstring_view::npos) {
                    bare = raw.substr(0, keep + 1u);
                }
                if (comp.back() == L'.' || comp.back() == L' ') {
                    return fail_at(false);  // "dir..", "dir. ", "dir ", "...", ". ": not found
                }
            }
            if (has_invalid_char(comp)) {
                return fail_at(true);
            }
            if (comp.find(L':') != std::wstring_view::npos) {
                return deny("invalid characters");
            }
            if (is_dos_device_component(bare) || is_dos_device_component(comp)) {
                return deny("DOS device name");
            }
            parts.emplace_back(comp);
        }
        GuestPathRef out{.area = area, .rel = {}};
        for (const auto& c : parts) {
            out.rel /= c;
        }
        return out;
    } catch (...) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "out of memory resolving guest path"));
    }
}

core::Result<std::filesystem::path> GuestRuntime::resolve_guest_host_path(std::wstring_view guest_path) const noexcept {
    auto rel = resolve_guest_read_path(guest_path);
    if (!rel.has_value()) {
        return std::unexpected(rel.error());
    }
    return area_host_path(GuestArea::Package, *rel);
}

core::Result<std::filesystem::path> GuestRuntime::area_host_path(GuestArea area, const std::filesystem::path& rel) const noexcept {
    try {
        const std::filesystem::path& area_root = (area == GuestArea::Writable) ? writable_root : sandbox_root;
        if (area == GuestArea::Writable && writable_drive_letter() == 0) {
            return std::unexpected(core::Error::make(core::ErrorCategory::PermissionDenied, "no writable drive is mounted"));
        }
        std::error_code ec;
        // Both sides are compared in the same canonical rendering: the package root may be a
        // final-path name (long-path prefixed), which weakly_canonical renders without the prefix.
        // Comparing against the raw root refused every path inside such a package.
        const std::filesystem::path canon_root = std::filesystem::weakly_canonical(area_root, ec);
        if (ec) {
            return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "cannot canonicalize the package root"));
        }
        const std::filesystem::path joined = area_root / rel;
        const std::filesystem::path canon = std::filesystem::weakly_canonical(joined, ec);
        if (ec) {
            return std::unexpected(core::Error::make(core::ErrorCategory::PlatformWin32, "cannot canonicalize guest path"));
        }
        const std::wstring root = canon_root.wstring();
        const std::wstring c = canon.wstring();
        const bool inside = !root.empty() && c.size() >= root.size() &&
                            std::equal(root.begin(), root.end(), c.begin(),
                                       [](wchar_t a, wchar_t b) { return wascii_lower(a) == wascii_lower(b); }) &&
                            (c.size() == root.size() || c[root.size()] == L'\\' || root.ends_with(L'\\'));
        if (!inside) {
            core::CompatibilityDiagnostics::instance().record(
                core::DiagnosticCategory::UnsupportedPeFeature, core::ErrorCategory::PermissionDenied,
                kRuntimeDiagSubsystem, "guest path resolves outside the sandbox root (reparse point)");
            return std::unexpected(core::Error::make(core::ErrorCategory::PermissionDenied, "guest path escapes the sandbox"));
        }
        return canon;
    } catch (...) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "out of memory resolving host path"));
    }
}

void* GuestRuntime::host_module(std::string_view dll_name, bool load) noexcept {
    try {
        std::string n = normalize_dll_name(dll_name);
        if (!is_allow_listed_host_module(n)) {
            return nullptr;
        }
        if (n.starts_with("api-ms-win-crt-")) {
            n = "ucrtbase";
        } else if (n.starts_with("api-ms-win-core-")) {
            // Module identity follows the host's API-set resolution (measured: the core contracts
            // name KERNELBASE natively); a contract that resolves to neither KERNEL32 nor KERNELBASE
            // keeps the KERNEL32 identity of its import disposition (kernel32_provider.cpp).
            const std::wstring wapi = widen_acp(n);
            const HMODULE target = GetModuleHandleW(wapi.c_str());
            n = (target != nullptr && target == GetModuleHandleW(L"kernelbase.dll")) ? "kernelbase" : "kernel32";
        }
        // KERNEL32 and KERNELBASE are two modules (V3-B review): each answers with its own handle.
        // Their import policy is unchanged: GetProcAddress on either handle resolves through the
        // registry under that module's name, and the KERNELBASE resolver applies the KERNEL32
        // dispositions (kernel32_provider.cpp, private_win32.cpp).
        const bool always_mapped = n == "kernel32" || n == "kernelbase" || n == "ntdll";
        {
            std::lock_guard lock{mutex};
            for (const auto& m : host_modules) {
                if (m.name == n) {
                    return m.hmodule;
                }
            }
            if (host_modules.size() >= kMaxHostModules) {
                return nullptr;
            }
        }
        HMODULE h = nullptr;
        bool owned = false;
        if (!load && !always_mapped) {
            return nullptr;
        }
        if (always_mapped) {
            h = GetModuleHandleW(n == "kernel32" ? L"kernel32.dll" : n == "kernelbase" ? L"kernelbase.dll" : L"ntdll.dll");
        } else {
            const std::wstring wname = widen_acp(n) + L".dll";
            // Host runtime DLLs come from the system directory only; a guest package can never
            // supply the DLL a HostForwarded import binds to (spec 2.1).
            h = LoadLibraryExW(wname.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            owned = (h != nullptr);
        }
        if (h == nullptr) {
            return nullptr;
        }
        std::lock_guard lock{mutex};
        for (const auto& m : host_modules) {
            if (m.name == n) {
                if (owned) {
                    (void)FreeLibrary(h);
                }
                return m.hmodule;
            }
        }
        host_modules.push_back(HostModuleRef{.name = n, .hmodule = h, .owned = owned});
        if (n == "kernel32") {
            // Natively every KERNEL32 function the guest is forwarded to may live in KERNELBASE:
            // GetModuleHandleEx(FROM_ADDRESS) on such an address names KERNELBASE, so it is known
            // whenever KERNEL32 is (both are mapped in every process; neither reference is owned).
            const bool known = std::any_of(host_modules.begin(), host_modules.end(),
                                           [](const HostModuleRef& m) { return m.name == "kernelbase"; });
            if (HMODULE kb = GetModuleHandleW(L"kernelbase.dll"); !known && kb != nullptr) {
                host_modules.push_back(HostModuleRef{.name = "kernelbase", .hmodule = kb, .owned = false});
            }
        }
        return h;
    } catch (...) {
        return nullptr;
    }
}

std::optional<std::string> GuestRuntime::host_module_name(void* hmodule) const {
    std::lock_guard lock{mutex};
    for (const auto& m : host_modules) {
        if (m.hmodule == hmodule) {
            return m.name;
        }
    }
    return std::nullopt;
}

void* GuestRuntime::provider_module(std::string_view normalized_name) noexcept {
    try {
        if (!is_provider_only_module(normalized_name)) {
            return nullptr;
        }
        std::lock_guard lock{mutex};
        for (const auto& m : host_modules) {
            if (m.provider_only && m.name == normalized_name) {
                return m.hmodule;
            }
        }
        if (host_modules.size() >= kMaxHostModules) {
            return nullptr;
        }
        // Zero-filled, so a reader that takes the handle for an image finds no DOS signature.
        auto tag = std::make_unique<std::array<std::byte, 64>>();
        void* const h = tag->data();
        provider_module_tags.push_back(std::move(tag));
        host_modules.push_back(
            HostModuleRef{.name = std::string{normalized_name}, .hmodule = h, .owned = false, .provider_only = true});
        return h;
    } catch (...) {
        return nullptr;
    }
}

bool GuestRuntime::is_provider_module(void* hmodule) const noexcept {
    try {
        std::lock_guard lock{mutex};
        for (const auto& m : host_modules) {
            if (m.hmodule == hmodule) {
                return m.provider_only;
            }
        }
    } catch (...) {
    }
    return false;
}

void GuestRuntime::release_host_modules() noexcept {
    std::vector<HostModuleRef> mods;
    {
        std::lock_guard lock{mutex};
        mods.swap(host_modules);
    }
    for (auto it = mods.rbegin(); it != mods.rend(); ++it) {
        if (it->owned && it->hmodule != nullptr) {
            (void)FreeLibrary(static_cast<HMODULE>(it->hmodule));
        }
    }
}

void GuestRuntime::record_import(std::string_view provider, std::string_view module, std::string_view symbol,
                                 std::uint16_t ordinal, bool by_ordinal, ImportDisposition d,
                                 std::uintptr_t address, std::string_view reason) noexcept {
    if (ledger != nullptr) {
        ledger->record(ImportRecord{
            .provider = provider,
            .module_name = module,
            .symbol_name = by_ordinal ? std::string_view{} : symbol,
            .ordinal = ordinal,
            .by_ordinal = by_ordinal,
            .disposition = d,
            .reason = reason,
        });
    }
    if (d == ImportDisposition::Rejected) {
        note_rejected_import(module, by_ordinal ? std::string_view{"#ordinal"} : symbol);
        try {
            std::string detail{module};
            detail.push_back('!');
            if (by_ordinal) {
                detail.append("#").append(std::to_string(ordinal));
            } else {
                detail.append(symbol);
            }
            detail.append(" rejected by ").append(provider);
            core::CompatibilityDiagnostics::instance().record(
                core::DiagnosticCategory::UnresolvedImportSymbol, core::ErrorCategory::UnsupportedFeature,
                kImportDiagSubsystem, detail, ordinal);
        } catch (...) {
        }
        return;
    }
    if (address != 0u) {
        try {
            std::lock_guard lock{mutex};
            address_dispositions[address] = {d, std::string{provider}};
        } catch (...) {
        }
    }
}

void GuestRuntime::note_rejected_import(std::string_view module, std::string_view symbol) noexcept {
    try {
        std::lock_guard lock{mutex};
        if (rejected_imports.size() < 256u) {
            rejected_imports.emplace_back(std::string{module}, std::string{symbol});
        }
    } catch (...) {
    }
}

void GuestRuntime::record_refusal(std::string_view what, std::string_view detail) noexcept {
    record_refusal("KERNEL32.dll", what, detail);
}

void GuestRuntime::record_refusal(std::string_view module, std::string_view what, std::string_view detail) noexcept {
#if !defined(NDEBUG)
    if (t_suspend_leaf_held) {
        __fastfail(FAST_FAIL_INVALID_ARG);  // X12: never under the suspension table's leaf lock
    }
#endif
    try {
        std::string d{what};
        d.append(": ").append(detail);
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedPeFeature, core::ErrorCategory::PermissionDenied,
            kRuntimeDiagSubsystem, d);
        std::lock_guard lock{mutex};
        ++runtime_rejections;
        if (refusal_records.size() < kMaxRefusalRecords) {
            refusal_records.push_back(RefusalRecord{std::string{module}, std::string{what}, std::string{detail}});
        } else {
            ++refusal_records_dropped;
        }
    } catch (...) {
    }
}

void GuestRuntime::append_debug_log(std::string line) noexcept {
#if !defined(NDEBUG)
    if (t_suspend_leaf_held) {
        __fastfail(FAST_FAIL_INVALID_ARG);  // X12: never under the suspension table's leaf lock
    }
#endif
    try {
        std::lock_guard lock{mutex};
        if (debug_log.size() >= kMaxDebugLogLines) {
            ++debug_log_dropped;
            return;
        }
        debug_log.push_back(std::move(line));
    } catch (...) {
    }
}

core::Status GuestRuntime::prepare_startup_state(
    const std::vector<std::wstring>& arguments,
    const std::vector<std::pair<std::wstring, std::wstring>>& environment_in) noexcept {
    try {
        if (arguments.size() > 4096u || environment_in.size() > kMaxEnvironmentEntries) {
            return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, "too many guest arguments or variables"));
        }
        cmdline_w.clear();
        append_quoted_argument(cmdline_w, exe_guest_path);
        for (const auto& a : arguments) {
            cmdline_w.push_back(L' ');
            append_quoted_argument(cmdline_w, a);
        }
        cmdline_a = narrow_acp(cmdline_w);
        exe_guest_path_a = narrow_acp(exe_guest_path);
        acmdln = cmdline_a.data();
        wcmdln = cmdline_w.data();

        std::lock_guard lock{mutex};
        environment = environment_in;
        rebuild_environment_views_unlocked();
        return core::Status{};
    } catch (...) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "out of memory preparing guest startup state"));
    }
}

void GuestRuntime::rebuild_environment_views_unlocked() {
    env_block_w.clear();
    env_block_a.clear();
    for (const auto& [k, v] : environment) {
        std::wstring e = k;
        e.push_back(L'=');
        e.append(v);
        env_block_w.append(e);
        env_block_w.push_back(L'\0');
        env_block_a.append(narrow_acp(e));
        env_block_a.push_back('\0');
    }
    env_block_w.push_back(L'\0');
    env_block_a.push_back('\0');
    if (environment.empty()) {
        env_block_w.push_back(L'\0');
        env_block_a.push_back('\0');
    }
}

std::uintptr_t GuestRuntime::guest_module_base_for(const void* p) const noexcept {
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    if (image_base != 0u && a >= image_base && a - image_base < image_size) {
        return image_base;
    }
    if (priv != nullptr) {
        if (const PrivateModule* m = private_module_for(*this, p); m != nullptr) {
            return m->base;
        }
    }
    return 0u;
}

// ---- Threads -----------------------------------------------------------------------------------------

kernel::GuestThreadHooks make_guest_thread_hooks(GuestRuntime& rt, bool is_main) noexcept {
    rt.hook_main = ThreadHookContext{.rt = &rt, .is_main = true};
    rt.hook_worker = ThreadHookContext{.rt = &rt, .is_main = false};
    kernel::GuestThreadHooks h{};
    h.context = is_main ? &rt.hook_main : &rt.hook_worker;
    h.on_start = &hook_on_start;
    h.on_finish = &hook_on_finish;
    h.fault_filter = &hook_fault_filter;
    h.tls_exit = &hook_tls_exit;
    if (rt.priv != nullptr) {
        h.on_init = &hook_on_init;
    }
    return h;
}

namespace {

// SizeOfStackReserve of the host process image (the reservation std::thread threads receive).
[[nodiscard]] std::uint64_t host_image_stack_reserve() noexcept {
    const auto* const base = reinterpret_cast<const std::byte*>(GetModuleHandleW(nullptr));
    if (base == nullptr) {
        return 0u;
    }
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    return nt->OptionalHeader.SizeOfStackReserve;
}

}  // namespace

core::Result<std::uint64_t> guest_stack_reserve(const GuestRuntime& rt, std::uint64_t size,
                                                bool is_reservation) noexcept {
    constexpr std::uint64_t kGranularity = 64ULL * 1024ULL;
    constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
    auto round_up = [](std::uint64_t v, std::uint64_t a) -> std::optional<std::uint64_t> {
        if (v > std::numeric_limits<std::uint64_t>::max() - (a - 1u)) {
            return std::nullopt;
        }
        return (v + (a - 1u)) & ~(a - 1u);
    };
    const std::uint64_t image_reserve = rt.image_stack_reserve;
    std::optional<std::uint64_t> reserve{image_reserve};
    if (size != 0u) {
        if (is_reservation) {
            reserve = round_up(size, kGranularity);
        } else if (size >= image_reserve) {
            // dwStackSize is the commit; a commit at least as large as the image reservation
            // gets a reservation rounded up to 1 MiB (Windows BaseCreateStack rules).
            reserve = round_up(size, kMiB);
        }
    }
    if (!reserve.has_value() || *reserve > kernel::kMaxGuestStackReserve) {
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory,
                                                 "guest thread stack reservation exceeds the supported maximum",
                                                 ERROR_NOT_ENOUGH_MEMORY));
    }
    static const std::uint64_t host_reserve = host_image_stack_reserve();
    // The host default reservation keeps the unchanged std::thread path (descriptor value 0).
    return (*reserve == 0u || *reserve == host_reserve) ? 0u : *reserve;
}

core::Result<CreatedGuestThread> create_guest_thread(
    GuestRuntime& rt, std::uintptr_t entry, std::uint64_t arg, bool is_main, std::string_view debug_name,
    std::uint64_t stack_size, bool stack_is_reservation, bool host_trampoline, bool suspended) noexcept {
    if (rt.threads == nullptr || rt.image_base == 0u) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState, "guest process is not loaded"));
    }
    if (!host_trampoline && (entry < rt.image_base || entry - rt.image_base >= rt.image_size)) {
        // Private runtime: an entry inside one of its modules (e.g. ucrtbase's _beginthreadex
        // thread_start) runs like a trampoline: the thread still leases the EXE (static TLS).
        if (rt.priv != nullptr && private_module_for(rt, reinterpret_cast<const void*>(entry)) != nullptr) {
            host_trampoline = true;
        } else {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "guest thread entry point lies outside the guest image"));
        }
    }
    if (rt.exit_requested() && !is_main) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState, "guest process is exiting"));
    }
    {
        std::unique_lock lock{rt.handles_mutex};
        if (rt.issued_handles.size() >= rt.issued_handle_limit) {
            const std::size_t held = rt.issued_handles.size();
            lock.unlock();
            // V3A-23: a recorded refusal (the caller fails with ERROR_NOT_ENOUGH_MEMORY).
            try {
                rt.record_refusal("CreateThread", std::string{debug_name} + ": handle limit reached - the guest holds " +
                                                      std::to_string(held) +
                                                      " issued handles it has not closed (issued-handle table capacity)");
            } catch (...) {
            }
            return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "guest handle limit reached"));
        }
    }
    kernel::GuestThreadDesc desc{};
    desc.module = rt.exe_module;
    desc.entry_point = core::GuestVirtAddr{entry};
    desc.arg0 = arg;
    desc.anchored_exit = true;
    desc.host_trampoline_entry = host_trampoline;
    // WP-E3 (W2A-6): the image's deferred DLL_PROCESS_ATTACH runs on the guest main thread.
    desc.tls_process_attach = is_main;
    desc.hooks = make_guest_thread_hooks(rt, is_main);
    auto reserve = guest_stack_reserve(rt, stack_size, stack_is_reservation);
    if (!reserve.has_value()) {
        return std::unexpected(reserve.error());
    }
    desc.stack_reserve = *reserve;
    desc.create_suspended = suspended && !is_main;
    try {
        desc.debug_name = std::string{debug_name};
    } catch (...) {
    }
    auto created = rt.threads->create_thread(desc);
    if (!created.has_value()) {
        // X14: never silent. Measured: the kernel's guest handle table (HandleTableConfig::max_handles, 65536) keeps
        // an entry for every thread the guest created until the guest process ends, so the 65536th thread over a
        // guest's lifetime fails here even when the guest closed every handle (natively thread creation is not
        // limited by threads that ended).
        try {
            rt.record_refusal("CreateThread", std::string{debug_name} + ": the guest thread could not be created (" +
                                                  std::string{created.error().message} + ")");
        } catch (...) {
        }
        return std::unexpected(created.error());
    }
    auto dup = rt.threads->duplicate_host_thread_handle(created->second);
    if (!dup.has_value()) {
        // The thread runs regardless; it is drained at teardown.
        std::lock_guard lock{rt.mutex};
        try {
            rt.guest_thread_handles.push_back(created->first);
        } catch (...) {
        }
        return std::unexpected(dup.error());
    }
    CreatedGuestThread out{};
    out.host_handle = *dup;
    out.host_thread_id = GetThreadId(static_cast<HANDLE>(*dup));
    out.guest_id = created->second;
    rt.threads_created.fetch_add(1u, std::memory_order_relaxed);
    if (!is_main) {
        rt.note_service(ServiceKind::Thread);  // CreateThread / _beginthreadex / std::thread
    }
    try {
        {
            std::lock_guard hlock{rt.handles_mutex};
            rt.issued_handles.emplace(
                out.host_handle,
                IssuedHandle{.kind = IssuedKind::Thread, .thread_id = created->second, .guest_handle = created->first});
        }
        std::lock_guard lock{rt.mutex};
        rt.guest_thread_handles.push_back(created->first);
        if (is_main) {
            rt.main_thread_id = created->second;
        }
    } catch (...) {
        (void)CloseHandle(static_cast<HANDLE>(out.host_handle));
        return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, "out of memory tracking guest thread"));
    }
    return out;
}

// ---- Exit path -----------------------------------------------------------------------------------------

void end_current_guest_thread(std::uint32_t code) noexcept {
    // X11: the exit owner inside an exit-owner phase (its FLS callbacks, its static-TLS detach callbacks, the
    // private modules' DLL_PROCESS_DETACH) has no exit anchor; natively an exit path there ends the process at once.
    if (priv::exit_owner_phase_running() && !kernel::GuestThreadManager::current_thread_has_exit_anchor()) {
        priv::end_exit_owner_phase();
    }
    kernel::GuestThreadManager::exit_current_thread(code);
}

namespace {

// X8 (V3B-14): the process exit of a thread inside the loader's DLL_THREAD_DETACH notifications. Measured on
// this machine (Windows 11, release /MD, 5 runs and a debugger run per row): ExitProcess, exit, _exit and
// quick_exit taken in a static-TLS DLL_THREAD_DETACH callback, a thread_local destructor or a DLL's
// DllMain(DLL_THREAD_DETACH) end the process with 0xC0000409 - the loader's fast fail (code 3,
// FAST_FAIL_CORRUPT_LIST_ENTRY) when the exit reaches it; exit()/quick_exit() run their handlers first, no
// DLL_PROCESS_DETACH is delivered. TerminateProcess there ends the process normally with its code, and so does
// every exit path taken in an FLS callback or a DLL_THREAD_ATTACH notification. Applied where the exit
// becomes final (the process-level ExitProcess step); the Abort flavour (TerminateProcess, abort) is unchanged.
// Ends the guest as the fast-fail emulation does (AbortOrTerminate, 0xC0000409, condition and site recorded);
// a fatal end, so no DLL_PROCESS_DETACH runs. Private runtime only. Returns true when it applied.
constexpr std::uint32_t kLoaderFastFailStatus = 0xC0000409u;  // STATUS_STACK_BUFFER_OVERRUN

bool loader_fast_fail_on_exit(GuestRuntime& rt, ExitFlavor flavor) noexcept {
    if (!t_in_thread_detach || flavor == ExitFlavor::Abort || rt.priv == nullptr) {
        return false;
    }
    rt.fatal_end.store(true, std::memory_order_release);
    rt.replace_exit_status(ExitCause::AbortOrTerminate, kLoaderFastFailStatus, 0u);
    std::uint32_t expected = 0u;
    if (rt.priv->fastfail_condition.compare_exchange_strong(expected, kLoaderFastFailStatus,
                                                            std::memory_order_acq_rel)) {
        rt.priv->fastfail_via.store("the loader (process exit inside DLL_THREAD_DETACH, fast-fail code 3)",
                                    std::memory_order_release);
        void* frames[32] = {};
        const USHORT n = RtlCaptureStackBackTrace(1u, 32u, frames, nullptr);
        for (USHORT i = 0; i < n; ++i) {
            if (rt.guest_module_base_for(frames[i]) != 0u) {
                std::uintptr_t none = 0u;
                (void)rt.fast_fail_caller.compare_exchange_strong(none, reinterpret_cast<std::uintptr_t>(frames[i]),
                                                                  std::memory_order_acq_rel);
                break;
            }
        }
    }
    return true;
}

// Everything with a non-trivial destructor lives in here so the [[noreturn]] caller holds only
// trivially destructible locals when it abandons its frame. Every request is final (ExitProcess,
// abort, TerminateProcess(self), fail-fast): the private runtime's exit() and quick_exit() have run
// their handlers and destructors before they reach ExitProcess (begin_private_runtime_exit claimed
// the exit for that thread).
std::uint32_t prepare_process_exit(GuestRuntime& rt, ExitCause cause, std::uint32_t code, ExitFlavor flavor) noexcept {
    // First caller wins.
    const std::uint32_t me = GetCurrentThreadId();
    const bool fatal = flavor == ExitFlavor::Abort;
    if (!rt.claim_exit(cause, code, 0u, /*signal=*/false)) {
        if (!rt.exit_phase_in_progress()) {
            // Cancellation already signalled (or the exit was claimed by a non-exit path that
            // signalled): the process is over; this thread just ends.
            if (fatal && rt.exit_owner_tid.load(std::memory_order_acquire) == me && priv::exit_owner_phase_running()) {
                // X11 (measured): TerminateProcess(self) inside the exiting thread's FLS or DLL_PROCESS_DETACH
                // callbacks ends the process with its own code; exit, _exit, quick_exit and ExitProcess there
                // keep the recorded one. end_current_guest_thread then ends the phase.
                rt.replace_exit_status(cause, code, 0u);
            }
            rt.signal_exit();
            return rt.exit_code_snapshot();
        }
        // ExitProcess/_exit/abort re-entered from the exiting thread's own callbacks, or
        // ExitProcess/TerminateProcess/abort on another thread while they run: natively that call
        // ends the process at once with its own code; the remaining callbacks never run, and this
        // thread is the one the process ends on. (exit()/quick_exit() on another thread while the
        // exit callbacks run blocks in begin_private_runtime_exit and never gets here.)
        if (fatal) {
            rt.fatal_end.store(true, std::memory_order_release);
        }
        rt.replace_exit_status(cause, code, 0u);
        rt.exit_owner_tid.store(me, std::memory_order_release);
        if (loader_fast_fail_on_exit(rt, flavor)) {
            rt.signal_exit();
            return kLoaderFastFailStatus;
        }
        rt.signal_exit();
        return code;
    }
    if (fatal) {
        rt.fatal_end.store(true, std::memory_order_release);
    }
    rt.exit_owner_tid.store(me, std::memory_order_release);
    // Providers make host state safe before the process ends.
    rt.notify_exit_begin();
    if (loader_fast_fail_on_exit(rt, flavor)) {
        rt.signal_exit();
        return kLoaderFastFailStatus;
    }
    rt.signal_exit();
    return code;
}

}  // namespace

namespace {
// Set by note_private_runtime_abort when the private runtime's abort() or terminate() was entered.
thread_local bool t_private_abort = false;
}  // namespace

void note_private_runtime_abort() noexcept {
    t_private_abort = true;
}

void begin_private_runtime_exit(GuestRuntime& rt, std::uint32_t code) noexcept {
    t_private_abort = false;  // e.g. exit() called by a terminate handler or a SIGABRT handler
    const std::uint32_t me = GetCurrentThreadId();
    if (rt.claim_exit(ExitCause::ExitRequested, code, 0u, /*signal=*/false)) {
        rt.exit_owner_tid.store(me, std::memory_order_release);
        // Providers make host state safe for the guest's destructors before any of them runs.
        rt.notify_exit_begin();
        return;
    }
    if (!rt.exit_phase_in_progress()) {
        rt.signal_exit();
        end_current_guest_thread(rt.exit_code_snapshot());
    }
    if (rt.exit_owner_tid.load(std::memory_order_acquire) == me) {
        return;  // nested exit()/quick_exit() from the exiting thread's own callbacks
    }
    // exit()/quick_exit() on another thread while the exit callbacks run: natively it blocks on the
    // runtime's exit lock until the process ends.
    if (rt.exit_event != nullptr) {
        (void)marked_wait_single(static_cast<HANDLE>(rt.exit_event), INFINITE, FALSE);
    }
    end_current_guest_thread(rt.exit_code_snapshot());
}

namespace {

constexpr std::uint32_t kFastFailStatus = 0xC0000409u;  // STATUS_STACK_BUFFER_OVERRUN

// V3B-9: the private runtime's fast-fail emulation records the condition and then ends the guest
// here (AbortOrTerminate, 0xC0000409). Where it was raised is the innermost guest-module frame
// on this thread's stack (the module whose runtime code took the documented fallback: the EXE's
// own __report_gsfailure, ucrtbase's abort, ...). Allocation- and lock-free.
void note_fast_fail_caller(GuestRuntime& rt, ExitFlavor flavor, std::uint32_t code) noexcept {
    if (flavor != ExitFlavor::Abort || code != kFastFailStatus || rt.priv == nullptr ||
        rt.priv->fastfail_condition.load(std::memory_order_acquire) == 0u ||
        rt.fast_fail_caller.load(std::memory_order_acquire) != 0u) {
        return;
    }
    void* frames[32] = {};
    const USHORT n = RtlCaptureStackBackTrace(1u, 32u, frames, nullptr);
    for (USHORT i = 0; i < n; ++i) {
        if (rt.guest_module_base_for(frames[i]) != 0u) {
            std::uintptr_t expected = 0u;
            (void)rt.fast_fail_caller.compare_exchange_strong(expected, reinterpret_cast<std::uintptr_t>(frames[i]),
                                                              std::memory_order_acq_rel);
            return;
        }
    }
}

}  // namespace

void terminate_guest_process(ExitCause cause, std::uint32_t code, ExitFlavor flavor) noexcept {
    if (t_private_abort && cause == ExitCause::ExitRequested && flavor == ExitFlavor::Immediate) {
        // The private runtime's abort()/terminate() without _CALL_REPORTFAULT ends with _exit(3)
        // (ExitProcess); reported as AbortOrTerminate.
        cause = ExitCause::AbortOrTerminate;
    }
    GuestRuntime* const rt = current_runtime();
    std::uint32_t final_code = code;
    if (rt != nullptr) {
        note_fast_fail_caller(*rt, flavor, code);
        final_code = prepare_process_exit(*rt, cause, code, flavor);
    }
    end_current_guest_thread(final_code);
}

std::int32_t apply_guest_fault_filter(GuestRuntime& rt, void* exception_pointers) noexcept {
    // The context the thread's own base-frame filter receives (see make_guest_thread_hooks).
    return hook_fault_filter(t_is_guest_main ? &rt.hook_main : &rt.hook_worker, exception_pointers);
}

void end_guest_thread_for_fault(GuestRuntime& rt, std::uint32_t exit_status, std::uint32_t fault_code) noexcept {
    // A fatal end (W2A-9): no FLS or TLS callback, destructor or exit handler of the guest runs
    // after it, on this or any other thread - natively the process is gone. (The thread-exit rules
    // already run nothing for a thread that ends after exit was signalled; this states the cause.)
    rt.fatal_end.store(true, std::memory_order_release);
    // As hook_on_finish records a fault that reached the base frame (a fault during the exit phase
    // replaces the status the exit path recorded).
    if (!rt.claim_exit(ExitCause::UnhandledFault, exit_status, fault_code) && rt.exit_phase_in_progress()) {
        rt.replace_exit_status(ExitCause::UnhandledFault, exit_status, fault_code);
    }
    rt.signal_exit();
    end_current_guest_thread(exit_status);
}

void exit_thread_if_cancelled() noexcept {
    GuestRuntime* const rt = current_runtime();
    if (rt != nullptr && rt->exit_requested() && kernel::GuestThreadManager::current_thread_has_exit_anchor()) {
        end_current_guest_thread(cancellation_exit_code(*rt));
    }
}

std::uint32_t cancellable_wait(
    void* const* handles, std::uint32_t count, bool wait_all, std::uint32_t timeout_ms, bool alertable) noexcept {
    GuestRuntime* const rt = current_runtime();
    const bool cancellable = rt != nullptr && rt->exit_event != nullptr &&
                             kernel::GuestThreadManager::current_thread_has_exit_anchor();
    if (count == 0u || count > MAXIMUM_WAIT_OBJECTS) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return WAIT_FAILED;
    }
    if (!cancellable) {
        return marked_wait_multiple(count, reinterpret_cast<const HANDLE*>(handles), wait_all ? TRUE : FALSE,
                                    timeout_ms, alertable ? TRUE : FALSE);
    }
    if (!wait_all && count < MAXIMUM_WAIT_OBJECTS) {
        HANDLE arr[MAXIMUM_WAIT_OBJECTS];
        for (std::uint32_t i = 0; i < count; ++i) {
            arr[i] = static_cast<HANDLE>(handles[i]);
        }
        arr[count] = static_cast<HANDLE>(rt->exit_event);
        const DWORD r = marked_wait_multiple(count + 1u, arr, FALSE, timeout_ms, alertable ? TRUE : FALSE);
        if (r == WAIT_OBJECT_0 + count) {
            end_current_guest_thread(cancellation_exit_code(*rt));
        }
        return r;
    }
    // wait-all (or a full handle array): poll in bounded slices so cancellation is observed.
    const ULONGLONG start = GetTickCount64();
    for (;;) {
        DWORD slice = 100u;
        if (timeout_ms != INFINITE) {
            const ULONGLONG elapsed = GetTickCount64() - start;
            if (elapsed >= timeout_ms) {
                slice = 0u;
            } else {
                slice = static_cast<DWORD>(std::min<ULONGLONG>(100u, timeout_ms - elapsed));
            }
        }
        const DWORD r = marked_wait_multiple(count, reinterpret_cast<const HANDLE*>(handles), wait_all ? TRUE : FALSE,
                                             slice, alertable ? TRUE : FALSE);
        if (r != WAIT_TIMEOUT) {
            return r;
        }
        if (rt->exit_requested()) {
            end_current_guest_thread(cancellation_exit_code(*rt));
        }
        if (timeout_ms != INFINITE && GetTickCount64() - start >= timeout_ms) {
            return WAIT_TIMEOUT;
        }
    }
}

}  // namespace pz::abi::detail
