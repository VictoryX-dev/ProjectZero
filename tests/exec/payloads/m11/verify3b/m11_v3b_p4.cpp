// SPDX-License-Identifier: GPL-3.0-or-later
// Verifier V3-B, pass 4 guest (re-check of X10 safepoint suspension and X11 exit paths inside exit-phase
// callbacks). A stock /MD console program; argv[1] names one case. The same EXE runs natively and as a
// private-runtime guest (tests/m11/m11_verify3b_tests.cpp, V3bPass4*).
//
// Output: WriteFile on the standard output handle, so lines from TLS / FLS callbacks keep their order. Lines that
// start with "T:" carry timings (not compared with native). Anything the private runtime may refuse is reached
// through GetProcAddress (a static import of a refused function would fail the whole load).
//
// Case families:
//   ok                        prints "ok", returns 0 (the host's second guest)
//   xe_<site>_<how>           an exit path inside an exit-phase callback (X11):
//                               site: flsjoin (a joined worker's FLS callback), flsowner (main's FLS callback
//                               during exit), pdetach (the EXE's static-TLS DLL_PROCESS_DETACH)
//                               how : exit _exit quickexit exitprocess terminate fastfail abort exitthread
//   xf_<site>_<op>            FLS slot operations inside an FLS callback: get free setown setother setotherrev
//   sm_*                      SuspendThread of another guest thread (X10): mutual / ring suspension, callbacks
//                             under host or system locks, blocking marks, the time-limit race, GetThreadContext,
//                             the host heap under SuspendLock.
//   p5_*                      pass 5 (X12, X13, F1): GuestRuntime::mutex on the host's end path (p5_env*), FlsFree
//                             and FLS slot reuse across threads (p5_ff_*), the EXE's initializers ending every way
//                             (p5_ini_*), guest-owned host handles (p5_files).
#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// ---- output -----------------------------------------------------------------------------------------------
static void say(const char* s) {
    DWORD w = 0;
    const HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    WriteFile(h, s, static_cast<DWORD>(std::strlen(s)), &w, nullptr);
    WriteFile(h, "\n", 1, &w, nullptr);
}

static void sayf(const char* fmt, ...) {
    char b[700];
    va_list a;
    va_start(a, fmt);
    std::vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    say(b);
}

static double now_ms() {
    static LARGE_INTEGER f = [] {
        LARGE_INTEGER x{};
        QueryPerformanceFrequency(&x);
        return x;
    }();
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}

static FARPROC api(const wchar_t* mod, const char* name) {
    HMODULE m = GetModuleHandleW(mod);
    if (m == nullptr) {
        m = LoadLibraryW(mod);
    }
    return m != nullptr ? GetProcAddress(m, name) : nullptr;
}
template <class F>
static F apif(const wchar_t* mod, const char* name) {
    return reinterpret_cast<F>(api(mod, name));
}

// ---- case name (available to TLS callbacks before the C runtime of the EXE starts) ------------------------
static char g_case[96] = "";
static char g_site[32] = "";
static char g_op[32] = "";
static DWORD g_main_tid = 0;

static void parse_case() {
    const wchar_t* c = GetCommandLineW();
    if (c == nullptr) {
        return;
    }
    if (*c == L'"') {
        ++c;
        while (*c != 0 && *c != L'"') ++c;
        if (*c == L'"') ++c;
    } else {
        while (*c != 0 && *c != L' ' && *c != L'\t') ++c;
    }
    while (*c == L' ' || *c == L'\t') ++c;
    size_t i = 0;
    while (*c != 0 && *c != L' ' && *c != L'\t' && i + 1 < sizeof g_case) {
        g_case[i++] = static_cast<char>(*c++);
    }
    g_case[i] = 0;
    // xe_<site>_<how> / xf_<site>_<op>: the site has no underscore; the rest may ("_exit").
    if ((std::strncmp(g_case, "xe_", 3) == 0 || std::strncmp(g_case, "xf_", 3) == 0)) {
        const char* s = g_case + 3;
        const char* u = std::strchr(s, '_');
        if (u != nullptr && static_cast<size_t>(u - s) < sizeof g_site) {
            std::memcpy(g_site, s, static_cast<size_t>(u - s));
            g_site[u - s] = 0;
            std::strncpy(g_op, u + 1, sizeof g_op - 1);
        }
    }
}

static bool is_case(const char* n) { return std::strcmp(g_case, n) == 0; }
static bool xe() { return std::strncmp(g_case, "xe_", 3) == 0; }
static bool xf() { return std::strncmp(g_case, "xf_", 3) == 0; }
static bool site(const char* s) { return std::strcmp(g_site, s) == 0; }
static bool op(const char* s) { return std::strcmp(g_op, s) == 0; }
static const char* who() { return GetCurrentThreadId() == g_main_tid ? "main" : "other"; }

// A /GS-checked overrun (the length is not known at compile time).
static volatile size_t g_gs_len = 64;
static char g_gs_src[128];
__declspec(noinline) static void gs_overrun() {
    char buf[16];
    std::memcpy(buf, g_gs_src, g_gs_len);
    volatile char sink = buf[0];
    (void)sink;
}

// Performs an exit path named by `how` (X11 cells and the four behaviours X11 did not verify). "fastfail" and
// "gsfail" are the C runtime's fast-fail paths (they check PF_FASTFAIL_AVAILABLE first); "intrinsic" is a direct
// __fastfail, which no runtime can intercept in-process (private_win32.cpp: the host ends with it).
static void do_how(const char* how, int code) {
    sayf("%s(%d)", how, code);
    if (std::strcmp(how, "exit") == 0) std::exit(code);
    if (std::strcmp(how, "_exit") == 0) _exit(code);
    if (std::strcmp(how, "quickexit") == 0) std::quick_exit(code);
    if (std::strcmp(how, "exitprocess") == 0) ExitProcess(static_cast<UINT>(code));
    if (std::strcmp(how, "terminate") == 0) TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
    if (std::strcmp(how, "fastfail") == 0) _invalid_parameter_noinfo_noreturn();
    if (std::strcmp(how, "gsfail") == 0) gs_overrun();
    if (std::strcmp(how, "intrinsic") == 0) __fastfail(7);  // FAST_FAIL_FATAL_APP_EXIT
    if (std::strcmp(how, "abort") == 0) std::abort();
    if (std::strcmp(how, "exitthread") == 0) ExitThread(static_cast<DWORD>(code));
    say("exit path returned");
}

// ---- callbacks under a foreign lock (sm_cb_*): the victim spins in guest code, with a cancellation point -----
static HANDLE g_inside = CreateEventW(nullptr, TRUE, FALSE, nullptr);
static HANDLE g_victim = nullptr;  // a handle of the thread now inside the callback
static volatile LONG g_spin_tls_attach = 0;
static volatile LONG g_spin_tls_detach = 0;

static void spin_inside() {
    HANDLE me = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &me, 0, FALSE, DUPLICATE_SAME_ACCESS);
    g_victim = me;
    SetEvent(g_inside);
    for (;;) {
        for (int i = 0; i < 400000; ++i) {
            _mm_pause();
        }
        SleepEx(0, FALSE);
    }
}

// ---- TLS callback of the EXE -------------------------------------------------------------------------------
static int g_pdetach_runs = 0;
static void NTAPI p4_tls(PVOID, DWORD reason, PVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        parse_case();
        g_main_tid = GetCurrentThreadId();
    }
    static const char* const kReason[] = {"process_detach", "process_attach", "thread_attach", "thread_detach"};
    if ((xe() || xf()) && reason <= 3) {
        sayf("tls %s %s", kReason[reason], who());
    }
    if (reason == DLL_PROCESS_DETACH && xe() && site("pdetach") && g_pdetach_runs++ == 0) {
        do_how(g_op, 63);
    }
    if (reason == DLL_THREAD_ATTACH && InterlockedCompareExchange(&g_spin_tls_attach, 0, 1) == 1) {
        spin_inside();
    }
    if (reason == DLL_THREAD_DETACH && InterlockedCompareExchange(&g_spin_tls_detach, 0, 1) == 1) {
        spin_inside();
    }
}

#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:p_v3b_p4_tls")
#pragma const_seg(".CRT$XLB")
extern "C" const PIMAGE_TLS_CALLBACK p_v3b_p4_tls = p4_tls;
#pragma const_seg()

// ---- FLS (xe_ / xf_) -----------------------------------------------------------------------------------------
static DWORD g_fls = FLS_OUT_OF_INDEXES;
static DWORD g_fls2 = FLS_OUT_OF_INDEXES;
static int g_runs_main = 0, g_runs_joined = 0, g_runs_again = 0, g_runs_b = 0;

static void fls_op(const char* v) {
    if (op("get")) {
        void* now = FlsGetValue(g_fls);
        sayf("FlsGetValue(own slot) in callback: %s err=%lu", now != nullptr ? static_cast<const char*>(now) : "NULL",
             now != nullptr ? 0ul : GetLastError());
    } else if (op("free")) {
        SetLastError(0);
        const BOOL ok = FlsFree(g_fls);
        sayf("FlsFree(own slot) in callback: %d err=%lu", ok ? 1 : 0, ok ? 0ul : GetLastError());
    } else if (op("setown")) {
        SetLastError(0);
        const BOOL ok = FlsSetValue(g_fls, const_cast<char*>("again"));
        sayf("FlsSetValue(own slot) in callback: %d err=%lu", ok ? 1 : 0, ok ? 0ul : GetLastError());
    } else if (op("setother") || op("setotherrev")) {
        SetLastError(0);
        const BOOL ok = FlsSetValue(g_fls2, const_cast<char*>("from-callback"));
        sayf("FlsSetValue(other slot) in callback: %d err=%lu", ok ? 1 : 0, ok ? 0ul : GetLastError());
    }
    (void)v;
}

