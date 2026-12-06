// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X1 guest: differential probes for the private-runtime Win32 surface (ADR-062). A stock /MD
// console program; every differential mode runs natively and as a private-runtime guest, and the tests
// compare the two outputs line by line. Output goes through WriteFile on the standard output handle read
// at startup.
//
//   initonce            InitOnceBeginInitialize / InitOnceComplete / InitOnceExecuteOnce / InitOnceInitialize:
//                       synchronous, asynchronous, INIT_ONCE_CHECK_ONLY, INIT_ONCE_INIT_FAILED, context low
//                       bits, invalid flags, error codes; two-thread hand-over (complete / init failed)
//   tp_invalid <case>   a thread-pool object value that was never issued (forged in guest memory, NULL,
//                       unmapped, used after close) passed to one thread-pool function inside __try:
//                       prints the exception code the guest's own handler sees
//   tp_close_running    CloseThreadpoolWork / Timer while the callback runs, then waits (must stay sane)
//   regpredef           RegCloseKey on every predefined key and on non-keys
//   stdin_echo          reads standard input to its end with ReadFile and prints what it got (pipe / file)
//   vmem2               VirtualQuery / VirtualProtect on stack, VirtualAlloc'd interior pages, heap interior
//   paths2              in-package names with trailing dots / spaces and directory opens (CreateFile,
//                       GetFileAttributes, FindFirstFile agree)
//   escape2             names that leave the package combined with trailing dots / spaces (private: refused)
//   modules2            GetModuleHandle answers for KERNEL32 / KERNELBASE (compared as identities)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

HANDLE g_out = nullptr;

void say(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    DWORD w = 0;
    if (n > 0) {
        (void)WriteFile(g_out, buf, static_cast<DWORD>(n), &w, nullptr);
    }
}

// ---- initonce ---------------------------------------------------------------------------------------------

void bi(const char* what, INIT_ONCE* o, DWORD flags, bool with_ctx = true) {
    BOOL pending = 7;
    void* ctx = reinterpret_cast<void*>(0x5550);
    SetLastError(0);
    const BOOL r = InitOnceBeginInitialize(o, flags, &pending, with_ctx ? &ctx : nullptr);
    const DWORD e = GetLastError();
    say("%s: begin r=%d err=%lu pending=%d ctx=%p\n", what, r ? 1 : 0, e, pending, ctx);
}

void co(const char* what, INIT_ONCE* o, DWORD flags, void* ctx) {
    SetLastError(0);
    const BOOL r = InitOnceComplete(o, flags, ctx);
    const DWORD e = GetLastError();
    say("%s: complete r=%d err=%lu\n", what, r ? 1 : 0, e);
}

volatile LONG g_calls = 0;
void* g_cb_ctx = nullptr;
BOOL g_cb_ret = TRUE;
DWORD g_cb_err = 0;

BOOL CALLBACK once_cb(PINIT_ONCE, PVOID param, PVOID* ctx) {
    InterlockedIncrement(&g_calls);
    if (ctx != nullptr) {
        *ctx = g_cb_ctx;
    }
    if (g_cb_err != 0) {
        SetLastError(g_cb_err);
    }
    say("  cb param=%p ctxptr=%d\n", param, ctx != nullptr ? 1 : 0);
    return g_cb_ret;
}

DWORD g_eo_code = 0;

int eo_filter(DWORD code) {
    g_eo_code = code;
    return EXCEPTION_EXECUTE_HANDLER;
}

// No C++ objects in this frame (__try).
void eo(const char* what, INIT_ONCE* o, bool with_ctx = true) {
    void* ctx = reinterpret_cast<void*>(0x5550);
    g_calls = 0;
    SetLastError(0);
    __try {
        const BOOL r = InitOnceExecuteOnce(o, once_cb, reinterpret_cast<PVOID>(0x77), with_ctx ? &ctx : nullptr);
        const DWORD e = GetLastError();
        say("%s: exec r=%d err=%lu calls=%ld ctx=%p\n", what, r ? 1 : 0, e, g_calls, ctx);
    } __except (eo_filter(GetExceptionCode())) {
        say("%s: exec raised 0x%08lX calls=%ld\n", what, g_eo_code, g_calls);
    }
}

INIT_ONCE g_t = INIT_ONCE_STATIC_INIT;
// Set by A after it printed the result of its InitOnceComplete: B, which that call wakes, prints only
// afterwards, so the order of the two lines does not depend on scheduling (it raced natively too).
HANDLE g_step = nullptr;
volatile LONG g_b_state = 0;

