// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X8: the same EXE runs natively and as a private-runtime guest (tests/m11/m11_x8_tests.cpp).
// Output is written with WriteFile (unbuffered), so what a run printed does not depend on stream flushing.
//
//   ok                                  prints "ok"
//   lk_wake <cs|srwx|srws>              waiters blocked on a held lock acquire it promptly once it is released
//   lk_starve <cs|srwx>                 a worker re-takes a lock almost continuously; main still acquires it
//   lk_many                             8 threads hammer one CS and one SRW lock (exclusive and shared)
//   lk_recursive                        a waiter of a recursively entered CS acquires it only after the last leave
//   lk_cv                               SleepConditionVariableCS's release of the CS wakes a thread waiting for it
//   lk_exit <cs|srwx|srws> <exit|exitprocess>   main exits holding a lock three workers wait for
//   lk_reinit                           a CS deleted and re-initialised (and an SRW lock re-initialised) at the same
//                                       address is contended again
//   lk_abandon <cs|srwx> <exit|exitprocess>     a worker holding a lock is killed by the exit; main's FLS
//                                       callback (run at its exit) then takes the lock
//   xo <lock> <path> <where>            the exit owner takes, during the process exit, a lock that a worker
//                                       killed by the exit holds (X8 follow-up)
//     lock:  cs | srwx | srws (the worker holds it exclusively, the owner asks for shared) | mutex (std::mutex) |
//            cv (an untimed SleepConditionVariableCS nobody can wake) | once (an INIT_ONCE the worker began)
//     path:  ret | exit | exitprocess | quick_exit | _exit   (main ends the process with 41)
//     where: tls (the EXE's static-TLS callback, DLL_PROCESS_DETACH) | tldtor (a thread_local destructor of main)
//   xe <where> <path>                   an exit path taken inside an exit-phase callback (X11)
//     where: flsjoin (the FLS callback of a worker that returns; main joins it: 43) |
//            flsowner (main's FLS callback, run after main ended the process with exit(41): 44) |
//            pdetach (the EXE's static-TLS DLL_PROCESS_DETACH callback, after exit(41): 44)
//     path:  exit | _exit | quick_exit | exitprocess | terminate (TerminateProcess(self))
//     Each thread that sets FLS values sets slot A (the callback that takes the path) and then slot B (a callback
//     that only prints); atexit / at_quick_exit handlers and every static-TLS notification print a line.
//   xt <late> <what>                    main blocks inside exit() (its thread_local destructor waits for a
//                                       critical section a live worker holds) until the host's time limit ends
//                                       the guest (X11; natively this process never ends); then, on main:
//     late:  fls (main's FLS callback) | pdetach (the EXE's static-TLS DLL_PROCESS_DETACH callback)
//     what:  print | wait (WaitForSingleObject on an event nobody sets) | sleep (Sleep(INFINITE)) |
//            spin (a loop with no call) | lock (the critical section the worker held)
//   dt <path> <kind>                    an exit path taken by a worker inside a thread callback (X8 B1 matrix)
//     path: exitprocess | exit | _exit | quick_exit | terminate
//     kind: tlsdetach | tldtor | fls | tlsattach
//     (a DLL's DllMain is not covered: the private runtime refuses LoadLibrary of a guest DLL)
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace {

void say(const char* s) {
    DWORD w = 0;
    const HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    (void)WriteFile(h, s, static_cast<DWORD>(std::strlen(s)), &w, nullptr);
    (void)WriteFile(h, "\n", 1, &w, nullptr);
}

void sayf(const char* fmt, ...) {
    char b[300];
    va_list a;
    va_start(a, fmt);
    (void)std::vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    say(b);
}

char g_args[4][32] = {};
DWORD g_main_tid = 0;

// The command line, parsed in the TLS callback's DLL_PROCESS_ATTACH (before main and before any thread runs).
void parse() {
    const wchar_t* c = GetCommandLineW();
    if (*c == L'"') {
        ++c;
        while (*c != 0 && *c != L'"') {
            ++c;
        }
        if (*c == L'"') {
            ++c;
        }
    } else {
        while (*c != 0 && *c != L' ') {
            ++c;
        }
    }
    for (char* o : g_args) {
        while (*c == L' ') {
            ++c;
        }
        std::size_t i = 0;
        while (*c != 0 && *c != L' ' && i + 1 < 32) {
            o[i++] = static_cast<char>(*c++);
        }
        o[i] = 0;
    }
}

bool is(const char* a, const char* b) {
    return std::strcmp(a, b) == 0;
}

const char* who() {
    return GetCurrentThreadId() == g_main_tid ? "main" : "worker";
}

double now_ms() {
    LARGE_INTEGER f;
    LARGE_INTEGER c;
    (void)QueryPerformanceFrequency(&f);
    (void)QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}

double median(double* v, int n) {
    std::sort(v, v + n);
    return (n % 2 != 0) ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2.0;
}

CRITICAL_SECTION g_cs;
SRWLOCK g_srw = SRWLOCK_INIT;
CONDITION_VARIABLE g_cv = CONDITION_VARIABLE_INIT;

// ---- lock kinds -----------------------------------------------------------------------------------------------

enum class Kind { Cs, SrwX, SrwS };

Kind g_kind = Kind::Cs;

Kind parse_kind(const char* s) {
    return is(s, "srwx") ? Kind::SrwX : (is(s, "srws") ? Kind::SrwS : Kind::Cs);
}

// The waiters' side (shared for srws); the holder always takes the lock exclusively.
void acquire_waiter() {
    switch (g_kind) {
        case Kind::Cs:
            EnterCriticalSection(&g_cs);
            break;
        case Kind::SrwX:
            AcquireSRWLockExclusive(&g_srw);
            break;
        case Kind::SrwS:
            AcquireSRWLockShared(&g_srw);
            break;
    }
}

void release_waiter() {
    switch (g_kind) {
        case Kind::Cs:
            LeaveCriticalSection(&g_cs);
            break;
        case Kind::SrwX:
            ReleaseSRWLockExclusive(&g_srw);
            break;
        case Kind::SrwS:
            ReleaseSRWLockShared(&g_srw);
            break;
    }
}

void acquire_holder() {
    if (g_kind == Kind::Cs) {
        EnterCriticalSection(&g_cs);
    } else {
        AcquireSRWLockExclusive(&g_srw);
    }
}

void release_holder() {
    if (g_kind == Kind::Cs) {
        LeaveCriticalSection(&g_cs);
    } else {
        ReleaseSRWLockExclusive(&g_srw);
    }
}

// ---- lk_wake ----------------------------------------------------------------------------------------------------

constexpr int kWakeWaiters = 4;
constexpr int kWakeRounds = 9;
volatile LONG g_started = 0;
volatile LONG g_acquired = 0;
volatile LONG g_holding = 0;
volatile LONG g_max_holding = 0;
double g_release_at = 0.0;
double g_latency[kWakeWaiters] = {};

DWORD WINAPI wake_waiter(LPVOID p) {
    const int i = static_cast<int>(reinterpret_cast<INT_PTR>(p));
    (void)InterlockedIncrement(&g_started);
    acquire_waiter();
    g_latency[i] = now_ms() - g_release_at;
    const LONG h = InterlockedIncrement(&g_holding);
    for (LONG m = g_max_holding; h > m && InterlockedCompareExchange(&g_max_holding, h, m) != m; m = g_max_holding) {
    }
    if (g_kind == Kind::SrwS) {
        // Shared waiters released by one release all hold the lock together: wait (bounded) for the others.
        const double t0 = now_ms();
        while (g_max_holding < kWakeWaiters && now_ms() - t0 < 3000.0) {
            Sleep(1);
        }
    }
    (void)InterlockedDecrement(&g_holding);
    (void)InterlockedIncrement(&g_acquired);
    release_waiter();
    return 0;
}

int case_wake() {
    g_kind = parse_kind(g_args[1]);
    double medians[kWakeRounds] = {};
    int all_acquired = 0;
    int together = 0;
    for (int r = 0; r < kWakeRounds; ++r) {
        g_started = 0;
        g_acquired = 0;
        g_holding = 0;
        g_max_holding = 0;
        acquire_holder();
        HANDLE hs[kWakeWaiters] = {};
        for (int i = 0; i < kWakeWaiters; ++i) {
            hs[i] = CreateThread(nullptr, 0, wake_waiter, reinterpret_cast<LPVOID>(static_cast<INT_PTR>(i)), 0, nullptr);
        }
        while (g_started < kWakeWaiters) {
            Sleep(1);
        }
        Sleep(150);  // the waiters are blocked in the acquisition
        g_release_at = now_ms();
        release_holder();
        (void)WaitForMultipleObjects(kWakeWaiters, hs, TRUE, INFINITE);
        for (HANDLE h : hs) {
            CloseHandle(h);
        }
        all_acquired += g_acquired == kWakeWaiters ? 1 : 0;
        together += g_max_holding == kWakeWaiters ? 1 : 0;
        // The first waiter's latency: the wake of the release (the others follow it, one after another for an
        // exclusive lock).
        medians[r] = *std::min_element(g_latency, g_latency + kWakeWaiters);
    }
    sayf("lk_wake %s: every waiter acquired the lock in %d of %d rounds", g_args[1], all_acquired, kWakeRounds);
    if (g_kind == Kind::SrwS) {
        sayf("shared waiters held the lock together in %d of %d rounds", together, kWakeRounds);
    }
    const double m = median(medians, kWakeRounds);
    // Well below the 100 ms slice of a guest's contended wait: the release itself woke the waiter.
    say(m < 50.0 ? "the first waiter acquired the lock promptly after the release" : "SLOW");
    if (m >= 50.0) {
        sayf("median first-acquisition latency %.1f ms", m);
    }
    return 0;
}

// ---- lk_starve ----------------------------------------------------------------------------------------------------

volatile LONG g_stop = 0;
volatile LONG g_spin_sink = 0;

DWORD WINAPI starve_worker(LPVOID) {
    (void)InterlockedIncrement(&g_started);
    while (g_stop == 0) {
        acquire_holder();
        for (int i = 0; i < 2000; ++i) {  // work inside the lock, then re-take it at once (std::locale's pattern)
            g_spin_sink = g_spin_sink + i;
        }
        release_holder();
    }
    return 0;
}

int case_starve() {
    g_kind = parse_kind(g_args[1]);
    HANDLE h = CreateThread(nullptr, 0, starve_worker, nullptr, 0, nullptr);
    while (g_started < 1) {
        Sleep(1);
    }
    Sleep(50);
    constexpr int kTimes = 20;
    double worst = 0.0;
    const double t0 = now_ms();
    for (int i = 0; i < kTimes; ++i) {
        const double a = now_ms();
        acquire_holder();
        worst = std::max(worst, now_ms() - a);
        release_holder();
        Sleep(1);
    }
    const double total = now_ms() - t0;
    g_stop = 1;
    (void)WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    sayf("lk_starve %s: main acquired the lock %d times", g_args[1], kTimes);
    // Natively (measured) every acquisition takes well under a second; the guest's contended wait must not starve.
    say(worst < 1000.0 && total < 5000.0 ? "no acquisition starved" : "STARVED");
    if (worst >= 1000.0 || total >= 5000.0) {
        sayf("worst %.1f ms total %.1f ms", worst, total);
    }
    return 0;
}

// ---- lk_many --------------------------------------------------------------------------------------------------------

constexpr int kManyThreads = 8;
constexpr long kManyIters = 40000;
volatile long long g_cs_count = 0;
volatile long long g_srw_count = 0;
volatile LONG g_shared_reads = 0;

DWORD WINAPI many_worker(LPVOID p) {
    const int t = static_cast<int>(reinterpret_cast<INT_PTR>(p));
    for (long i = 0; i < kManyIters; ++i) {
        if (((i + t) & 1) == 0) {
            EnterCriticalSection(&g_cs);
            EnterCriticalSection(&g_cs);  // recursive
            g_cs_count = g_cs_count + 1;
            LeaveCriticalSection(&g_cs);
            LeaveCriticalSection(&g_cs);
        } else if (((i + t) & 3) == 1) {
            AcquireSRWLockExclusive(&g_srw);
            g_srw_count = g_srw_count + 1;
            ReleaseSRWLockExclusive(&g_srw);
        } else {
            AcquireSRWLockShared(&g_srw);
            if (g_srw_count >= 0) {
                (void)InterlockedIncrement(&g_shared_reads);
            }
            ReleaseSRWLockShared(&g_srw);
        }
    }
    return 0;
}

int case_many() {
    HANDLE hs[kManyThreads] = {};
    for (int i = 0; i < kManyThreads; ++i) {
        hs[i] = CreateThread(nullptr, 0, many_worker, reinterpret_cast<LPVOID>(static_cast<INT_PTR>(i)), 0, nullptr);
    }
    (void)WaitForMultipleObjects(kManyThreads, hs, TRUE, INFINITE);
    for (HANDLE h : hs) {
        CloseHandle(h);
    }
    const long long total = static_cast<long long>(kManyThreads) * kManyIters;
    const long long sum = g_cs_count + g_srw_count + g_shared_reads;
    sayf("lk_many: cs %lld srw %lld shared %ld, sum %s", g_cs_count, g_srw_count, static_cast<long>(g_shared_reads),
         sum == total ? "matches" : "MISMATCH");
    return 0;
}

// ---- lk_recursive ---------------------------------------------------------------------------------------------------

volatile LONG g_worker_has_it = 0;

DWORD WINAPI recursive_waiter(LPVOID) {
    (void)InterlockedIncrement(&g_started);
    EnterCriticalSection(&g_cs);
    g_worker_has_it = 1;
    LeaveCriticalSection(&g_cs);
    return 0;
}

int case_recursive() {
    EnterCriticalSection(&g_cs);
    EnterCriticalSection(&g_cs);
    EnterCriticalSection(&g_cs);
    HANDLE h = CreateThread(nullptr, 0, recursive_waiter, nullptr, 0, nullptr);
    while (g_started < 1) {
        Sleep(1);
    }
    for (int i = 3; i > 1; --i) {
        Sleep(120);
        LeaveCriticalSection(&g_cs);
        Sleep(120);
        sayf("after leave %d of 3: worker holds it: %s", 4 - i, g_worker_has_it != 0 ? "yes" : "no");
    }
    Sleep(120);
    const double a = now_ms();
    LeaveCriticalSection(&g_cs);
    (void)WaitForSingleObject(h, INFINITE);
    const double lat = now_ms() - a;
    CloseHandle(h);
    sayf("after leave 3 of 3: worker held it: %s", g_worker_has_it != 0 ? "yes" : "no");
    say(lat < 80.0 ? "the waiter acquired the section promptly after the last leave" : "SLOW");
    if (lat >= 80.0) {
        sayf("latency %.1f ms", lat);
    }
    return 0;
}

// ---- lk_cv ------------------------------------------------------------------------------------------------------------

DWORD WINAPI cv_contender(LPVOID) {
    (void)InterlockedIncrement(&g_started);
    EnterCriticalSection(&g_cs);
    g_latency[0] = now_ms() - g_release_at;
    g_worker_has_it = 1;
    WakeConditionVariable(&g_cv);
    LeaveCriticalSection(&g_cs);
    return 0;
}

int case_cv() {
    constexpr int kRounds = 9;
    double lat[kRounds] = {};
    int woke = 0;
    for (int r = 0; r < kRounds; ++r) {
        g_started = 0;
        g_worker_has_it = 0;
        EnterCriticalSection(&g_cs);
        HANDLE h = CreateThread(nullptr, 0, cv_contender, nullptr, 0, nullptr);
        while (g_started < 1) {
            Sleep(1);
        }
        Sleep(150);  // the contender is blocked on the section
        g_release_at = now_ms();
        // Releases the section while it waits: the contender takes it and wakes this wait.
        while (g_worker_has_it == 0) {
            if (SleepConditionVariableCS(&g_cv, &g_cs, 5000) == FALSE) {
                break;
            }
        }
        woke += g_worker_has_it != 0 ? 1 : 0;
        LeaveCriticalSection(&g_cs);
        (void)WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
        lat[r] = g_latency[0];
    }
    sayf("lk_cv: the contender took the section during the condition-variable wait in %d of %d rounds", woke, kRounds);
    const double m = median(lat, kRounds);
    say(m < 50.0 ? "promptly" : "SLOW");
    if (m >= 50.0) {
        sayf("median latency %.1f ms", m);
    }
    return 0;
}

// ---- lk_exit ----------------------------------------------------------------------------------------------------------

DWORD WINAPI exit_waiter(LPVOID) {
    (void)InterlockedIncrement(&g_started);
    acquire_waiter();
    say("UNEXPECTED: a waiter acquired the lock");
    release_waiter();
    return 0;
}

int case_exit() {
    g_kind = parse_kind(g_args[1]);
    acquire_holder();
    for (int i = 0; i < 3; ++i) {
        HANDLE h = CreateThread(nullptr, 0, exit_waiter, nullptr, 0, nullptr);
        CloseHandle(h);
    }
    while (g_started < 3) {
        Sleep(1);
    }
    Sleep(200);
    sayf("lk_exit %s: main ends the process holding the lock (%s)", g_args[1], g_args[2]);
    if (is(g_args[2], "exitprocess")) {
        ExitProcess(0);
    }
    std::exit(0);
}

// ---- lk_reinit --------------------------------------------------------------------------------------------------------

DWORD WINAPI reinit_waiter(LPVOID) {
    (void)InterlockedIncrement(&g_started);
    acquire_waiter();
    (void)InterlockedIncrement(&g_acquired);
    release_waiter();
    return 0;
}

void contended_round() {
    g_started = 0;
    acquire_holder();
    HANDLE hs[2] = {CreateThread(nullptr, 0, reinit_waiter, nullptr, 0, nullptr),
                    CreateThread(nullptr, 0, reinit_waiter, nullptr, 0, nullptr)};
    while (g_started < 2) {
        Sleep(1);
    }
    Sleep(100);
    release_holder();
    (void)WaitForMultipleObjects(2, hs, TRUE, INFINITE);
    CloseHandle(hs[0]);
    CloseHandle(hs[1]);
}

int case_reinit() {
    g_kind = Kind::Cs;
    for (int r = 0; r < 3; ++r) {
        contended_round();
        DeleteCriticalSection(&g_cs);
        if (r == 0) {
            InitializeCriticalSection(&g_cs);
        } else if (r == 1) {
            (void)InitializeCriticalSectionAndSpinCount(&g_cs, 4000);
        } else {
            (void)InitializeCriticalSectionEx(&g_cs, 0, 0);
        }
    }
    contended_round();
    g_kind = Kind::SrwX;
    for (int r = 0; r < 3; ++r) {
        contended_round();
        InitializeSRWLock(&g_srw);
    }
    contended_round();
    sayf("lk_reinit: %ld contended acquisitions across re-initialisations", static_cast<long>(g_acquired));
    return 0;
}

// ---- lk_abandon -------------------------------------------------------------------------------------------------------

HANDLE g_holding_event = nullptr;

DWORD WINAPI abandon_holder(LPVOID) {
    acquire_holder();
    (void)SetEvent(g_holding_event);
    Sleep(INFINITE);
    return 0;
}

void WINAPI abandon_fls(PVOID v) {
    if (v != nullptr) {
        say("main's FLS callback takes the lock the killed worker held");
        acquire_holder();
        say("UNEXPECTED: main's FLS callback got the lock");
    }
}

int case_abandon() {
    g_kind = parse_kind(g_args[1]);
    const DWORD idx = FlsAlloc(abandon_fls);
    (void)FlsSetValue(idx, reinterpret_cast<PVOID>(1));
    g_holding_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE h = CreateThread(nullptr, 0, abandon_holder, nullptr, 0, nullptr);
    CloseHandle(h);
    (void)WaitForSingleObject(g_holding_event, INFINITE);
    sayf("lk_abandon %s: a worker holds the lock; main calls %s(41)", g_args[1], g_args[2]);
    if (is(g_args[2], "exitprocess")) {
        ExitProcess(41);
    }
    std::exit(41);
}

// ---- dt (X8 B1 matrix) ------------------------------------------------------------------------------------------------

volatile LONG g_armed = 0;        // set once the target thread may take the exit path
volatile DWORD g_target_tid = 0;  // the thread whose callback takes the exit path

void at_exit_h() {
    say("atexit handler");
}

void at_quick_h() {
    say("at_quick_exit handler");
}

struct StaticObj {
    ~StaticObj() {
        if (is(g_args[0], "dt")) {
            say("static dtor");
        }
    }
} g_static;

void x8_take_exit_path(const char* kind) {
    if (g_armed == 0 || GetCurrentThreadId() != g_target_tid || !is(kind, g_args[2])) {
        return;
    }
    g_armed = 0;
    const char* path = g_args[1];
    sayf("%s callback (%s) takes %s", kind, who(), path);
    if (is(path, "exitprocess")) {
        ExitProcess(27);
    }
    if (is(path, "exit")) {
        std::exit(28);
    }
    if (is(path, "_exit")) {
        _exit(29);
    }
    if (is(path, "quick_exit")) {
        std::quick_exit(30);
    }
    if (is(path, "terminate")) {
        (void)TerminateProcess(GetCurrentProcess(), 31);
    }
    say("callback: the exit path returned (unexpected)");
}

struct TlObj {
    bool armed = false;
    ~TlObj() {
        if (armed) {
            x8_take_exit_path("tldtor");
        }
    }
};
thread_local TlObj t_obj;

DWORD g_fls = FLS_OUT_OF_INDEXES;

void WINAPI fls_cb(PVOID v) {
    if (v != nullptr) {
        x8_take_exit_path("fls");
    }
}

DWORD WINAPI dt_worker(LPVOID) {
    t_obj.armed = true;
    (void)FlsSetValue(g_fls, reinterpret_cast<PVOID>(1));
    say("worker runs");
    return 0;
}

int case_dt() {
    std::atexit(at_exit_h);
    std::at_quick_exit(at_quick_h);
    g_fls = FlsAlloc(fls_cb);
    const char* kind = g_args[2];
    sayf("case %s %s", g_args[1], kind);
    DWORD tid = 0;
    HANDLE h = CreateThread(nullptr, 0, dt_worker, nullptr, CREATE_SUSPENDED, &tid);
    g_target_tid = tid;
    g_armed = 1;
    (void)ResumeThread(h);
    (void)WaitForSingleObject(h, INFINITE);
    say("main after join");
    return 97;
}

// ---- xo (the exit owner and a lock a killed worker holds) --------------------------------------------------------

std::mutex g_mx;
CRITICAL_SECTION g_cv_cs;
INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
HANDLE g_xo_ready = nullptr;
volatile LONG g_xo_armed = 0;

DWORD WINAPI xo_worker(LPVOID) {
    const char* lock = g_args[1];
    if (is(lock, "cs")) {
        EnterCriticalSection(&g_cs);
    } else if (is(lock, "srwx") || is(lock, "srws")) {
        AcquireSRWLockExclusive(&g_srw);
    } else if (is(lock, "mutex")) {
        g_mx.lock();
    } else if (is(lock, "once")) {
        BOOL pending = FALSE;
        (void)InitOnceBeginInitialize(&g_once, 0, &pending, nullptr);
    }
    // cv: the worker is the only thread that could wake the variable; it never does.
    (void)SetEvent(g_xo_ready);
    Sleep(INFINITE);
    return 0;
}

// The exiting thread's side, from `where`.
void xo_take(const char* where) {
    if (g_xo_armed == 0 || GetCurrentThreadId() != g_main_tid) {
        return;
    }
    g_xo_armed = 0;
    const char* lock = g_args[1];
    sayf("%s (main) takes %s", where, lock);
    if (is(lock, "cs")) {
        EnterCriticalSection(&g_cs);
    } else if (is(lock, "srwx")) {
        AcquireSRWLockExclusive(&g_srw);
    } else if (is(lock, "srws")) {
        AcquireSRWLockShared(&g_srw);
    } else if (is(lock, "mutex")) {
        g_mx.lock();
    } else if (is(lock, "cv")) {
        EnterCriticalSection(&g_cv_cs);
        const BOOL r = SleepConditionVariableCS(&g_cv, &g_cv_cs, INFINITE);
        sayf("UNEXPECTED: the wait returned %d", r ? 1 : 0);
        return;
    } else if (is(lock, "once")) {
        BOOL pending = FALSE;
        const BOOL r = InitOnceBeginInitialize(&g_once, 0, &pending, nullptr);
        sayf("UNEXPECTED: InitOnceBeginInitialize returned %d pending %d", r ? 1 : 0, pending ? 1 : 0);
        return;
    }
    say("UNEXPECTED: got it");
}

struct XoTl {
    bool armed = false;
    ~XoTl() {
        if (armed) {
            xo_take("thread_local destructor");
        }
    }
};
thread_local XoTl t_xo;

void xo_at_exit() {
    say("atexit handler");
}

void xo_at_quick_exit() {
    say("at_quick_exit handler");
}

int case_xo() {
    InitializeCriticalSection(&g_cv_cs);
    std::atexit(xo_at_exit);
    std::at_quick_exit(xo_at_quick_exit);
    if (is(g_args[3], "tldtor")) {
        t_xo.armed = true;
    }
    g_xo_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE h = CreateThread(nullptr, 0, xo_worker, nullptr, 0, nullptr);
    CloseHandle(h);
    (void)WaitForSingleObject(g_xo_ready, INFINITE);
    g_xo_armed = 1;
    const char* path = g_args[2];
    sayf("xo %s %s %s: main ends the process", g_args[1], path, g_args[3]);
    if (is(path, "exit")) {
        std::exit(41);
    }
    if (is(path, "exitprocess")) {
        ExitProcess(41);
    }
    if (is(path, "quick_exit")) {
        std::quick_exit(41);
    }
    if (is(path, "_exit")) {
        _exit(41);
    }
    return 41;
}

// ---- xe (an exit path inside an exit-phase callback, X11) ---------------------------------------------------------

DWORD g_xe_a = FLS_OUT_OF_INDEXES;
DWORD g_xe_b = FLS_OUT_OF_INDEXES;
volatile LONG g_xe_taken = 0;
volatile LONG g_xe_pd = 0;

[[noreturn]] void xe_take(const char* site, int code) {
    const char* path = g_args[2];
    sayf("%s (%s) takes %s(%d)", site, who(), path, code);
    if (is(path, "exit")) {
        std::exit(code);
    }
    if (is(path, "_exit")) {
        _exit(code);
    }
    if (is(path, "quick_exit")) {
        std::quick_exit(code);
    }
    if (is(path, "exitprocess")) {
        ExitProcess(static_cast<UINT>(code));
    }
    (void)TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
    say("UNEXPECTED: TerminateProcess returned");
    ExitProcess(99);
}

void WINAPI xe_fls_a(PVOID v) {
    const char* name = static_cast<const char*>(v);
    const LONG n = InterlockedIncrement(&g_xe_taken);
    sayf("fls A %s (call %ld)", name, n);
    if (n > 3) {
        say("fls A: recursion stopped");
        return;
    }
    if ((is(g_args[1], "flsjoin") && is(name, "joined")) || (is(g_args[1], "flsowner") && is(name, "main"))) {
        xe_take("fls A", is(name, "joined") ? 43 : 44);
    }
}

void WINAPI xe_fls_b(PVOID v) {
    sayf("fls B %s", static_cast<const char*>(v));
}

void xe_set_fls(const char* name) {
    (void)FlsSetValue(g_xe_a, const_cast<char*>(name));
    (void)FlsSetValue(g_xe_b, const_cast<char*>(name));
}

void xe_at_exit() {
    say("atexit handler");
}

void xe_at_quick_exit() {
    say("at_quick_exit handler");
}

int case_xe() {
    g_xe_a = FlsAlloc(xe_fls_a);
    g_xe_b = FlsAlloc(xe_fls_b);
    std::atexit(xe_at_exit);
    std::at_quick_exit(xe_at_quick_exit);
    if (is(g_args[1], "flsjoin")) {
        HANDLE h = CreateThread(
            nullptr, 0,
            [](LPVOID) -> DWORD {
                xe_set_fls("joined");
                say("joined worker returns");
                return 0;
            },
            nullptr, 0, nullptr);
        (void)WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
        say("main after the join (should not print)");
        return 88;
    }
    xe_set_fls("main");
    say("main calls exit(41)");
    std::exit(41);
}

// ---- xt (a callback that runs after the host's time limit ended the guest, X11) ----------------------------------

HANDLE g_xt_ready = nullptr;
HANDLE g_xt_never = nullptr;
volatile LONG g_xt_spin = 1;

void xt_late(const char* where) {
    if (GetCurrentThreadId() != g_main_tid) {
        return;
    }
    const char* what = g_args[2];
    sayf("late %s runs: %s", where, what);
    if (is(what, "wait")) {
        (void)WaitForSingleObject(g_xt_never, INFINITE);
    } else if (is(what, "sleep")) {
        Sleep(INFINITE);
    } else if (is(what, "spin")) {
        while (g_xt_spin != 0) {
        }
    } else if (is(what, "lock")) {
        EnterCriticalSection(&g_cs);
    }
    sayf("late %s returns", where);
}

void WINAPI xt_fls(PVOID) {
    if (is(g_args[1], "fls")) {
        xt_late("fls callback");
    }
}

struct XtTl {
    bool armed = false;
    ~XtTl() {
        if (armed) {
            say("thread_local destructor (main) waits for the worker's critical section");
            EnterCriticalSection(&g_cs);
            say("UNEXPECTED: got it");
        }
    }
};
thread_local XtTl t_xt;

int case_xt() {
    g_xt_never = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_xt_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    const DWORD idx = FlsAlloc(xt_fls);
    (void)FlsSetValue(idx, const_cast<char*>("main"));
    t_xt.armed = true;
    HANDLE h = CreateThread(
        nullptr, 0,
        [](LPVOID) -> DWORD {
            EnterCriticalSection(&g_cs);
            (void)SetEvent(g_xt_ready);
            Sleep(INFINITE);
            return 0;
        },
        nullptr, 0, nullptr);
    CloseHandle(h);
    (void)WaitForSingleObject(g_xt_ready, INFINITE);
    say("main calls exit(41)");
    std::exit(41);
}

void NTAPI x8_tls(PVOID, DWORD reason, PVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        parse();
        g_main_tid = GetCurrentThreadId();
    }
    if (is(g_args[0], "dt")) {
        if (reason == DLL_THREAD_DETACH) {
            x8_take_exit_path("tlsdetach");
        }
        if (reason == DLL_THREAD_ATTACH) {
            x8_take_exit_path("tlsattach");
        }
        if (reason == DLL_PROCESS_DETACH) {
            sayf("tls process_detach (%s)", who());
        }
    }
    if (is(g_args[0], "xe")) {
        if (reason == DLL_THREAD_ATTACH) {
            sayf("tls thread_attach (%s)", who());
        } else if (reason == DLL_THREAD_DETACH) {
            sayf("tls thread_detach (%s)", who());
        } else if (reason == DLL_PROCESS_DETACH) {
            sayf("tls process_detach (%s)", who());
            if (is(g_args[1], "pdetach") && InterlockedIncrement(&g_xe_pd) == 1) {
                xe_take("tls process_detach", 44);
            }
        }
    }
    if (is(g_args[0], "xt") && reason == DLL_PROCESS_DETACH) {
        say("tls process_detach");
        if (is(g_args[1], "pdetach")) {
            xt_late("static-TLS DLL_PROCESS_DETACH callback");
        }
    }
    if (is(g_args[0], "xo") && reason == DLL_PROCESS_DETACH) {
        say("tls process_detach");
        if (is(g_args[3], "tls")) {
            xo_take("static-TLS DLL_PROCESS_DETACH callback");
        }
    }
}

}  // namespace

#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:p_x8_tls")
#pragma const_seg(".CRT$XLB")
extern "C" const PIMAGE_TLS_CALLBACK p_x8_tls = x8_tls;
#pragma const_seg()

int main() {
    (void)InitializeCriticalSectionAndSpinCount(&g_cs, 4000);
    const char* c = g_args[0];
    if (is(c, "ok")) {
        say("ok");
        return 0;
    }
    if (is(c, "lk_wake")) {
        return case_wake();
    }
    if (is(c, "lk_starve")) {
        return case_starve();
    }
    if (is(c, "lk_many")) {
        return case_many();
    }
    if (is(c, "lk_recursive")) {
        return case_recursive();
    }
    if (is(c, "lk_cv")) {
        return case_cv();
    }
    if (is(c, "lk_exit")) {
        return case_exit();
    }
    if (is(c, "lk_reinit")) {
        return case_reinit();
    }
    if (is(c, "lk_abandon")) {
        return case_abandon();
    }
    if (is(c, "dt")) {
        return case_dt();
    }
    if (is(c, "xo")) {
        return case_xo();
    }
    if (is(c, "xe")) {
        return case_xe();
    }
    if (is(c, "xt")) {
        return case_xt();
    }
    say("unknown case");
    return 2;
}
