// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X4: stock /MD console guest for the differential tests in tests/m11/m11_x4_tests.cpp. Every mode
// prints only deterministic lines, so the native and the guest output compare byte for byte.
//
//   exit_cb <fls|tl> <cs|srw|mutex|cv|sleep|wait|once> <ret|exit|exitprocess>
//        a worker returns from its entry; in its exit phase (its FLS callback, or the destructor of its
//        thread_local object, which the EXE's static-TLS DLL_THREAD_DETACH callback runs) it blocks: on a
//        critical section / SRW lock / std::mutex the main thread holds, in a condition-variable wait nobody
//        wakes, in Sleep(INFINITE), in a wait for an event nobody sets, or on an INIT_ONCE the main thread
//        is initializing. The main thread then ends the process (return from main, exit(), ExitProcess).
//   ff_reporter <av|raise>
//        the crash-reporter pattern: the application probes PF_FASTFAIL_AVAILABLE itself, installs its own
//        top-level filter, then hands an exception (an access violation, or a raised non-continuable
//        STATUS_STACK_BUFFER_OVERRUN record with one parameter) to UnhandledExceptionFilter from its own
//        __except filter, handles it and carries on.
//   ff_exe <gs|range|scrt>
//        the runtime code compiled into this EXE fast-fails: the /GS cookie check, the range check, and
//        __scrt_fastfail.
//   tls_attach_exit
//        the EXE's own static-TLS callback calls ExitProcess(6) while it receives DLL_PROCESS_ATTACH, before
//        the C runtime starts (the callback is the last one in the image's TLS callback array).
//   ok   prints "ok"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

extern "C" void __cdecl __report_rangecheckfailure(void);
extern "C" void __cdecl __scrt_fastfail(unsigned);

namespace {

void say(const char* s) {
    DWORD n = 0;
    const std::string l = std::string{s} + "\n";
    (void)WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), l.data(), static_cast<DWORD>(l.size()), &n, nullptr);
}

template <typename... A>
void sayf(const char* fmt, A... a) {
    char b[512];
    (void)std::snprintf(b, sizeof(b), fmt, a...);
    say(b);
}

// ---- a worker blocked inside its own exit phase -------------------------------------------------------------

std::string g_kind;
CRITICAL_SECTION g_cs;
SRWLOCK g_srw = SRWLOCK_INIT;
std::mutex g_mutex;
SRWLOCK g_cv_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_cv = CONDITION_VARIABLE_INIT;
HANDLE g_never = nullptr;
INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
HANDLE g_in_callback = nullptr;

BOOL CALLBACK once_fn(PINIT_ONCE, PVOID, PVOID*) {
    return TRUE;
}

void block_in_exit_phase(const char* where) {
    sayf("worker %s blocks (%s)", where, g_kind.c_str());
    SetEvent(g_in_callback);
    if (g_kind == "cs") {
        EnterCriticalSection(&g_cs);
    } else if (g_kind == "srw") {
        AcquireSRWLockExclusive(&g_srw);
    } else if (g_kind == "mutex") {
        g_mutex.lock();
    } else if (g_kind == "cv") {
        AcquireSRWLockExclusive(&g_cv_lock);
        (void)SleepConditionVariableSRW(&g_cv, &g_cv_lock, INFINITE, 0);
    } else if (g_kind == "sleep") {
        Sleep(INFINITE);
    } else if (g_kind == "wait") {
        (void)WaitForSingleObject(g_never, INFINITE);
    } else if (g_kind == "once") {
        (void)InitOnceExecuteOnce(&g_once, &once_fn, nullptr, nullptr);
    }
    sayf("worker %s continues (natively unreachable)", where);
}

void WINAPI fls_cb(PVOID) {
    block_in_exit_phase("FLS callback");
}

struct BlockingTl {
    int used = 0;
    ~BlockingTl() {
        if (used != 0) {
            block_in_exit_phase("thread_local destructor");
        }
    }
};
thread_local BlockingTl t_blocking;

int exit_cb(const std::string& phase, const std::string& kind, const std::string& how) {
    g_kind = kind;
    InitializeCriticalSection(&g_cs);
    g_never = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_in_callback = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    // The main thread holds what the worker's exit phase will wait for.
    if (kind == "cs") {
        EnterCriticalSection(&g_cs);
    } else if (kind == "srw") {
        AcquireSRWLockExclusive(&g_srw);
    } else if (kind == "mutex") {
        g_mutex.lock();
    } else if (kind == "once") {
        BOOL pending = FALSE;
        (void)InitOnceBeginInitialize(&g_once, 0, &pending, nullptr);  // initialization in progress, never completed
    }
    const DWORD fls = FlsAlloc(&fls_cb);
    const bool use_fls = phase == "fls";
    HANDLE h = CreateThread(
        nullptr, 0,
        [](LPVOID p) -> DWORD {
            if (p != nullptr) {
                (void)FlsSetValue(static_cast<DWORD>(reinterpret_cast<std::uintptr_t>(p) - 1u), reinterpret_cast<PVOID>(1));
            } else {
                t_blocking.used = 1;
            }
            say("worker returns from its entry");
            return 0;
        },
        use_fls ? reinterpret_cast<LPVOID>(static_cast<std::uintptr_t>(fls) + 1u) : nullptr, 0, nullptr);
    if (WaitForSingleObject(g_in_callback, 10000) != WAIT_OBJECT_0) {
        say("the worker never reached its exit phase");
        return 9;
    }
    Sleep(100);  // the worker is blocked now
    CloseHandle(h);
    if (how == "exitprocess") {
        say("main calls ExitProcess(41)");
        ExitProcess(41);
    }
    if (how == "exit") {
        say("main calls exit(42)");
        std::exit(42);
    }
    say("main returns 43");
    return 43;
}