DWORD WINAPI waiter_b(LPVOID) {
    BOOL pending = 7;
    void* ctx = nullptr;
    InterlockedExchange(&g_b_state, 1);
    const BOOL r = InitOnceBeginInitialize(&g_t, 0, &pending, &ctx);
    InterlockedExchange(&g_b_state, 2);
    WaitForSingleObject(g_step, INFINITE);
    say("B: begin r=%d pending=%d ctx=%p\n", r ? 1 : 0, pending, ctx);
    if (r && pending) {
        (void)InitOnceComplete(&g_t, 0, reinterpret_cast<void*>(0xB000));
        say("B: completed\n");
    }
    return 0;
}

void two_threads(DWORD complete_flags, void* complete_ctx) {
    InitOnceInitialize(&g_t);
    g_b_state = 0;
    g_step = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    BOOL pending = 7;
    void* ctx = nullptr;
    const BOOL r = InitOnceBeginInitialize(&g_t, 0, &pending, &ctx);
    say("A: begin r=%d pending=%d\n", r ? 1 : 0, pending);
    HANDLE b = CreateThread(nullptr, 0, waiter_b, nullptr, 0, nullptr);
    while (g_b_state == 0) {
        Sleep(1);
    }
    Sleep(100);
    say("A: B blocked=%d\n", g_b_state == 1 ? 1 : 0);
    // CHECK_ONLY from A while its own initialization is pending.
    pending = 7;
    SetLastError(0);
    const BOOL c = InitOnceBeginInitialize(&g_t, INIT_ONCE_CHECK_ONLY, &pending, &ctx);
    say("A: check r=%d err=%lu pending=%d\n", c ? 1 : 0, GetLastError(), pending);
    SetLastError(0);
    const BOOL d = InitOnceComplete(&g_t, complete_flags, complete_ctx);
    say("A: complete r=%d err=%lu\n", d ? 1 : 0, GetLastError());
    SetEvent(g_step);
    WaitForSingleObject(b, INFINITE);
    CloseHandle(b);
    CloseHandle(g_step);
    g_step = nullptr;
    pending = 7;
    ctx = nullptr;
    const BOOL f = InitOnceBeginInitialize(&g_t, INIT_ONCE_CHECK_ONLY, &pending, &ctx);
    say("A: final check r=%d pending=%d ctx=%p\n", f ? 1 : 0, pending, ctx);
}