static void WINAPI fls_cb(PVOID p) {
    const char* v = static_cast<const char*>(p);
    int n = 0;
    if (std::strcmp(v, "main") == 0) n = ++g_runs_main;
    else if (std::strcmp(v, "joined") == 0) n = ++g_runs_joined;
    else n = ++g_runs_again;
    sayf("fls callback %s #%d (%s)", v, n, who());
    if (n != 1) {
        return;
    }
    if (xe() && site("flsjoin") && std::strcmp(v, "joined") == 0) {
        do_how(g_op, 61);
    }
    if (xe() && site("flsowner") && std::strcmp(v, "main") == 0) {
        do_how(g_op, 62);
    }
    if (xf() && ((site("flsjoin") && std::strcmp(v, "joined") == 0) || (site("flsowner") && std::strcmp(v, "main") == 0))) {
        fls_op(v);
    }
}

static void WINAPI fls_cb2(PVOID p) {
    sayf("fls callback B %s #%d (%s)", static_cast<const char*>(p), ++g_runs_b, who());
}

struct StaticObj {
    ~StaticObj() {
        if (xe() || xf()) {
            say("static dtor");
        }
    }
} g_static_obj;

static void atexit_h() { say("atexit handler"); }
static void at_quick_exit_h() { say("at_quick_exit handler"); }

static int run_x(void) {
    if (op("setotherrev")) {
        g_fls2 = FlsAlloc(fls_cb2);  // the other slot first (a lower index)
        g_fls = FlsAlloc(fls_cb);
    } else {
        g_fls = FlsAlloc(fls_cb);
        g_fls2 = FlsAlloc(fls_cb2);
    }
    FlsSetValue(g_fls, const_cast<char*>("main"));
    std::atexit(atexit_h);
    std::at_quick_exit(at_quick_exit_h);
    HANDLE h = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        FlsSetValue(g_fls, const_cast<char*>("joined"));
        say("joined worker runs");
        return 0;
    }, nullptr, 0, nullptr);
    WaitForSingleObject(h, INFINITE);
    DWORD code = 0;
    GetExitCodeThread(h, &code);
    CloseHandle(h);
    sayf("joined worker ended code=%lu", code);
    say("main returns 7");
    return 7;
}

// ---- SuspendThread helpers ------------------------------------------------------------------------------------
static DWORD timed_suspend(HANDLE h, double* ms) {
    const double t0 = now_ms();
    const DWORD r = SuspendThread(h);
    *ms = now_ms() - t0;
    return r;
}

static void resume_fully(HANDLE h) {
    for (int i = 0; i < 200; ++i) {
        const DWORD p = ResumeThread(h);
        if (p == static_cast<DWORD>(-1) || p <= 1u) {
            return;
        }
    }
}

// ---- sm_mutual / sm_ring: threads that suspend each other -------------------------------------------------------
static HANDLE g_ring[3];
static int g_ring_n = 2;
static volatile LONG g_ring_go = 0, g_ring_ready = 0;
static volatile LONG g_ring_prev[3];
static double g_ring_ms[3];
static bool g_ring_storm = false;

static DWORD WINAPI ring_thread(LPVOID p) {
    const int i = static_cast<int>(reinterpret_cast<INT_PTR>(p));
    const int other = (i + 1) % g_ring_n;
    InterlockedIncrement(&g_ring_ready);
    while (g_ring_go == 0) {
        _mm_pause();
    }
    if (!g_ring_storm) {
        double ms = 0;
        g_ring_prev[i] = static_cast<LONG>(timed_suspend(g_ring[other], &ms));
        g_ring_ms[i] = ms;
        return 0;
    }
    double worst = 0;
    for (int k = 0; k < 10; ++k) {
        double ms = 0;
        const DWORD r = timed_suspend(g_ring[other], &ms);
        if (ms > worst) worst = ms;
        if (r == static_cast<DWORD>(-1)) {
            g_ring_prev[i] = -1;
        }
        for (int s = 0; s < 2000; ++s) _mm_pause();
        ResumeThread(g_ring[other]);
    }
    g_ring_ms[i] = worst;
    return 0;
}

static int ring_case(int n, bool storm, bool hang) {
    g_ring_n = n;
    g_ring_storm = storm;
    for (int i = 0; i < n; ++i) {
        g_ring[i] = CreateThread(nullptr, 0, ring_thread, reinterpret_cast<LPVOID>(static_cast<INT_PTR>(i)), 0, nullptr);
    }
    while (g_ring_ready < n) {
        Sleep(1);
    }
    const double t0 = now_ms();
    InterlockedExchange(&g_ring_go, 1);
    if (hang) {
        say("threads suspend each other; main waits for the host's time limit");
        WaitForSingleObject(CreateEventW(nullptr, TRUE, FALSE, nullptr), INFINITE);
        return 99;
    }
    // Natively both (or all) may end up suspended: main resumes everything until every thread has ended.
    bool joined = false;
    while (now_ms() - t0 < 20000.0) {
        if (WaitForMultipleObjects(static_cast<DWORD>(n), g_ring, TRUE, 20) == WAIT_OBJECT_0) {
            joined = true;
            break;
        }
        for (int i = 0; i < n; ++i) {
            resume_fully(g_ring[i]);
        }
    }
    char prevs[64] = "";
    for (int i = 0; i < n; ++i) {
        char b[16];
        std::snprintf(b, sizeof b, "%s%ld", i ? " " : "", static_cast<long>(g_ring_prev[i]));
        std::strcat(prevs, b);
    }
    sayf("%s n=%d joined=%d results=%s", storm ? "storm" : "ring", n, joined ? 1 : 0, prevs);
    sayf("T: total %.1f ms, slowest SuspendThread per thread %.1f %.1f %.1f ms", now_ms() - t0, g_ring_ms[0],
         g_ring_ms[1], n > 2 ? g_ring_ms[2] : 0.0);
    return 0;
}

// ---- sm_heaplock: SuspendLock waiting for the host heap (coordinator's lead) -----------------------------------
// Victims call OutputDebugStringA with a 300 KB string (the runtime copies it into a std::string on the host heap:
// a block above the low-fragmentation heap's limit, taken under the heap's lock) without pause, so a SuspendThread
// of one of them keeps finding it in host code until the 1000 ms bound leaves it suspended where it is. Then a
// thread suspends a NEW thread id, whose record is the 513th of SuspendState::threads: the unordered_map grows from
// 512 to 4096 buckets, a 64 KB allocation on the host heap, made while SuspendLock is held.
static volatile LONG g_victim_go = 0;
static char* g_big = nullptr;
static DWORD WINAPI heap_victim(LPVOID) {
    while (g_victim_go == 0) {
        Sleep(1);
    }
    for (unsigned i = 1;; ++i) {
        OutputDebugStringA(g_big);
        if (i % 256u == 0u) {
            SleepEx(0, FALSE);  // a cancellation point now and then: the host's end can end this thread
        }
    }
}