// ---- the crash-reporter pattern ---------------------------------------------------------------------------------

LONG WINAPI top_filter(EXCEPTION_POINTERS* ep) {
    sayf("top-level filter: code=0x%08lX", ep->ExceptionRecord->ExceptionCode);
    return EXCEPTION_EXECUTE_HANDLER;
}

int report_filter(EXCEPTION_POINTERS* ep) {
    const LONG r = UnhandledExceptionFilter(ep);
    sayf("UnhandledExceptionFilter returned %ld", r);
    return EXCEPTION_EXECUTE_HANDLER;
}

int ff_reporter(const std::string& how) {
    // Crash-reporting libraries probe the feature to decide how they report. Natively it is present.
    sayf("probe PF_FASTFAIL_AVAILABLE=%d", IsProcessorFeaturePresent(PF_FASTFAIL_AVAILABLE) ? 1 : 0);
    (void)SetUnhandledExceptionFilter(&top_filter);
    if (how == "raise_nofilter") {
        // The reporter takes its own filter away again before it reports (the step the runtime's own
        // fast-fail fallback also takes); the record is still not one the runtime code raises itself.
        (void)SetUnhandledExceptionFilter(nullptr);
    }
    __try {
        if (how == "raise" || how == "raise_nofilter") {
            const ULONG_PTR p[1] = {2u};
            RaiseException(0xC0000409u, EXCEPTION_NONCONTINUABLE, 1u, p);
        } else {
            *static_cast<volatile int*>(nullptr) = 1;
        }
    } __except (report_filter(GetExceptionInformation())) {
        say("handled; main carries on");
    }
    say("main returns 0");
    return 0;
}

// ---- the EXE's own runtime code fast-fails ----------------------------------------------------------------------

char g_gs_src[128];

__declspec(noinline) void gs_victim(std::size_t n) {
    char buf[16];
    std::memcpy(buf, g_gs_src, n);  // /GS: the cookie check at return fails
    volatile char sink = buf[1];
    (void)sink;
}

int ff_exe(const std::string& how) {
    sayf("EXE runtime fast-fail: %s", how.c_str());
    if (how == "gs") {
        std::memset(g_gs_src, 'A', sizeof g_gs_src);
        gs_victim(sizeof g_gs_src);
    } else if (how == "range") {
        __report_rangecheckfailure();
    } else if (how == "scrt") {
        __scrt_fastfail(FAST_FAIL_FATAL_APP_EXIT);
    }
    say("returned (natively unreachable)");
    return 7;
}

// ---- the EXE's static-TLS callback ends the process during DLL_PROCESS_ATTACH -----------------------------------

bool tls_attach_exit_mode() {
    const char* cl = GetCommandLineA();
    return cl != nullptr && std::strstr(cl, " tls_attach_exit") != nullptr;
}

void NTAPI tls_cb(PVOID, DWORD reason, PVOID) {
    if (!tls_attach_exit_mode()) {
        return;
    }
    if (reason == DLL_PROCESS_ATTACH) {
        say("TLS callback: DLL_PROCESS_ATTACH calls ExitProcess(6)");
        ExitProcess(6);
    }
    if (reason == DLL_PROCESS_DETACH) {
        say("TLS callback: DLL_PROCESS_DETACH");
    }
}

}  // namespace

#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:x4_tls_cb_ptr")
#pragma const_seg(".CRT$XLY")
extern "C" const PIMAGE_TLS_CALLBACK x4_tls_cb_ptr = &tls_cb;
#pragma const_seg()

int main(int argc, char** argv) {
    const std::string m = argc > 1 ? argv[1] : "";
    const std::string a1 = argc > 2 ? argv[2] : "";
    const std::string a2 = argc > 3 ? argv[3] : "";
    const std::string a3 = argc > 4 ? argv[4] : "";
    if (m == "exit_cb") return exit_cb(a1, a2, a3);
    if (m == "ff_reporter") return ff_reporter(a1);
    if (m == "ff_exe") return ff_exe(a1);
    if (m == "tls_attach_exit") {
        say("main runs (natively unreachable)");
        return 7;
    }
    if (m == "ok") {
        say("ok");
        return 0;
    }
    return 2;
}