int mode_initonce() {
    INIT_ONCE o = INIT_ONCE_STATIC_INIT;
    say("ctx reserved bits=%d\n", INIT_ONCE_CTX_RESERVED_BITS);
    // Parameter validation against state (fresh object).
    INIT_ONCE z = INIT_ONCE_STATIC_INIT;
    co("s0 complete low bits fresh", &z, 0, reinterpret_cast<void*>(0x1001));
    co("s0 complete failed with ctx fresh", &z, INIT_ONCE_INIT_FAILED, reinterpret_cast<void*>(0x1000));
    co("s0 complete bad flags fresh", &z, 8, nullptr);
    co("s0 complete async low bits fresh", &z, INIT_ONCE_ASYNC, reinterpret_cast<void*>(0x1001));
    co("s0 complete failed fresh", &z, INIT_ONCE_INIT_FAILED, nullptr);
    bi("s0 bad flags check|async|4", &z, INIT_ONCE_CHECK_ONLY | 4);
    // Synchronous.
    bi("s1 check fresh", &o, INIT_ONCE_CHECK_ONLY);
    co("s1 complete fresh", &o, 0, reinterpret_cast<void*>(0x1000));
    co("s1 complete async fresh", &o, INIT_ONCE_ASYNC, reinterpret_cast<void*>(0x1000));
    bi("s1 bad flags 4", &o, 4);
    bi("s1 bad flags check|async", &o, INIT_ONCE_CHECK_ONLY | INIT_ONCE_ASYNC);
    bi("s1 begin", &o, 0);
    bi("s1 check pending", &o, INIT_ONCE_CHECK_ONLY);
    bi("s1 async while sync pending", &o, INIT_ONCE_ASYNC);
    co("s1 complete async while sync", &o, INIT_ONCE_ASYNC, reinterpret_cast<void*>(0x1000));
    co("s1 complete bad flags", &o, 8, reinterpret_cast<void*>(0x1000));
    co("s1 complete failed|async", &o, INIT_ONCE_INIT_FAILED | INIT_ONCE_ASYNC, nullptr);
    co("s1 complete low bits 1", &o, 0, reinterpret_cast<void*>(0x1001));
    co("s1 complete low bits 2", &o, 0, reinterpret_cast<void*>(0x1002));
    co("s1 complete failed with ctx", &o, INIT_ONCE_INIT_FAILED, reinterpret_cast<void*>(0x1000));
    co("s1 complete", &o, 0, reinterpret_cast<void*>(0x1000));
    bi("s1 begin done", &o, 0);
    bi("s1 begin done no ctx", &o, 0, false);
    bi("s1 check done", &o, INIT_ONCE_CHECK_ONLY);
    bi("s1 async after sync done", &o, INIT_ONCE_ASYNC);
    co("s1 complete again", &o, 0, reinterpret_cast<void*>(0x2000));
    co("s1 complete async again", &o, INIT_ONCE_ASYNC, reinterpret_cast<void*>(0x2000));
    co("s1 complete failed after done", &o, INIT_ONCE_INIT_FAILED, nullptr);
    co("s1 complete low bits after done", &o, 0, reinterpret_cast<void*>(0x2001));
    co("s1 complete bad flags after done", &o, 8, nullptr);
    co("s1 complete async low bits after done", &o, INIT_ONCE_ASYNC, reinterpret_cast<void*>(0x2001));
    bi("s1 bad flags after done", &o, 4);
    eo("s1 exec after done", &o);
    // Synchronous, failed, then retried.
    INIT_ONCE f = INIT_ONCE_STATIC_INIT;
    bi("s2 begin", &f, 0);
    co("s2 complete failed", &f, INIT_ONCE_INIT_FAILED, nullptr);
    bi("s2 check after failed", &f, INIT_ONCE_CHECK_ONLY);
    bi("s2 begin again", &f, 0);
    co("s2 complete null ctx", &f, 0, nullptr);
    bi("s2 begin done", &f, 0);
    // Asynchronous.
    INIT_ONCE a = INIT_ONCE_STATIC_INIT;
    bi("a1 begin", &a, INIT_ONCE_ASYNC);
    bi("a1 begin second", &a, INIT_ONCE_ASYNC);
    bi("a1 sync while async", &a, 0);
    bi("a1 check while async", &a, INIT_ONCE_CHECK_ONLY);
    co("a1 complete sync while async", &a, 0, reinterpret_cast<void*>(0x3000));
    co("a1 complete failed while async", &a, INIT_ONCE_INIT_FAILED, nullptr);
    co("a1 complete low bits", &a, INIT_ONCE_ASYNC, reinterpret_cast<void*>(0x3003));
    co("a1 complete", &a, INIT_ONCE_ASYNC, reinterpret_cast<void*>(0x3000));
    co("a1 complete loser", &a, INIT_ONCE_ASYNC, reinterpret_cast<void*>(0x4000));
    bi("a1 begin done", &a, INIT_ONCE_ASYNC);
    bi("a1 sync begin done", &a, 0);
    bi("a1 check done", &a, INIT_ONCE_CHECK_ONLY);
    eo("a1 exec done", &a);
    INIT_ONCE a2 = INIT_ONCE_STATIC_INIT;
    co("a2 complete async without begin", &a2, INIT_ONCE_ASYNC, reinterpret_cast<void*>(0x5000));
    bi("a2 check", &a2, INIT_ONCE_CHECK_ONLY);
    // ExecuteOnce.
    INIT_ONCE e = INIT_ONCE_STATIC_INIT;
    g_cb_ctx = reinterpret_cast<void*>(0x6000);
    g_cb_ret = FALSE;
    g_cb_err = 1234;
    eo("e1 exec failing", &e);
    bi("e1 check after failing", &e, INIT_ONCE_CHECK_ONLY);
    g_cb_err = 0;
    SetLastError(77);
    eo("e1 exec failing no error", &e);
    g_cb_ret = TRUE;
    g_cb_ctx = reinterpret_cast<void*>(0x6000);
    eo("e1 exec no ctx", &e, false);
    eo("e1 exec done", &e);
    eo("e1 exec done no ctx", &e, false);
    INIT_ONCE e2 = INIT_ONCE_STATIC_INIT;
    g_cb_ctx = nullptr;
    eo("e2 exec null ctx", &e2);
    // InitOnceInitialize resets.
    InitOnceInitialize(&e);
    bi("e1 check after initialize", &e, INIT_ONCE_CHECK_ONLY);
    // Two threads: hand-over on completion and on failure.
    two_threads(0, reinterpret_cast<void*>(0xA000));
    two_threads(INIT_ONCE_INIT_FAILED, nullptr);
    say("initonce done\n");
    return 0;
}