// Where a stopped thread is (read with GetThreadContext and the thread's own stack): 'g' guest image code, 's' a
// system call made from the guest image, 'n' a system call made from other code (ntdll / KERNELBASE / the host),
// 'h' other code (the host or a system DLL, not at a system call), '?' unreadable.
static bool in_exe(DWORD64 a) {
    static const auto base = reinterpret_cast<DWORD64>(GetModuleHandleW(nullptr));
    static const DWORD64 size = [] {
        const auto* d = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* n = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<DWORD64>(d->e_lfanew));
        return static_cast<DWORD64>(n->OptionalHeader.SizeOfImage);
    }();
    return a >= base && a - base < size;
}
static char classify_raw(DWORD64 rip, DWORD64 rsp) {
    if (in_exe(rip)) {
        return 'g';
    }
    __try {
        const auto* p = reinterpret_cast<const unsigned char*>(rip);
        if (p[-2] == 0x0F && p[-1] == 0x05) {
            return in_exe(*reinterpret_cast<const DWORD64*>(rsp)) ? 's' : 'n';
        }
        return 'h';
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return '?';
    }
}
static DWORD64 g_last_rip = 0, g_last_ret = 0;
static char classify_stop(HANDLE t) {
    alignas(16) CONTEXT c{};
    c.ContextFlags = CONTEXT_CONTROL;
    if (!GetThreadContext(t, &c)) {
        return '?';
    }
    g_last_rip = c.Rip;
    g_last_ret = 0;
    __try {
        g_last_ret = *reinterpret_cast<const DWORD64*>(c.Rsp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return classify_raw(c.Rip, c.Rsp);
}
// "module+0xRVA" of a code address (the allocation base of its region and the module's file name).
static void describe(DWORD64 a, char* out, size_t n) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (a == 0 || VirtualQuery(reinterpret_cast<LPCVOID>(a), &mbi, sizeof mbi) == 0) {
        std::snprintf(out, n, "0x%llX", static_cast<unsigned long long>(a));
        return;
    }
    char path[MAX_PATH] = "?";
    if (GetModuleFileNameA(static_cast<HMODULE>(mbi.AllocationBase), path, MAX_PATH) == 0) {
        std::strcpy(path, "?");
    }
    const char* leaf = std::strrchr(path, '\\');
    std::snprintf(out, n, "%s+0x%llX", leaf != nullptr ? leaf + 1 : path,
                  static_cast<unsigned long long>(a - reinterpret_cast<DWORD64>(mbi.AllocationBase)));
}
static volatile LONG g_spin_stop = 0;
static DWORD WINAPI guest_spinner(LPVOID) {
    while (g_spin_stop == 0) {
        _mm_pause();
    }
    return 0;
}
static HANDLE g_park = CreateEventW(nullptr, TRUE, FALSE, nullptr);
static DWORD WINAPI parked(LPVOID) {
    WaitForSingleObject(g_park, INFINITE);  // a wait the runtime marks: stopped at once
    return 0;
}
static HANDLE g_trigger_go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
static HANDLE g_trigger_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
static HANDLE g_trigger_target = nullptr;
static DWORD WINAPI trigger_thread(LPVOID) {
    WaitForSingleObject(g_trigger_go, INFINITE);
    const DWORD r = SuspendThread(g_trigger_target);
    if (r != static_cast<DWORD>(-1)) {
        ResumeThread(g_trigger_target);
    }
    SetEvent(g_trigger_done);
    return 0;
}

static int heaplock_case() {
    constexpr int kVictims = 6;
    constexpr int kRecorded = 512;  // records before the trigger: kVictims victims + spinners
    const size_t big = 300u * 1024u;
    g_big = static_cast<char*>(std::malloc(big + 1));
    std::memset(g_big, 'x', big);
    g_big[big] = 0;
    // The debug log keeps 256 lines; fill it with short ones so the victims' copies are made and freed.
    for (int i = 0; i < 260; ++i) {
        OutputDebugStringA("fill");
    }
    HANDLE victims[kVictims];
    for (auto& v : victims) {
        v = CreateThread(nullptr, 0, heap_victim, nullptr, 0, nullptr);
    }
    const int spinners = kRecorded - kVictims;
    HANDLE* sp = static_cast<HANDLE*>(std::calloc(static_cast<size_t>(spinners) + 1, sizeof(HANDLE)));
    int made = 0;
    for (int i = 0; i < spinners + 1; ++i) {
        sp[i] = CreateThread(nullptr, 64 * 1024, parked, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (sp[i] != nullptr) ++made;
    }
    HANDLE trig = CreateThread(nullptr, 0, trigger_thread, nullptr, 0, nullptr);
    sayf("threads: %d victims, %d spinners (+1 trigger target), trigger %d", kVictims, made, trig != nullptr ? 1 : 0);
    if (made != spinners + 1 || trig == nullptr) {
        say("could not create the threads");
        return 2;
    }
    // Records 1..(spinners): spinners in guest code, each stopped at once.
    for (int i = 0; i < spinners; ++i) {
        if (SuspendThread(sp[i]) != static_cast<DWORD>(-1)) {
            ResumeThread(sp[i]);
        }
    }
    g_trigger_target = sp[spinners];
    InterlockedExchange(&g_victim_go, 1);
    Sleep(50);
    // Rounds: suspend every victim and look where each stopped. A round in which one stopped outside guest code
    // (a fallback: 'n' or 'h' - it may hold the host heap's lock there) is kept: the trigger then runs with the
    // victims suspended. Otherwise they are resumed and the next round starts (records do not grow: same ids).
    int counts[5] = {0, 0, 0, 0, 0};  // g s n h ?
    int capped = 0, rounds = 0;
    bool kept = false;
    char where[kVictims + 1] = {};
    const double t_rounds = now_ms();
    while (!kept && rounds < 400 && now_ms() - t_rounds < 25000.0) {
        ++rounds;
        for (int k = 0; k < kVictims; ++k) {
            double ms = 0;
            (void)timed_suspend(victims[k], &ms);
            if (ms >= 900.0) {
                ++capped;
            }
            const char w = classify_stop(victims[k]);
            where[k] = w;
            const char* const order = "gsnh?";
            for (int i = 0; i < 5; ++i) {
                if (order[i] == w) {
                    ++counts[i];
                }
            }
            if (w == 'n' || w == 'h') {
                char a[160], b[160];
                describe(g_last_rip, a, sizeof a);
                describe(g_last_ret, b, sizeof b);
                sayf("T: victim %d stopped at %s, [rsp] %s, after %.0f ms", k, a, b, ms);
                kept = true;
            }
        }
        if (!kept) {
            for (int k = 0; k < kVictims; ++k) {
                ResumeThread(victims[k]);
            }
            Sleep(1);
        }
    }
    sayf("T: rounds %d, stops g=%d s=%d n=%d h=%d ?=%d, at the 1000 ms bound %d, last round %s", rounds, counts[0],
         counts[1], counts[2], counts[3], counts[4], capped, where);
    sayf("victims left suspended: %d", kVictims);
    SetEvent(g_trigger_go);
    const DWORD w = WaitForSingleObject(g_trigger_done, 3000);
    sayf("trigger (record %d, a new thread id) %s", kRecorded + 1, w == WAIT_OBJECT_0 ? "returned" : "is blocked");
    say("main waits for the host's time limit");
    WaitForSingleObject(CreateEventW(nullptr, TRUE, FALSE, nullptr), INFINITE);
    return 98;
}

// ---- sm_envlock: SuspendLock is not a leaf (record_refusal under it) ----------------------------------------------
// A victim calls SetEnvironmentVariableW with an 8 MB value in a loop: the runtime copies it and rebuilds both
// environment blocks under GuestRuntime::mutex, so the victim is in host code holding that mutex nearly all the time
// and the SuspendThread of it falls back to the 1000 ms bound (d), leaving it suspended there ("as natively"; the
// host's end resumes it first). Then (sm_envlock only) another thread calls SuspendThread with a thread handle that
// lacks THREAD_QUERY_LIMITED_INFORMATION (a DuplicateHandle the runtime owns, so admitting it takes no runtime
// mutex): the runtime records the refusal (record_refusal: GuestRuntime::mutex) while it holds SuspendLock. The
// host's end needs SuspendLock first (resume_guest_threads_at_exit) - it never gets it, and the victim is never
// resumed. sm_envlock_ctl: the same without that call (the host's end works).
static wchar_t* g_bigw = nullptr;
static DWORD WINAPI env_victim(LPVOID) {
    for (unsigned i = 1;; ++i) {
        SetEnvironmentVariableW(L"V3B_BIG", g_bigw);
        if (i % 8u == 0u) {
            SleepEx(0, FALSE);  // a cancellation point now and then
        }
    }
}
static HANDLE g_noquery = nullptr;
static volatile LONG g_noquery_go = 0;
static DWORD WINAPI noquery_suspender(LPVOID) {
    while (g_noquery_go == 0) {
        _mm_pause();
    }
    if (g_noquery_go == 2) {
        return 0;  // sm_envlock_ctl
    }
    const unsigned long long t = __rdtsc();
    while (__rdtsc() - t < 400'000'000ull) {  // ~0.1-0.2 s of guest code: main has printed by then
        _mm_pause();
    }
    const DWORD r = SuspendThread(g_noquery);
    if (r != static_cast<DWORD>(-1)) {
        ResumeThread(g_noquery);
    }
    return 0;
}
static int envlock_case(bool trigger, size_t mb = 8u, bool suspend = true) {
    const size_t n = mb / 2u * 1024u * 1024u;
    g_bigw = static_cast<wchar_t*>(std::malloc((n + 1u) * sizeof(wchar_t)));
    for (size_t i = 0; i < n; ++i) {
        g_bigw[i] = L'x';
    }
    g_bigw[n] = 0;
    const double t0 = now_ms();
    const BOOL ok = SetEnvironmentVariableW(L"V3B_BIG", g_bigw);
    sayf("T: one SetEnvironmentVariableW of %zu MB: %d, %.1f ms", mb, ok, now_ms() - t0);
    HANDLE park = CreateThread(nullptr, 0, parked, nullptr, 0, nullptr);
    HANDLE trig = CreateThread(nullptr, 0, noquery_suspender, nullptr, 0, nullptr);
    HANDLE v = CreateThread(nullptr, 0, env_victim, nullptr, 0, nullptr);
    HANDLE vdup = nullptr;
    const BOOL d1 = DuplicateHandle(GetCurrentProcess(), park, GetCurrentProcess(), &g_noquery, THREAD_SUSPEND_RESUME,
                                    FALSE, 0);
    const BOOL d2 = DuplicateHandle(GetCurrentProcess(), v, GetCurrentProcess(), &vdup, 0, FALSE, DUPLICATE_SAME_ACCESS);
    sayf("threads made: %d, handles duplicated: %d %d", park != nullptr && trig != nullptr && v != nullptr, d1, d2);
    Sleep(200);
    if (!suspend) {
        InterlockedExchange(&g_noquery_go, 2);
        say("victim not suspended; main waits for the host's time limit");
        WaitForSingleObject(park, INFINITE);
        return 98;
    }
    double ms = 0;
    const DWORD r = timed_suspend(v, &ms);
    const char w = classify_stop(vdup);  // the runtime-owned duplicate: admitted without the runtime's mutex
    InterlockedExchange(&g_noquery_go, trigger ? 1 : 2);
    sayf("T: victim suspended r=%ld after %.0f ms", static_cast<long>(r), ms);
    sayf("victim stopped in %s", w == 'h' || w == 'n' ? "host or system code" : w == 'g' ? "guest code" : "?");
    say("main waits for the host's time limit");
    WaitForSingleObject(park, INFINITE);
    return 98;
}

// ---- sm_cb_*: a thread suspended inside a guest callback that runs under a host or system lock ------------------
static LRESULT CALLBACK spin_wndproc(HWND h, UINT msg, WPARAM w, LPARAM l);
using DefWindowProcFn = LRESULT(WINAPI*)(HWND, UINT, WPARAM, LPARAM);
static DefWindowProcFn def_proc() {
    static DefWindowProcFn f = apif<DefWindowProcFn>(L"user32.dll", "DefWindowProcW");
    return f;
}
static volatile LONG g_spin_on_create = 0;
static volatile LONG g_spin_on_user = 0;
static LRESULT CALLBACK spin_wndproc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_CREATE && g_spin_on_create != 0) {
        spin_inside();
    }
    if (msg == WM_USER + 1 && g_spin_on_user != 0) {
        spin_inside();
    }
    if (msg == WM_USER + 2) {
        return 0x42;
    }
    return def_proc() != nullptr ? def_proc()(h, msg, w, l) : 0;
}