// Conditions that end the process natively (not catchable by the guest's frame handlers).
int mode_initonce_fatal(const char* which) {
    INIT_ONCE o = INIT_ONCE_STATIC_INIT;
    if (std::strcmp(which, "async_pending") == 0) {
        bi("begin async", &o, INIT_ONCE_ASYNC);
        eo("exec while async", &o);
    } else if (std::strcmp(which, "low_bits") == 0) {
        g_cb_ctx = reinterpret_cast<void*>(0x6001);
        g_cb_ret = TRUE;
        eo("exec low bits", &o);
    } else if (std::strcmp(which, "null_fn") == 0) {
        __try {
            (void)InitOnceExecuteOnce(&o, nullptr, nullptr, nullptr);
            say("returned\n");
        } __except (eo_filter(GetExceptionCode())) {
            say("null fn raised 0x%08lX\n", g_eo_code);
        }
    } else if (std::strcmp(which, "null_pending") == 0) {
        __try {
            (void)InitOnceBeginInitialize(&o, 0, nullptr, nullptr);
            say("returned\n");
        } __except (eo_filter(GetExceptionCode())) {
            say("null pending raised 0x%08lX\n", g_eo_code);
        }
    }
    say("survived\n");
    return 0;
}

// ---- thread pool: values that were never issued -------------------------------------------------------------

struct Forged {
    void* words[16];
};
Forged g_forged{};

VOID CALLBACK work_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {}
VOID CALLBACK timer_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_TIMER) {}
VOID CALLBACK wait_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WAIT, TP_WAIT_RESULT) {}

DWORD g_code = 0;

int filter(DWORD code) {
    g_code = code;
    return EXCEPTION_EXECUTE_HANDLER;
}

void* value_for(const char* kind) {
    if (std::strcmp(kind, "forged") == 0) {
        return &g_forged;
    }
    if (std::strcmp(kind, "null") == 0) {
        return nullptr;
    }
    if (std::strcmp(kind, "unmapped") == 0) {
        void* p = VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        VirtualFree(p, 0, MEM_RELEASE);
        return p;
    }
    return nullptr;
}

// One call inside __try (no C++ objects in this frame).
void tp_call(const char* fn, void* v) {
    g_code = 0;
    __try {
        if (std::strcmp(fn, "SubmitThreadpoolWork") == 0) {
            SubmitThreadpoolWork(static_cast<PTP_WORK>(v));
        } else if (std::strcmp(fn, "WaitForThreadpoolWorkCallbacks") == 0) {
            WaitForThreadpoolWorkCallbacks(static_cast<PTP_WORK>(v), FALSE);
        } else if (std::strcmp(fn, "CloseThreadpoolWork") == 0) {
            CloseThreadpoolWork(static_cast<PTP_WORK>(v));
        } else if (std::strcmp(fn, "SetThreadpoolTimer") == 0) {
            FILETIME due{};
            SetThreadpoolTimer(static_cast<PTP_TIMER>(v), &due, 0, 0);
        } else if (std::strcmp(fn, "WaitForThreadpoolTimerCallbacks") == 0) {
            WaitForThreadpoolTimerCallbacks(static_cast<PTP_TIMER>(v), FALSE);
        } else if (std::strcmp(fn, "CloseThreadpoolTimer") == 0) {
            CloseThreadpoolTimer(static_cast<PTP_TIMER>(v));
        } else if (std::strcmp(fn, "SetThreadpoolWait") == 0) {
            SetThreadpoolWait(static_cast<PTP_WAIT>(v), nullptr, nullptr);
        } else if (std::strcmp(fn, "WaitForThreadpoolWaitCallbacks") == 0) {
            WaitForThreadpoolWaitCallbacks(static_cast<PTP_WAIT>(v), FALSE);
        } else if (std::strcmp(fn, "CloseThreadpoolWait") == 0) {
            CloseThreadpoolWait(static_cast<PTP_WAIT>(v));
        }
        say("%s returned\n", fn);
    } __except (filter(GetExceptionCode())) {
        say("%s raised 0x%08lX\n", fn, g_code);
    }
}