struct User32 {
    ATOM(WINAPI* reg)(const WNDCLASSW*) = nullptr;
    HWND(WINAPI* create)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID) = nullptr;
    LRESULT(WINAPI* send)(HWND, UINT, WPARAM, LPARAM) = nullptr;
    BOOL(WINAPI* destroy)(HWND) = nullptr;
    BOOL(WINAPI* get)(LPMSG, HWND, UINT, UINT) = nullptr;
    BOOL(WINAPI* peek)(LPMSG, HWND, UINT, UINT, UINT) = nullptr;
    LRESULT(WINAPI* dispatch)(const MSG*) = nullptr;
    BOOL(WINAPI* post)(HWND, UINT, WPARAM, LPARAM) = nullptr;  // PostThreadMessageW is not offered privately
    DWORD(WINAPI* msgwait)(DWORD, const HANDLE*, DWORD, DWORD, DWORD) = nullptr;
    bool ok() const { return reg && create && send && destroy && get && peek && dispatch && post && msgwait; }
};
static const User32& u32() {
    static const User32 u = [] {
        User32 x;
        x.reg = apif<decltype(x.reg)>(L"user32.dll", "RegisterClassW");
        x.create = apif<decltype(x.create)>(L"user32.dll", "CreateWindowExW");
        x.send = apif<decltype(x.send)>(L"user32.dll", "SendMessageW");
        x.destroy = apif<decltype(x.destroy)>(L"user32.dll", "DestroyWindow");
        x.get = apif<decltype(x.get)>(L"user32.dll", "GetMessageW");
        x.peek = apif<decltype(x.peek)>(L"user32.dll", "PeekMessageW");
        x.dispatch = apif<decltype(x.dispatch)>(L"user32.dll", "DispatchMessageW");
        x.post = apif<decltype(x.post)>(L"user32.dll", "PostMessageW");
        x.msgwait = apif<decltype(x.msgwait)>(L"user32.dll", "MsgWaitForMultipleObjectsEx");
        return x;
    }();
    return u;
}
static bool register_spin_class() {
    static bool done = false;
    if (!done) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = spin_wndproc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"V3bP4Spin";
        done = u32().reg(&wc) != 0;
    }
    return done;
}
static HWND make_window() {
    return u32().create(0, L"V3bP4Spin", L"v3b", WS_OVERLAPPED, 0, 0, 10, 10, nullptr, nullptr, GetModuleHandleW(nullptr),
                        nullptr);
}

// The work main does while the victim stays suspended inside its callback: every service a host lock could guard.
static void main_work(const char* what) {
    const double t0 = now_ms();
    say("main work: stdout");
    void* p = std::malloc(200000);
    std::free(p);
    DWORD slot = FlsAlloc(nullptr);
    FlsSetValue(slot, &slot);
    const bool fls_ok = FlsGetValue(slot) == &slot;
    FlsFree(slot);
    HANDLE t = CreateThread(nullptr, 0, [](LPVOID) -> DWORD { return 5; }, nullptr, 0, nullptr);
    const DWORD jw = WaitForSingleObject(t, 5000);
    sayf("main work: heap ok, fls %s, a new thread %s", fls_ok ? "ok" : "BAD", jw == WAIT_OBJECT_0 ? "joined" : "did not end in 5 s");
    if (std::strcmp(what, "window") == 0 && u32().ok() && register_spin_class()) {
        HWND w = make_window();
        const LRESULT r = w != nullptr ? u32().send(w, WM_USER + 2, 0, 0) : 0;
        if (w != nullptr) u32().destroy(w);
        sayf("main work: own window %s, SendMessage 0x%llX", w != nullptr ? "created" : "NOT created",
             static_cast<unsigned long long>(r));
    }
    sayf("T: main work %.1f ms", now_ms() - t0);
}

static bool wait_inside(DWORD ms) {
    if (WaitForSingleObject(g_inside, ms) != WAIT_OBJECT_0) {
        say("the victim did not reach its callback");
        return false;
    }
    Sleep(30);
    return true;
}

static void suspend_victim() {
    double ms = 0;
    const DWORD r = timed_suspend(g_victim, &ms);
    sayf("victim suspended inside its callback: %ld", static_cast<long>(r));
    sayf("T: SuspendThread %.1f ms", ms);
}