int mode_tp_invalid(const char* kind) {
    static const char* const kFns[] = {
        "SubmitThreadpoolWork", "WaitForThreadpoolWorkCallbacks", "CloseThreadpoolWork",
        "SetThreadpoolTimer",   "WaitForThreadpoolTimerCallbacks", "CloseThreadpoolTimer",
        "SetThreadpoolWait",    "WaitForThreadpoolWaitCallbacks", "CloseThreadpoolWait",
    };
    if (std::strcmp(kind, "closed") == 0) {
        // Use after close: each function on an object of its own kind that was already closed.
        for (const char* fn : kFns) {
            void* v = nullptr;
            if (std::strstr(fn, "Work") != nullptr) {
                PTP_WORK w = CreateThreadpoolWork(work_cb, nullptr, nullptr);
                CloseThreadpoolWork(w);
                v = w;
            } else if (std::strstr(fn, "Timer") != nullptr) {
                PTP_TIMER t = CreateThreadpoolTimer(timer_cb, nullptr, nullptr);
                CloseThreadpoolTimer(t);
                v = t;
            } else {
                PTP_WAIT t = CreateThreadpoolWait(wait_cb, nullptr, nullptr);
                CloseThreadpoolWait(t);
                v = t;
            }
            tp_call(fn, v);
        }
    } else if (std::strcmp(kind, "crossed") == 0) {
        // An object of another kind (a live work object passed to the timer / wait functions).
        PTP_WORK w = CreateThreadpoolWork(work_cb, nullptr, nullptr);
        for (const char* fn : kFns) {
            if (std::strstr(fn, "Work") == nullptr) {
                tp_call(fn, w);
            }
        }
        CloseThreadpoolWork(w);
    } else {
        void* const v = value_for(kind);
        for (const char* fn : kFns) {
            tp_call(fn, v);
        }
    }
    say("tp_invalid done\n");
    return 0;
}

// The guest's own unhandled exception: SubmitThreadpoolWork(forged) without a handler ends the process.
int mode_tp_unhandled() {
    say("submitting\n");
    SubmitThreadpoolWork(reinterpret_cast<PTP_WORK>(&g_forged));
    say("returned\n");
    return 0;
}

volatile LONG g_in_cb = 0;
volatile LONG g_release = 0;
volatile LONG g_cb_done = 0;

VOID CALLBACK slow_work(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    InterlockedExchange(&g_in_cb, 1);
    while (g_release == 0) {
        Sleep(1);
    }
    InterlockedIncrement(&g_cb_done);
}

VOID CALLBACK slow_timer(PTP_CALLBACK_INSTANCE, PVOID, PTP_TIMER) {
    InterlockedExchange(&g_in_cb, 1);
    while (g_release == 0) {
        Sleep(1);
    }
    InterlockedIncrement(&g_cb_done);
}

int mode_tp_close_running() {
    PTP_WORK w = CreateThreadpoolWork(slow_work, nullptr, nullptr);
    SubmitThreadpoolWork(w);
    while (g_in_cb == 0) {
        Sleep(1);
    }
    CloseThreadpoolWork(w);  // closed while its callback runs
    say("work closed while running\n");
    InterlockedExchange(&g_release, 1);
    while (g_cb_done < 1) {
        Sleep(1);
    }
    say("work callback finished\n");
    g_in_cb = 0;
    g_release = 0;
    PTP_TIMER t = CreateThreadpoolTimer(slow_timer, nullptr, nullptr);
    FILETIME due{};
    ULARGE_INTEGER u{};
    u.QuadPart = static_cast<ULONGLONG>(-1LL * 10000);
    due.dwLowDateTime = u.LowPart;
    due.dwHighDateTime = u.HighPart;
    SetThreadpoolTimer(t, &due, 0, 0);
    while (g_in_cb == 0) {
        Sleep(1);
    }
    CloseThreadpoolTimer(t);
    say("timer closed while running\n");
    InterlockedExchange(&g_release, 1);
    while (g_cb_done < 2) {
        Sleep(1);
    }
    say("timer callback finished\n");
    // Wait on callbacks of a live work object while another thread closes it after the wait began.
    g_in_cb = 0;
    g_release = 0;
    PTP_WORK w2 = CreateThreadpoolWork(slow_work, nullptr, nullptr);
    SubmitThreadpoolWork(w2);
    while (g_in_cb == 0) {
        Sleep(1);
    }
    InterlockedExchange(&g_release, 1);
    WaitForThreadpoolWorkCallbacks(w2, FALSE);
    say("waited, done=%ld\n", g_cb_done);
    CloseThreadpoolWork(w2);
    say("tp_close_running done\n");
    return 0;
}