static LONG CALLBACK spin_veh(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode == 0xE0000001u) {
        spin_inside();
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static LONG CALLBACK main_veh(EXCEPTION_POINTERS* ep) {
    return ep->ExceptionRecord->ExceptionCode == 0xE0000002u ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
static void NTAPI spin_apc(ULONG_PTR) { spin_inside(); }

static int cb_case(const char* kind) {
    using AddVehFn = PVOID(WINAPI*)(ULONG, PVECTORED_EXCEPTION_HANDLER);
    using RemVehFn = ULONG(WINAPI*)(PVOID);
    using ApcFn = DWORD(WINAPI*)(PAPCFUNC, HANDLE, ULONG_PTR);
    using SubmitFn = BOOL(WINAPI*)(PTP_SIMPLE_CALLBACK, PVOID, PTP_CALLBACK_ENVIRON);
    using TimerFn = PTP_TIMER(WINAPI*)(PTP_TIMER_CALLBACK, PVOID, PTP_CALLBACK_ENVIRON);
    using SetTimerFn = VOID(WINAPI*)(PTP_TIMER, PFILETIME, DWORD, DWORD);
    using WaitObjFn = PTP_WAIT(WINAPI*)(PTP_WAIT_CALLBACK, PVOID, PTP_CALLBACK_ENVIRON);
    using SetWaitFn = VOID(WINAPI*)(PTP_WAIT, HANDLE, PFILETIME);
    const char* work = "plain";
    if (std::strcmp(kind, "wndcreate") == 0 || std::strcmp(kind, "wndsend") == 0) {
        if (!u32().ok()) {
            say("user32 functions unavailable");
            return 2;
        }
        work = "window";
        if (std::strcmp(kind, "wndcreate") == 0) {
            g_spin_on_create = 1;
            CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
                register_spin_class();
                make_window();  // WM_CREATE spins
                return 0;
            }, nullptr, 0, nullptr);
        } else {
            static HWND target = nullptr;
            static HANDLE made = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
                register_spin_class();
                target = make_window();
                SetEvent(made);
                MSG m;
                while (u32().get(&m, nullptr, 0, 0) > 0) {
                    u32().dispatch(&m);
                }
                return 0;
            }, nullptr, 0, nullptr);
            WaitForSingleObject(made, 5000);
            g_spin_on_user = 1;
            CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
                u32().send(target, WM_USER + 1, 0, 0);  // the owner's window procedure spins inside GetMessage
                return 0;
            }, nullptr, 0, nullptr);
        }
    } else if (std::strcmp(kind, "veh") == 0) {
        static AddVehFn add = apif<AddVehFn>(L"kernel32.dll", "AddVectoredExceptionHandler");
        static RemVehFn rem = apif<RemVehFn>(L"kernel32.dll", "RemoveVectoredExceptionHandler");
        if (add == nullptr || rem == nullptr) {
            say("AddVectoredExceptionHandler / RemoveVectoredExceptionHandler not offered");
            return 3;
        }
        add(1, spin_veh);
        CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            RaiseException(0xE0000001u, 0, 0, nullptr);
            return 0;
        }, nullptr, 0, nullptr);
        if (!wait_inside(5000)) return 2;
        suspend_victim();
        const double t0 = now_ms();
        PVOID h2 = add(1, main_veh);
        RaiseException(0xE0000002u, 0, 0, nullptr);
        rem(h2);
        sayf("main: its own vectored handler added, called and removed");
        sayf("T: vectored handler work %.1f ms", now_ms() - t0);
        main_work("plain");
        say("main returns 0");
        return 0;
    } else if (std::strcmp(kind, "apc") == 0) {
        static ApcFn q = apif<ApcFn>(L"kernel32.dll", "QueueUserAPC");
        if (q == nullptr) {
            say("QueueUserAPC not offered");
            return 3;
        }
        HANDLE t = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            SleepEx(INFINITE, TRUE);
            return 0;
        }, nullptr, 0, nullptr);
        Sleep(50);
        q(spin_apc, t, 0);
    } else if (std::strcmp(kind, "tp") == 0) {
        static SubmitFn submit = apif<SubmitFn>(L"kernel32.dll", "TrySubmitThreadpoolCallback");
        if (submit == nullptr) {
            say("TrySubmitThreadpoolCallback not offered");
            return 3;
        }
        submit([](PTP_CALLBACK_INSTANCE, PVOID) { spin_inside(); }, nullptr, nullptr);
        if (!wait_inside(5000)) return 2;
        suspend_victim();
        static volatile LONG done = 0;
        for (int i = 0; i < 8; ++i) {
            submit([](PTP_CALLBACK_INSTANCE, PVOID) { InterlockedIncrement(&done); }, nullptr, nullptr);
        }
        const double t0 = now_ms();
        while (done < 8 && now_ms() - t0 < 5000.0) Sleep(5);
        sayf("main: 8 more pool callbacks ran: %ld", static_cast<long>(done));
        main_work("plain");
        say("main returns 0");
        return 0;
    } else if (std::strcmp(kind, "tptimer") == 0 || std::strcmp(kind, "tpwait") == 0) {
        static TimerFn ct = apif<TimerFn>(L"kernel32.dll", "CreateThreadpoolTimer");
        static SetTimerFn st = apif<SetTimerFn>(L"kernel32.dll", "SetThreadpoolTimer");
        static WaitObjFn cw = apif<WaitObjFn>(L"kernel32.dll", "CreateThreadpoolWait");
        static SetWaitFn sw = apif<SetWaitFn>(L"kernel32.dll", "SetThreadpoolWait");
        if (ct == nullptr || st == nullptr || cw == nullptr || sw == nullptr) {
            say("thread-pool timer / wait not offered");
            return 3;
        }
        FILETIME due{};
        ULARGE_INTEGER u{};
        u.QuadPart = static_cast<ULONGLONG>(-10LL * 1000 * 10);  // 10 ms, relative
        due.dwLowDateTime = u.LowPart;
        due.dwHighDateTime = u.HighPart;
        static HANDLE ev = CreateEventW(nullptr, TRUE, TRUE, nullptr);
        if (std::strcmp(kind, "tptimer") == 0) {
            PTP_TIMER t = ct([](PTP_CALLBACK_INSTANCE, PVOID, PTP_TIMER) { spin_inside(); }, nullptr, nullptr);
            st(t, &due, 0, 0);
        } else {
            PTP_WAIT w = cw([](PTP_CALLBACK_INSTANCE, PVOID, PTP_WAIT, TP_WAIT_RESULT) { spin_inside(); }, nullptr, nullptr);
            sw(w, ev, nullptr);
        }
        if (!wait_inside(5000)) return 2;
        suspend_victim();
        static HANDLE fired = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        PTP_TIMER t2 = ct([](PTP_CALLBACK_INSTANCE, PVOID, PTP_TIMER) { SetEvent(fired); }, nullptr, nullptr);
        st(t2, &due, 0, 0);
        sayf("main: a second timer fired: %d", WaitForSingleObject(fired, 5000) == WAIT_OBJECT_0 ? 1 : 0);
        main_work("plain");
        say("main returns 0");
        return 0;
    } else if (std::strcmp(kind, "flsthread") == 0) {
        static DWORD slot = FlsAlloc([](PVOID) { spin_inside(); });
        CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            FlsSetValue(slot, &slot);
            return 0;  // its FLS callback spins
        }, nullptr, 0, nullptr);
    } else if (std::strcmp(kind, "tlsattach") == 0) {
        InterlockedExchange(&g_spin_tls_attach, 1);
        CreateThread(nullptr, 0, [](LPVOID) -> DWORD { return 0; }, nullptr, 0, nullptr);
    } else if (std::strcmp(kind, "tlsdetach") == 0) {
        InterlockedExchange(&g_spin_tls_detach, 1);
        CreateThread(nullptr, 0, [](LPVOID) -> DWORD { return 0; }, nullptr, 0, nullptr);
    } else if (std::strcmp(kind, "atexit") == 0) {
        std::atexit([] {
            if (GetCurrentThreadId() != g_main_tid) {
                spin_inside();
            }
        });
        CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            std::exit(9);  // its atexit handler spins
        }, nullptr, 0, nullptr);
        if (!wait_inside(5000)) return 2;
        suspend_victim();
        say("main: the exit owner is suspended in an atexit handler; main returns 0");
        return 0;
    } else {
        sayf("unknown callback kind %s", kind);
        return 2;
    }
    if (!wait_inside(5000)) return 2;
    suspend_victim();
    main_work(work);
    say("main returns 0");
    return 0;
}

// ---- sm_mark_*: a thread suspended inside each wait the runtime marks --------------------------------------------
static HANDLE g_waiting = CreateEventW(nullptr, TRUE, FALSE, nullptr);
static HANDLE g_wake = CreateEventW(nullptr, TRUE, FALSE, nullptr);
static HANDLE g_wake2 = CreateEventW(nullptr, TRUE, FALSE, nullptr);
static SRWLOCK g_mark_srw = SRWLOCK_INIT;
static CONDITION_VARIABLE g_mark_cv = CONDITION_VARIABLE_INIT;
static volatile LONG g_mark_flag = 0;
static INIT_ONCE g_mark_once = INIT_ONCE_STATIC_INIT;
static HWND g_mark_wnd = nullptr;
static volatile LONG g_apc_runs = 0;
static volatile LONG g_sent_busy = 0;
static void NTAPI host_work_apc(ULONG_PTR) {
    // Host services that take runtime locks and make system calls, for 400 ms, inside an APC delivered in a wait.
    const double t0 = now_ms();
    DWORD slot = FlsAlloc(nullptr);
    while (now_ms() - t0 < 400.0) {
        FlsSetValue(slot, &slot);
        (void)FlsGetValue(slot);
        void* p = std::malloc(100000);
        std::free(p);
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);  // the runtime's handle records and a system call
        CloseHandle(e);
    }
    FlsFree(slot);
    InterlockedIncrement(&g_apc_runs);
}

static DWORD WINAPI mark_thread(LPVOID p) {
    const char* kind = static_cast<const char*>(p);
    if (std::strcmp(kind, "wfmo") == 0 || std::strcmp(kind, "wfmoalert") == 0 || std::strcmp(kind, "wfmoapc") == 0) {
        HANDLE hs[2] = {g_wake, g_wake2};
        const BOOL alertable = std::strcmp(kind, "wfmo") != 0;
        SetEvent(g_waiting);
        DWORD r = 0;
        do {
            r = WaitForMultipleObjectsEx(2, hs, FALSE, INFINITE, alertable);
        } while (r == WAIT_IO_COMPLETION);
        return r;
    }
    if (std::strcmp(kind, "sleepex") == 0) {
        SetEvent(g_waiting);
        while (SleepEx(INFINITE, TRUE) == WAIT_IO_COMPLETION && g_mark_flag == 0) {
        }
        return 0;
    }
    if (std::strcmp(kind, "srw") == 0) {
        SetEvent(g_waiting);
        AcquireSRWLockExclusive(&g_mark_srw);
        ReleaseSRWLockExclusive(&g_mark_srw);
        return 0;
    }
    if (std::strcmp(kind, "cv") == 0) {
        AcquireSRWLockExclusive(&g_mark_srw);
        SetEvent(g_waiting);
        while (g_mark_flag == 0) {
            SleepConditionVariableSRW(&g_mark_cv, &g_mark_srw, INFINITE, 0);
        }
        ReleaseSRWLockExclusive(&g_mark_srw);
        return 0;
    }
    if (std::strcmp(kind, "initonce") == 0) {
        SetEvent(g_waiting);
        InitOnceExecuteOnce(&g_mark_once, [](PINIT_ONCE, PVOID, PVOID*) -> BOOL { return TRUE; }, nullptr, nullptr);
        return 0;
    }
    if (std::strcmp(kind, "stdin") == 0) {
        // ReadFile of the standard input, a pipe nobody writes to (CreatePipe is refused privately).
        SetEvent(g_waiting);
        char b[4];
        DWORD n = 0;
        ReadFile(GetStdHandle(STD_INPUT_HANDLE), b, 1, &n, nullptr);
        return n;
    }
    if (std::strcmp(kind, "msgwait") == 0) {
        // No window: nothing is queued, so the wait blocks until g_wake.
        SetEvent(g_waiting);
        return u32().msgwait(1, &g_wake, INFINITE, QS_ALLINPUT, 0);
    }
    if (std::strcmp(kind, "getmessage") == 0 || std::strcmp(kind, "msgsent") == 0) {
        register_spin_class();
        g_mark_wnd = make_window();
        MSG pm;
        while (u32().peek(&pm, nullptr, 0, 0, PM_REMOVE)) {
            u32().dispatch(&pm);
        }
        SetEvent(g_waiting);
        MSG m;
        while (u32().get(&m, nullptr, 0, 0) > 0) {
            u32().dispatch(&m);
        }
        return 0;
    }
    return 99;
}

static LRESULT CALLBACK busy_wndproc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_USER + 3) {
        // A sent message processed inside GetMessage: host services with runtime locks and system calls, 400 ms.
        InterlockedExchange(&g_sent_busy, 1);
        host_work_apc(0);
        InterlockedExchange(&g_sent_busy, 0);
        return 0x43;
    }
    return spin_wndproc(h, msg, w, l);
}

static int mark_case(const char* kind) {
    if ((std::strcmp(kind, "getmessage") == 0 || std::strcmp(kind, "msgwait") == 0 || std::strcmp(kind, "msgsent") == 0) &&
        !u32().ok()) {
        say("user32 functions unavailable");
        return 2;
    }
    if (std::strcmp(kind, "msgsent") == 0) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = busy_wndproc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"V3bP4Spin";
        u32().reg(&wc);
    }
    if (std::strcmp(kind, "srw") == 0) {
        AcquireSRWLockExclusive(&g_mark_srw);
    }
    static HANDLE once_inside = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (std::strcmp(kind, "initonce") == 0) {
        // Another thread runs the init function and stays inside it until released.
        CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            InitOnceExecuteOnce(&g_mark_once, [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
                SetEvent(once_inside);
                WaitForSingleObject(g_wake2, INFINITE);
                return TRUE;
            }, nullptr, nullptr);
            return 0;
        }, nullptr, 0, nullptr);
        WaitForSingleObject(once_inside, 5000);
    }
    char* kcopy = _strdup(kind);
    DWORD tid = 0;
    HANDLE t = CreateThread(nullptr, 0, mark_thread, kcopy, 0, &tid);
    WaitForSingleObject(g_waiting, 5000);
    Sleep(100);  // into the kernel call
    // 50 suspensions of the blocked thread: each must stop it at once (no fallback line in the debug log).
    double worst = 0;
    int ok = 0;
    for (int i = 0; i < 50; ++i) {
        double ms = 0;
        const DWORD r = timed_suspend(t, &ms);
        if (r == 0u) ++ok;
        if (ms > worst) worst = ms;
        ResumeThread(t);
    }
    sayf("blocked in %s: %d of 50 suspensions returned 0", kind, ok);
    sayf("T: slowest SuspendThread %.2f ms", worst);
    if (std::strcmp(kind, "msgsent") == 0) {
        // A callback delivered inside the wait (a message sent to the waiting thread's window) that runs host services
        // with runtime locks and system calls for 400 ms. The thread is suspended and resumed throughout; main's own
        // calls of the same services must never hang. (QueueUserAPC is not offered to guests: no APC case.)
        CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            u32().send(g_mark_wnd, WM_USER + 3, 0, 0);
            return 0;
        }, nullptr, 0, nullptr);
        const double t0 = now_ms();
        double main_worst = 0;
        int rounds = 0;
        while (now_ms() - t0 < 350.0) {
            if (SuspendThread(t) != static_cast<DWORD>(-1)) {
                const double c0 = now_ms();
                DWORD slot = FlsAlloc(nullptr);
                FlsSetValue(slot, &slot);
                FlsFree(slot);
                void* p = std::malloc(100000);
                std::free(p);
                HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                CloseHandle(e);
                const double c = now_ms() - c0;
                if (c > main_worst) main_worst = c;
                ResumeThread(t);
                ++rounds;
            }
            Sleep(1);
        }
        sayf("callback inside the wait: main's services stayed usable (%s)", main_worst < 2000.0 ? "yes" : "NO");
        sayf("T: %d rounds, main's slowest service call %.2f ms while the thread was suspended", rounds, main_worst);
        Sleep(200);
    }
    if (std::strcmp(kind, "sleepex") == 0 || std::strcmp(kind, "stdin") == 0) {
        // Nothing wakes these (no APC, nobody writes): the exit ends the thread.
        say("the thread was left in its wait");
        return 0;
    }
    // Wake the thread and join it.
    InterlockedExchange(&g_mark_flag, 1);
    SetEvent(g_wake);
    SetEvent(g_wake2);
    if (std::strcmp(kind, "srw") == 0) {
        ReleaseSRWLockExclusive(&g_mark_srw);
    }
    if (std::strcmp(kind, "cv") == 0) {
        AcquireSRWLockExclusive(&g_mark_srw);
        WakeAllConditionVariable(&g_mark_cv);
        ReleaseSRWLockExclusive(&g_mark_srw);
    }
    if (std::strcmp(kind, "getmessage") == 0 || std::strcmp(kind, "msgsent") == 0) {
        u32().post(g_mark_wnd, WM_QUIT, 0, 0);
    }
    const DWORD w = WaitForSingleObject(t, 5000);
    sayf("the thread %s", w == WAIT_OBJECT_0 ? "was woken and ended" : "did NOT end");
    return 0;
}

// ---- sm_race: SuspendThread racing the host's time limit ---------------------------------------------------------
static HANDLE g_race_b = nullptr, g_race_c = nullptr;
static int race_case() {
    g_race_b = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        for (;;) {
            for (int i = 0; i < 1000; ++i) _mm_pause();
            Sleep(0);
        }
    }, nullptr, 0, nullptr);
    g_race_c = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        HANDLE me = nullptr;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &me, 0, FALSE, DUPLICATE_SAME_ACCESS);
        for (;;) {
            SuspendThread(me);  // suspends itself; the suspender thread resumes it
        }
    }, nullptr, 0, nullptr);
    for (int k = 0; k < 2; ++k) {
        CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            for (;;) {
                if (SuspendThread(g_race_b) != static_cast<DWORD>(-1)) {
                    ResumeThread(g_race_b);
                }
                ResumeThread(g_race_c);
            }
        }, nullptr, 0, nullptr);
    }
    say("suspenders run; main waits for the host's time limit");
    WaitForSingleObject(CreateEventW(nullptr, TRUE, FALSE, nullptr), INFINITE);
    return 97;
}

// ---- sm_gtc: GetThreadContext ------------------------------------------------------------------------------------
static int gtc_case() {
    using GtcFn = BOOL(WINAPI*)(HANDLE, LPCONTEXT);
    using StcFn = BOOL(WINAPI*)(HANDLE, const CONTEXT*);
    GtcFn gtc = apif<GtcFn>(L"kernel32.dll", "GetThreadContext");
    StcFn stc = apif<StcFn>(L"kernel32.dll", "SetThreadContext");
    sayf("GetThreadContext offered: %d, SetThreadContext offered: %d", gtc != nullptr ? 1 : 0, stc != nullptr ? 1 : 0);
    if (gtc == nullptr) {
        return 0;
    }
    HANDLE w = CreateThread(nullptr, 0, guest_spinner, nullptr, 0, nullptr);
    Sleep(20);
    auto show = [&](const char* what, HANDLE h, DWORD flags) {
        alignas(16) CONTEXT c{};
        c.ContextFlags = flags;
        SetLastError(0);
        const BOOL ok = gtc(h, &c);
        const DWORD err = ok ? 0u : GetLastError();
        const auto exe = reinterpret_cast<ULONG_PTR>(GetModuleHandleW(nullptr));
        const bool in_exe = ok && c.Rip >= exe && c.Rip < exe + 0x100000;
        sayf("%s: ok=%d err=%lu rip-in-exe=%d dr7=%llu", what, ok ? 1 : 0, err, in_exe ? 1 : 0,
             ok && (flags & CONTEXT_DEBUG_REGISTERS) == CONTEXT_DEBUG_REGISTERS ? static_cast<unsigned long long>(c.Dr7) : 0ull);
    };
    SuspendThread(w);
    show("suspended guest thread, CONTEXT_CONTROL", w, CONTEXT_CONTROL);
    show("suspended guest thread, CONTEXT_ALL", w, CONTEXT_ALL);
    show("suspended guest thread, CONTEXT_DEBUG_REGISTERS", w, CONTEXT_DEBUG_REGISTERS);
    HANDLE limited = nullptr;
    DuplicateHandle(GetCurrentProcess(), w, GetCurrentProcess(), &limited, THREAD_QUERY_LIMITED_INFORMATION | THREAD_SUSPEND_RESUME,
                    FALSE, 0);
    show("handle without THREAD_GET_CONTEXT", limited, CONTEXT_CONTROL);
    ResumeThread(w);
    show("pseudo-handle of the calling thread", GetCurrentThread(), CONTEXT_CONTROL);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    show("an event handle", ev, CONTEXT_CONTROL);
    show("NULL", nullptr, CONTEXT_CONTROL);
    show("an invalid value", reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(0x7FFC)), CONTEXT_CONTROL);
    show("GetCurrentProcess()", GetCurrentProcess(), CONTEXT_CONTROL);
    g_spin_stop = 1;
    WaitForSingleObject(w, 5000);
    return 0;
}

// ---- sm_ntsuspend: other routes to suspend a thread ---------------------------------------------------------------
static int other_routes_case() {
    const char* names[][2] = {{"ntdll.dll", "NtSuspendThread"}, {"ntdll.dll", "NtResumeThread"}, {"ntdll.dll", "ZwSuspendThread"},
                              {"ntdll.dll", "NtSuspendProcess"}, {"ntdll.dll", "RtlSuspendThread"}, {"kernel32.dll", "TerminateThread"},
                              {"kernel32.dll", "DebugActiveProcess"}, {"kernel32.dll", "Wow64SuspendThread"},
                              {"kernelbase.dll", "SuspendThread"}};
    for (auto& n : names) {
        wchar_t m[32];
        std::mbstowcs(m, n[0], 32);
        sayf("%s!%s offered: %d", n[0], n[1], api(m, n[1]) != nullptr ? 1 : 0);
    }
    return 0;
}

// =====================================================================================================================
// Pass 5 (X12 / X13 / F1 at a607fb4)
// =====================================================================================================================