// ---- registry ---------------------------------------------------------------------------------------------------

int mode_regpredef() {
    HMODULE adv = LoadLibraryW(L"advapi32.dll");
    using Close = LSTATUS(WINAPI*)(HKEY);
    const auto close = reinterpret_cast<Close>(GetProcAddress(adv, "RegCloseKey"));
    if (close == nullptr) {
        say("RegCloseKey missing\n");
        return 1;
    }
    const std::uintptr_t keys[] = {0x80000000u, 0x80000001u, 0x80000002u, 0x80000003u, 0x80000004u, 0x80000005u,
                                   0x80000006u, 0x80000007u, 0x80000050u, 0x80000060u, 0x80000008u, 0x80000051u};
    for (const std::uintptr_t k : keys) {
        // Predefined keys are sign-extended 32-bit values; the zero-extended value is not a key.
        const auto sx = static_cast<std::uintptr_t>(static_cast<std::intptr_t>(static_cast<LONG>(k)));
        say("RegCloseKey(0x%llx)=%ld\n", static_cast<unsigned long long>(sx), close(reinterpret_cast<HKEY>(sx)));
        say("RegCloseKey(zx 0x%llx)=%ld\n", static_cast<unsigned long long>(k), close(reinterpret_cast<HKEY>(k)));
    }
    say("RegCloseKey(0)=%ld\n", close(nullptr));
    return 0;
}

// ---- standard input -----------------------------------------------------------------------------------------

int mode_stdin_echo() {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    say("type=%lu\n", GetFileType(in));
    char buf[7];
    for (int i = 0; i < 64; ++i) {
        DWORD n = 0;
        SetLastError(0);
        const BOOL ok = ReadFile(in, buf, sizeof(buf), &n, nullptr);
        const DWORD e = GetLastError();
        for (DWORD k = 0; k < n; ++k) {
            if (buf[k] == '\r' || buf[k] == '\n') {
                buf[k] = '_';
            }
        }
        say("read ok=%d n=%lu err=%lu data=%.*s\n", ok ? 1 : 0, n, ok ? 0ul : e, static_cast<int>(n), buf);
        if (!ok || n == 0) {
            break;
        }
    }
    // A zero-byte read.
    DWORD z = 9;
    SetLastError(0);
    const BOOL zok = ReadFile(in, buf, 0, &z, nullptr);
    say("zero ok=%d n=%lu err=%lu\n", zok ? 1 : 0, z, zok ? 0ul : GetLastError());
    return 0;
}

// ---- memory -----------------------------------------------------------------------------------------------------

void vq(const char* what, const void* p) {
    MEMORY_BASIC_INFORMATION mbi{};
    SetLastError(0);
    const SIZE_T r = VirtualQuery(p, &mbi, sizeof(mbi));
    say("VirtualQuery(%s) ok=%d err=%lu state=0x%lx prot=0x%lx\n", what, r != 0 ? 1 : 0, r != 0 ? 0ul : GetLastError(),
        r != 0 ? mbi.State : 0ul, r != 0 ? mbi.Protect : 0ul);
}

void vp(const char* what, void* p, SIZE_T n, DWORD prot) {
    DWORD old = 0;
    SetLastError(0);
    const BOOL ok = VirtualProtect(p, n, prot, &old);
    say("VirtualProtect(%s,0x%lx) ok=%d err=%lu old=0x%lx\n", what, prot, ok ? 1 : 0, ok ? 0ul : GetLastError(),
        ok ? old : 0ul);
}