// ---- p5_env*: GuestRuntime::mutex on the host's end path (X12, P1) --------------------------------------------------
// p5_envspin_nocp: a victim calls SetEnvironmentVariableW with an 8 MB value in a loop and never reaches a cancellation
// point (no wait, no sleep): it keeps GuestRuntime::mutex busy until the host's end strands it. p5_envspin4: four such
// victims, each with SleepEx(0) every 8 calls (they end at the time limit).
static DWORD WINAPI env_victim_nocp(LPVOID) {
    for (;;) {
        SetEnvironmentVariableW(L"V3B_BIG", g_bigw);
    }
}
static int envspin_case(int victims, bool cancellation_points, size_t mb = 8u) {
    const size_t n = mb / 2u * 1024u * 1024u;
    g_bigw = static_cast<wchar_t*>(std::malloc((n + 1u) * sizeof(wchar_t)));
    for (size_t i = 0; i < n; ++i) {
        g_bigw[i] = L'x';
    }
    g_bigw[n] = 0;
    for (int i = 0; i < victims; ++i) {
        CloseHandle(CreateThread(nullptr, 0, cancellation_points ? env_victim : env_victim_nocp, nullptr, 0, nullptr));
    }
    Sleep(300);
    say("victims running; main waits for the host's time limit");
    WaitForSingleObject(g_park, INFINITE);
    return 98;
}

// p5_envfault[_main]: SetEnvironmentVariableW with a value pointer that cannot be read, inside __try. Natively the
// access violation is raised before any lock is taken (the value is measured first) and the guest catches it; the
// environment stays usable. The runtime reads the value while it holds GuestRuntime::mutex (set_env).
static DWORD g_env_fault_code = 0;
static void env_fault_call() {
    __try {
        SetEnvironmentVariableW(L"V3B_FAULT", reinterpret_cast<LPCWSTR>(static_cast<ULONG_PTR>(1)));
        g_env_fault_code = 0;
    } __except (g_env_fault_code = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) {
    }
}
static HANDLE g_p5_done_fault() {
    static HANDLE e = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return e;
}
static DWORD WINAPI env_after_fault(LPVOID) {
    const BOOL ok = SetEnvironmentVariableW(L"V3B_AFTER", L"1");
    wchar_t b[8] = {};
    const DWORD n = GetEnvironmentVariableW(L"V3B_AFTER", b, 8);
    return ok != FALSE && n == 1 ? 1u : 0u;
}
static int envfault_case(bool on_worker, bool park = false) {
    if (park) {
        // The worker catches the fault, then waits (a cancellation point) and never calls the runtime again.
        CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            env_fault_call();
            SetEvent(g_p5_done_fault());
            WaitForSingleObject(g_park, INFINITE);
            return 0;
        }, nullptr, 0, nullptr);
        WaitForSingleObject(g_p5_done_fault(), INFINITE);
        sayf("worker: exception 0x%08lX; it waits", g_env_fault_code);
        say("main returns 0");
        return 0;
    }
    if (on_worker) {
        HANDLE w = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            env_fault_call();
            return 0;
        }, nullptr, 0, nullptr);
        WaitForSingleObject(w, INFINITE);
        CloseHandle(w);
        sayf("worker: exception 0x%08lX", g_env_fault_code);
        HANDLE t = CreateThread(nullptr, 0, env_after_fault, nullptr, 0, nullptr);
        const DWORD r = WaitForSingleObject(t, 3000);
        DWORD code = 0;
        GetExitCodeThread(t, &code);
        sayf("environment usable afterwards: %s", r == WAIT_OBJECT_0 && code == 1 ? "yes" : r == WAIT_OBJECT_0 ? "no" : "blocked");
    } else {
        env_fault_call();
        sayf("main: exception 0x%08lX", g_env_fault_code);
    }
    say("main returns 0");
    return 0;
}

// ---- p5_ff_*: FLS (X13) -----------------------------------------------------------------------------------------
static DWORD g_p5_slot = FLS_OUT_OF_INDEXES;
static volatile LONG g_p5_cb_runs = 0;
static HANDLE g_p5_go = CreateEventW(nullptr, FALSE, FALSE, nullptr);
static HANDLE g_p5_done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
static HANDLE g_p5_go2 = CreateEventW(nullptr, FALSE, FALSE, nullptr);
static BOOL g_p5_r = FALSE;
static DWORD g_p5_err = 0;

static const char* val(void* p) { return p != nullptr ? static_cast<const char*>(p) : "NULL"; }

// The callback of the FlsFree cases: prints, then acts by the value it is called with.
static void WINAPI p5_cb(PVOID p) {
    const char* v = static_cast<const char*>(p);
    const LONG n = InterlockedIncrement(&g_p5_cb_runs);
    sayf("p5 callback %s #%ld (%s)", v, n, who());
    if (std::strcmp(v, "exit77") == 0) {
        ExitThread(77);
    }
    if (std::strcmp(v, "throw") == 0) {
        throw 5;
    }
    if (std::strcmp(v, "sleepforever") == 0) {
        for (;;) {
            SleepEx(5, FALSE);
        }
    }
    if (std::strcmp(v, "letother") == 0) {
        SetEvent(g_p5_go);  // the other thread acts on the slot now, while this callback runs
        const DWORD w = WaitForSingleObject(g_p5_done, 1500);
        if (w == WAIT_OBJECT_0) {
            sayf("other thread's call during this FlsFree returned %d err=%lu", g_p5_r ? 1 : 0, g_p5_err);
        } else {
            say("other thread's call during this FlsFree did not return within 1.5 s");
        }
    }
}

// After an FlsFree that did not return normally: the slot as main sees it, and whether its index comes back.
static void p5_slot_state(const char* tag) {
    struct R {
        BOOL set{FALSE}, fr{FALSE};
        DWORD set_err{0}, get_err{0}, fr_err{0}, again{0};
        void* got{nullptr};
    };
    static R r;
    r = R{};
    HANDLE t = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        SetLastError(0);
        r.set = FlsSetValue(g_p5_slot, const_cast<char*>("probe"));
        r.set_err = r.set ? 0 : GetLastError();
        SetLastError(0);
        r.got = FlsGetValue(g_p5_slot);
        r.get_err = GetLastError();
        SetLastError(0);
        r.fr = FlsFree(g_p5_slot);
        r.fr_err = r.fr ? 0 : GetLastError();
        r.again = FlsAlloc(nullptr);
        return 0;
    }, nullptr, 0, nullptr);
    if (WaitForSingleObject(t, 3000) != WAIT_OBJECT_0) {
        sayf("%s: slot operations on another thread did not return within 3 s", tag);
        return;
    }
    CloseHandle(t);
    sayf("%s: FlsSetValue %d err=%lu, FlsGetValue %s err=%lu, FlsFree %d err=%lu, FlsAlloc gives %s index", tag,
         r.set ? 1 : 0, r.set_err, val(r.got), r.get_err, r.fr ? 1 : 0, r.fr_err,
         r.again == g_p5_slot ? "the same" : r.again == FLS_OUT_OF_INDEXES ? "no" : "another");
}

// p5_ff_wexit: a worker's FlsFree runs the callback, which calls ExitThread(77).
// p5_ff_wthrow: a worker's FlsFree runs the callback, which throws; the worker catches around FlsFree.
static int ff_worker_case(const char* value) {
    g_p5_slot = FlsAlloc(p5_cb);
    static const char* s_value;
    s_value = value;
    HANDLE w = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        FlsSetValue(g_p5_slot, const_cast<char*>(s_value));
        try {
            const BOOL ok = FlsFree(g_p5_slot);
            sayf("worker: FlsFree returned %d", ok ? 1 : 0);
        } catch (int e) {
            sayf("worker: caught %d from FlsFree", e);
        }
        return 5;
    }, nullptr, 0, nullptr);
    const DWORD wr = WaitForSingleObject(w, 5000);
    DWORD code = 0;
    GetExitCodeThread(w, &code);
    sayf("worker %s, exit code %lu, callback runs %ld", wr == WAIT_OBJECT_0 ? "ended" : "did not end", code, g_p5_cb_runs);
    p5_slot_state("after");
    say("main returns 0");
    return 0;
}

// p5_ff_setduring: another thread calls FlsSetValue on the slot while main's FlsFree runs the slot's callback; then
// it reads the slot and ends (does its value get a callback?). p5_ff_freeduring: the other thread calls FlsFree.
static int ff_during_case(bool free_it) {
    g_p5_slot = FlsAlloc(p5_cb);
    FlsSetValue(g_p5_slot, const_cast<char*>("letother"));
    static bool s_free;
    s_free = free_it;
    HANDLE t = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        WaitForSingleObject(g_p5_go, INFINITE);
        SetLastError(0);
        g_p5_r = s_free ? FlsFree(g_p5_slot) : FlsSetValue(g_p5_slot, const_cast<char*>("t1"));
        g_p5_err = g_p5_r ? 0 : GetLastError();
        SetEvent(g_p5_done);
        WaitForSingleObject(g_p5_go2, INFINITE);
        SetLastError(0);
        void* v = FlsGetValue(g_p5_slot);
        sayf("other thread after the FlsFree: FlsGetValue %s err=%lu; it ends", val(v), GetLastError());
        return 0;
    }, nullptr, 0, nullptr);
    SetLastError(0);
    const BOOL ok = FlsFree(g_p5_slot);
    sayf("main: FlsFree returned %d err=%lu", ok ? 1 : 0, ok ? 0ul : GetLastError());
    SetEvent(g_p5_go2);
    const DWORD w = WaitForSingleObject(t, 3000);
    sayf("other thread %s; callback runs %ld", w == WAIT_OBJECT_0 ? "ended" : "did not end within 3 s", g_p5_cb_runs);
    const DWORD again = FlsAlloc(nullptr);
    sayf("FlsAlloc gives %s index", again == g_p5_slot ? "the same" : again == FLS_OUT_OF_INDEXES ? "no" : "another");
    say("main returns 0");
    return 0;
}