int mode_vmem2() {
    int local = 0;
    vq("stack", &local);
    unsigned char* const va = static_cast<unsigned char*>(VirtualAlloc(nullptr, 3 * 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (va == nullptr) {
        say("VirtualAlloc failed\n");
        return 1;
    }
    vq("valloc+4096", va + 4096);
    vp("valloc+4096", va + 4096, 4096, PAGE_READONLY);
    vq("valloc+4096 after", va + 4096);
    vp("valloc+4096", va + 4096, 4096, PAGE_READWRITE);
    vp("valloc last byte", va + 3 * 4096 - 1, 1, PAGE_READONLY);
    vp("valloc last byte", va + 3 * 4096 - 1, 1, PAGE_READWRITE);
    va[3 * 4096 - 1] = 1;
    unsigned char* const big = static_cast<unsigned char*>(std::malloc(1 << 20));  // a large heap block
    unsigned char* const small = static_cast<unsigned char*>(std::malloc(100));
    if (big != nullptr && small != nullptr) {
        vq("heap small+50", small + 50);
        vq("heap big+65536", big + 65536);
        vp("heap big+65536", big + 65536, 16, PAGE_READWRITE);
        big[65536] = 1;
        small[50] = 1;
    }
    std::free(big);
    std::free(small);
    VirtualFree(va, 0, MEM_RELEASE);
    say("vmem2 done\n");
    return 0;
}

// ---- paths ------------------------------------------------------------------------------------------------------

void try_open(const char* name, DWORD access = GENERIC_READ, DWORD flags = 0) {
    SetLastError(0);
    HANDLE h = CreateFileA(name, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        say("open[%s] ok=0 err=%lu\n", name, GetLastError());
        return;
    }
    char buf[64] = {};
    DWORD n = 0;
    const DWORD type = GetFileType(h);
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL bi_ok = GetFileInformationByHandle(h, &info);
    const BOOL r = (flags & FILE_FLAG_BACKUP_SEMANTICS) != 0 ? TRUE : ReadFile(h, buf, sizeof(buf) - 1, &n, nullptr);
    say("open[%s] ok=1 type=%lu info=%d dir=%d read=%d data=%s\n", name, type, bi_ok ? 1 : 0,
        bi_ok && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? 1 : 0, r ? 1 : 0, buf);
    CloseHandle(h);
}

void try_attr(const char* name) {
    SetLastError(0);
    const DWORD a = GetFileAttributesA(name);
    say("attr[%s] ok=%d err=%lu dir=%d\n", name, a != INVALID_FILE_ATTRIBUTES ? 1 : 0,
        a != INVALID_FILE_ATTRIBUTES ? 0ul : GetLastError(),
        a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0 ? 1 : 0);
}

void try_find(const char* pattern) {
    WIN32_FIND_DATAA fd{};
    SetLastError(0);
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        say("find[%s] ok=0 err=%lu\n", pattern, GetLastError());
        return;
    }
    say("find[%s] ok=1 first=%s\n", pattern, fd.cFileName);
    FindClose(h);
}

int mode_paths2() {
    const char* const names[] = {"x1_data.txt",       "x1_data.txt...",    "x1_data.txt . .",  "x1_sub. .\\x1_inner.txt",
                                 "x1_sub\\x1_inner.txt.", "x1_sub",        "x1_sub.",          "x1_sub\\",
                                 "x1_nodir\\x1_inner.txt", "x1_nodir.\\x1_inner.txt", "x1_sub\\x1_nofile.txt",
                                 "x1_data.txt\\x1_inner.txt", ".\\x1_sub\\.\\x1_inner.txt"};
    for (const char* n : names) {
        try_open(n);
        try_attr(n);
    }
    try_open("x1_sub", GENERIC_READ, FILE_FLAG_BACKUP_SEMANTICS);
    try_open("x1_sub.", GENERIC_READ, FILE_FLAG_BACKUP_SEMANTICS);
    try_open("x1_sub\\", GENERIC_READ, FILE_FLAG_BACKUP_SEMANTICS);
    try_open(".", GENERIC_READ, FILE_FLAG_BACKUP_SEMANTICS);
    try_open("x1_sub", FILE_READ_ATTRIBUTES, FILE_FLAG_BACKUP_SEMANTICS);
    try_open("x1_sub", 0, FILE_FLAG_BACKUP_SEMANTICS);
    try_open("x1_data.txt", GENERIC_READ, FILE_FLAG_BACKUP_SEMANTICS);
    try_open("x1_nodir", GENERIC_READ, FILE_FLAG_BACKUP_SEMANTICS);
    try_find("x1_sub. \\*.txt");
    try_find("x1_sub\\x1_inner.txt.");
    try_find("x1_nodir\\*.txt");
    try_find("x1_missing*.txt");
    return 0;
}

// Private-mode only (natively these leave the package): every one must be refused.
int mode_escape2() {
    const char* const names[] = {".. .\\x1_outside.txt", "... \\x1_outside.txt", ". .\\..\\x1_outside.txt",
                                 "..\\x1_outside.txt",   "x1_sub\\.. .\\..\\x1_outside.txt", "...\\x1_outside.txt",
                                 ".. \\x1_outside.txt",  "x1_sub\\..\\..\\x1_outside.txt",   "aux .txt",
                                 "PRN.",                 "con ",            "x1_data.txt::$DATA",
                                 "x1_data.txt:alt",      "x1_data.txt:alt:$DATA"};
    for (const char* n : names) {
        try_open(n);
        try_attr(n);
    }
    try_find(".. .\\*");
    try_find("..\\*");
    try_open("..", GENERIC_READ, FILE_FLAG_BACKUP_SEMANTICS);
    try_open(".. .", GENERIC_READ, FILE_FLAG_BACKUP_SEMANTICS);
    // Directory opens that ask for more than reading are refused.
    try_open("x1_sub", GENERIC_WRITE, FILE_FLAG_BACKUP_SEMANTICS);
    try_open("x1_sub", DELETE, FILE_FLAG_BACKUP_SEMANTICS);
    try_open("x1_sub", GENERIC_READ, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_DELETE_ON_CLOSE);
    try_open("x1_data.txt", GENERIC_READ, FILE_FLAG_DELETE_ON_CLOSE);
    return 0;
}

// ---- modules ----------------------------------------------------------------------------------------------------

int mode_modules2() {
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    HMODULE kb = GetModuleHandleW(L"KERNELBASE");
    HMODULE kb2 = GetModuleHandleW(L"kernelbase.dll");
    say("k32=%d kb=%d kb_same_as_k32=%d kb_names_agree=%d\n", k32 != nullptr ? 1 : 0, kb != nullptr ? 1 : 0,
        kb == k32 ? 1 : 0, kb == kb2 ? 1 : 0);
    wchar_t name[MAX_PATH] = {};
    const DWORD n = kb != nullptr ? GetModuleFileNameW(kb, name, MAX_PATH) : 0u;
    const wchar_t* leaf = name;
    for (const wchar_t* c = name; *c != L'\0'; ++c) {
        if (*c == L'\\') {
            leaf = c + 1;
        }
    }
    char narrow[MAX_PATH] = {};
    for (int i = 0; leaf[i] != L'\0' && i < MAX_PATH - 1; ++i) {
        const wchar_t c = leaf[i];
        narrow[i] = static_cast<char>((c >= L'A' && c <= L'Z') ? c - L'A' + L'a' : c);
    }
    say("kb file n>0=%d leaf=%s\n", n > 0 ? 1 : 0, narrow);
    HMODULE from = nullptr;
    const BOOL f = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, L"kernelbase.dll", &from);
    say("GetModuleHandleExW(kernelbase) ok=%d same=%d\n", f ? 1 : 0, from == kb ? 1 : 0);
    if (kb != nullptr) {
        FARPROC a = GetProcAddress(kb, "CreateFileW");
        FARPROC b = GetProcAddress(k32, "CreateFileW");
        say("GetProcAddress(kb,CreateFileW) ok=%d\n", a != nullptr ? 1 : 0);
        (void)b;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (argc < 2) {
        say("usage\n");
        return 2;
    }
    const char* m = argv[1];
    if (std::strcmp(m, "initonce") == 0) return mode_initonce();
    if (std::strcmp(m, "initonce_fatal") == 0 && argc >= 3) return mode_initonce_fatal(argv[2]);
    if (std::strcmp(m, "tp_invalid") == 0 && argc >= 3) return mode_tp_invalid(argv[2]);
    if (std::strcmp(m, "tp_unhandled") == 0) return mode_tp_unhandled();
    if (std::strcmp(m, "tp_close_running") == 0) return mode_tp_close_running();
    if (std::strcmp(m, "regpredef") == 0) return mode_regpredef();
    if (std::strcmp(m, "stdin_echo") == 0) return mode_stdin_echo();
    if (std::strcmp(m, "vmem2") == 0) return mode_vmem2();
    if (std::strcmp(m, "paths2") == 0) return mode_paths2();
    if (std::strcmp(m, "escape2") == 0) return mode_escape2();
    if (std::strcmp(m, "modules2") == 0) return mode_modules2();
    say("unknown mode\n");
    return 2;
}