// p5_ff_reuse2: a thread holds a value in slot s; main frees s and allocates it again (the same index, another
// callback); the thread reads it (NULL: the old allocation's value), sets a new value and ends (the new callback
// runs for the new value only).
static void WINAPI p5_cb_new(PVOID p) { sayf("new allocation's callback %s (%s)", val(p), who()); }
static int ff_reuse2_case() {
    g_p5_slot = FlsAlloc(p5_cb);
    HANDLE t = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        FlsSetValue(g_p5_slot, const_cast<char*>("old"));
        SetEvent(g_p5_done);
        WaitForSingleObject(g_p5_go, INFINITE);
        SetLastError(0);
        void* v = FlsGetValue(g_p5_slot);
        sayf("thread: after the reuse FlsGetValue %s err=%lu", val(v), GetLastError());
        const BOOL ok = FlsSetValue(g_p5_slot, const_cast<char*>("new"));
        sayf("thread: FlsSetValue(new) %d; it ends", ok ? 1 : 0);
        return 0;
    }, nullptr, 0, nullptr);
    WaitForSingleObject(g_p5_done, INFINITE);
    const BOOL fr = FlsFree(g_p5_slot);
    const DWORD again = FlsAlloc(p5_cb_new);
    sayf("main: FlsFree %d, FlsAlloc gives %s index", fr ? 1 : 0, again == g_p5_slot ? "the same" : "another");
    g_p5_slot = again;
    SetEvent(g_p5_go);
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    sayf("thread ended; old callback runs %ld", g_p5_cb_runs);
    say("main returns 0");
    return 0;
}

// p5_ff_tl_exitcb: a worker's FLS callback, run when the worker returns, sleeps forever; main suspends and resumes
// it 20 times, leaves it suspended and waits for the host's time limit. p5_ff_tl_freecb: the callback is run by the
// worker's FlsFree; main does not touch it.
static int ff_timelimit_case(bool in_free) {
    g_p5_slot = FlsAlloc(p5_cb);
    static bool s_in_free;
    s_in_free = in_free;
    HANDLE w = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        FlsSetValue(g_p5_slot, const_cast<char*>("sleepforever"));
        if (s_in_free) {
            FlsFree(g_p5_slot);
        }
        return 0;
    }, nullptr, 0, nullptr);
    while (g_p5_cb_runs == 0) {
        Sleep(1);
    }
    if (!in_free) {
        for (int i = 0; i < 20; ++i) {
            double ms = 0;
            const DWORD r = timed_suspend(w, &ms);
            if (i < 19) {
                ResumeThread(w);
            }
            if (i == 0 || i == 19) {
                sayf("suspend %d: r=%ld", i, static_cast<long>(r));
                sayf("T: suspend %d took %.1f ms", i, ms);
            }
            Sleep(2);
        }
    }
    say("main waits for the host's time limit");
    WaitForSingleObject(g_park, INFINITE);
    return 98;
}

// p5_ff_getfreed: FlsGetValue / FlsSetValue / FlsFree of a slot this thread freed (not allocated again).
static int ff_getfreed_case() {
    const DWORD s = FlsAlloc(nullptr);
    FlsSetValue(s, const_cast<char*>("x"));
    const BOOL f1 = FlsFree(s);
    SetLastError(0);
    void* v = FlsGetValue(s);
    const DWORD e1 = GetLastError();
    SetLastError(0);
    const BOOL ok = FlsSetValue(s, const_cast<char*>("y"));
    const DWORD e2 = GetLastError();
    SetLastError(0);
    void* v2 = FlsGetValue(s);
    const DWORD e3 = GetLastError();
    SetLastError(0);
    const BOOL f2 = FlsFree(s);
    const DWORD e4 = GetLastError();
    sayf("FlsFree %d; then FlsGetValue %s err=%lu; FlsSetValue %d err=%lu; FlsGetValue %s err=%lu; FlsFree %d err=%lu",
         f1 ? 1 : 0, val(v), e1, ok ? 1 : 0, e2, val(v2), e3, f2 ? 1 : 0, e4);
    return 0;
}

// ---- p5_ini_*: the EXE's initializer tables (F1, gate G3 instrumentation) ---------------------------------------
struct IniProbe {
    IniProbe() {
        if (std::strncmp(g_case, "p5_ini_", 7) != 0) {
            return;
        }
        const char* k = g_case + 7;
        say("initializer runs");
        if (std::strcmp(k, "throw") == 0) {
            throw 9;
        }
        if (std::strcmp(k, "fault") == 0) {
            *static_cast<volatile int*>(nullptr) = 1;
        }
        if (std::strcmp(k, "exit") == 0) {
            std::exit(9);
        }
        if (std::strcmp(k, "spin") == 0) {
            for (;;) {
                SleepEx(10, FALSE);
            }
        }
        if (std::strcmp(k, "thread") == 0) {
            // An initializer that starts a thread and joins it (the thread's own CRT use runs inside the table).
            HANDLE t = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
                say("thread started by an initializer");
                return 3;
            }, nullptr, 0, nullptr);
            WaitForSingleObject(t, INFINITE);
            CloseHandle(t);
        }
    }
} g_ini_probe;

// ---- p5_files: guest-owned host handles (open_guest_handles, F1) ------------------------------------------------
static volatile LONG g_files_stop = 0;
static DWORD WINAPI classify_loop(LPVOID) {
    const HANDLE o = GetStdHandle(STD_OUTPUT_HANDLE);
    while (g_files_stop == 0) {
        (void)GetFileType(o);  // a handle-taking service: classified under the runtime state lock
    }
    return 0;
}
static int files_case() {
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    HANDLE f1 = CreateFileW(self, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    HANDLE f2 = nullptr;
    const BOOL d = DuplicateHandle(GetCurrentProcess(), f1, GetCurrentProcess(), &f2, 0, FALSE, DUPLICATE_SAME_ACCESS);
    sayf("opened %d, duplicated %d", f1 != INVALID_HANDLE_VALUE ? 1 : 0, d ? 1 : 0);
    HANDLE t[2] = {CreateThread(nullptr, 0, classify_loop, nullptr, 0, nullptr),
                   CreateThread(nullptr, 0, classify_loop, nullptr, 0, nullptr)};
    Sleep(400);
    InterlockedExchange(&g_files_stop, 1);
    WaitForMultipleObjects(2, t, TRUE, INFINITE);
    say("main returns 0 with both handles open");
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        say("usage: m11_v3b_p4 <case>");
        return 2;
    }
    if (is_case("ok")) {
        say("ok");
        return 0;
    }
    if (xe() || xf()) {
        return run_x();
    }
    if (is_case("sm_mutual2")) return ring_case(2, false, false);
    if (is_case("sm_ring3")) return ring_case(3, false, false);
    if (is_case("sm_mutual_hang")) return ring_case(2, false, true);
    if (is_case("sm_ring3_hang")) return ring_case(3, false, true);
    if (is_case("sm_storm")) return ring_case(2, true, false);
    if (is_case("sm_heaplock")) return heaplock_case();
    if (is_case("sm_envlock")) return envlock_case(true);
    if (is_case("sm_envlock_ctl")) return envlock_case(false);
    if (is_case("sm_envlock_big")) return envlock_case(true, 64u);
    if (is_case("sm_envspin")) return envlock_case(false, 8u, false);
    if (std::strncmp(g_case, "sm_cb_", 6) == 0) return cb_case(g_case + 6);
    if (std::strncmp(g_case, "sm_mark_", 8) == 0) return mark_case(g_case + 8);
    if (is_case("sm_race")) return race_case();
    if (is_case("sm_gtc")) return gtc_case();
    if (is_case("sm_routes")) return other_routes_case();
    // pass 5
    if (is_case("p5_envspin_nocp")) return envspin_case(1, false);
    if (is_case("p5_envspin4")) return envspin_case(4, true);
    if (is_case("p5_envspin_nocp_big")) return envspin_case(1, false, 64u);
    if (is_case("p5_envfault")) return envfault_case(true);
    if (is_case("p5_envfault_main")) return envfault_case(false);
    if (is_case("p5_envfault_park")) return envfault_case(true, true);
    if (is_case("p5_ff_wexit")) return ff_worker_case("exit77");
    if (is_case("p5_ff_wthrow")) return ff_worker_case("throw");
    if (is_case("p5_ff_setduring")) return ff_during_case(false);
    if (is_case("p5_ff_freeduring")) return ff_during_case(true);
    if (is_case("p5_ff_reuse2")) return ff_reuse2_case();
    if (is_case("p5_ff_getfreed")) return ff_getfreed_case();
    if (is_case("p5_ff_tl_exitcb")) return ff_timelimit_case(false);
    if (is_case("p5_ff_tl_freecb")) return ff_timelimit_case(true);
    if (std::strncmp(g_case, "p5_ini_", 7) == 0) {
        say("main runs");
        return 0;
    }
    if (is_case("p5_files")) return files_case();
    sayf("unknown case %s", argv[1]);
    return 2;
}
