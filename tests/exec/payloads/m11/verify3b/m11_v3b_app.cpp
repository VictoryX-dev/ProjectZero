// SPDX-License-Identifier: GPL-3.0-or-later
// Verifier V3-B guest (independent verification of ADR-062: runtime lifecycle, heap, locks, exit paths,
// state between guests). A stock /MD console program; argv[1] names one case. The same EXE runs natively
// and as a private-runtime guest (tests/m11/m11_verify3b_tests.cpp compares the two).
//
// Output: most cases write with WriteFile on the standard output handle (say/sayf), so lines written from
// TLS callbacks, FLS callbacks, atexit handlers and destructors keep their exact order. Exit-route cases
// ("x_" prefix) also trace the EXE's TLS callbacks, FLS callbacks, thread_local and static destructors.
#include <windows.h>
#include <fcntl.h>
#include <float.h>
#include <io.h>
#include <locale.h>
#include <process.h>
#include <signal.h>
#include <eh.h>
#include <emmintrin.h>

#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <future>
#include <locale>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>


// ---- output -----------------------------------------------------------------------------------------------
static void say(const char* s) {
    DWORD w = 0;
    const HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    WriteFile(h, s, static_cast<DWORD>(std::strlen(s)), &w, nullptr);
    WriteFile(h, "\n", 1, &w, nullptr);
}

static void sayf(const char* fmt, ...) {
    char b[600];
    va_list a;
    va_start(a, fmt);
    std::vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    say(b);
}

// ---- case name (available to TLS callbacks before the C runtime of the EXE starts) ------------------------
static char g_case[64] = "";
static bool g_trace = false;  // "x_" cases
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
    g_trace = std::strncmp(g_case, "x_", 2) == 0;
}

static bool is_case(const char* n) { return std::strcmp(g_case, n) == 0; }
static thread_local bool t_cancel_mark = false;  // x_thdetach_cancelled: the worker the exit ends
static CRITICAL_SECTION g_orphan_cs;               // x_*_orphan_cs: entered by a worker that then ended
static const char* who() { return GetCurrentThreadId() == g_main_tid ? "main" : "other"; }

// ---- TLS callback of the EXE -------------------------------------------------------------------------------
static void NTAPI v3b_tls(PVOID, DWORD reason, PVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        parse_case();
        g_main_tid = GetCurrentThreadId();
    }
    static const char* const kReason[] = {"process_detach", "process_attach", "thread_attach", "thread_detach"};
    if (g_trace && reason <= 3) {
        sayf("tls %s %s", kReason[reason], who());
    }
    if (reason == DLL_PROCESS_ATTACH && is_case("x_tls_exitprocess")) {
        say("tls callback calls ExitProcess(21)");
        ExitProcess(21);
    }
    if (reason == DLL_PROCESS_ATTACH && is_case("x_tls_exit")) {
        say("tls callback calls exit(22)");
        std::exit(22);
    }
    if (reason == DLL_THREAD_ATTACH && is_case("x_tls_thread_exitprocess")) {
        say("thread-attach tls callback calls ExitProcess(23)");
        ExitProcess(23);
    }
    if (reason == DLL_THREAD_ATTACH && is_case("x_tls_thread_exit")) {
        say("thread-attach tls callback calls exit(26)");
        std::exit(26);
    }
    if (reason == DLL_THREAD_DETACH && is_case("x_tls_thdetach_exitprocess")) {
        say("thread-detach tls callback calls ExitProcess(27)");
        ExitProcess(27);
    }
    // Pass 3: the edges of the V3B-14 rule (an exit inside DLL_THREAD_DETACH ends with the loader's fast fail).
    if (reason == DLL_THREAD_DETACH && is_case("x_tls_thdetach_exit")) {
        say("thread-detach tls callback calls exit(37)");
        std::exit(37);
    }
    if (reason == DLL_THREAD_DETACH && is_case("x_tls_thdetach_terminate")) {
        say("thread-detach tls callback calls TerminateProcess(38)");
        TerminateProcess(GetCurrentProcess(), 38);
    }
    if (reason == DLL_THREAD_DETACH && is_case("x_tls_thdetach_abort")) {
        say("thread-detach tls callback calls abort");
        std::abort();
    }
    if (reason == DLL_THREAD_DETACH && is_case("x_tls_thdetach_av")) {
        say("thread-detach tls callback faults");
        *static_cast<volatile int*>(nullptr) = 6;
    }
    if (reason == DLL_THREAD_DETACH && is_case("x_tls_thdetach_nested")) {
        say("thread-detach tls callback calls exit(39); its atexit handler calls _exit(40)");
        std::exit(39);
    }
    if (reason == DLL_THREAD_DETACH && is_case("x_tls_main_exitthread") && GetCurrentThreadId() == g_main_tid) {
        say("main's thread-detach tls callback calls ExitProcess(41)");
        ExitProcess(41);
    }
    if (reason == DLL_PROCESS_DETACH && is_case("x_pdetach_orphan_cs")) {
        // Pass 3, item 4 re-check: natively the loader ends the process when the thread running process detach
        // waits for a critical section whose owner has ended.
        say("tls process_detach enters a critical section an ended thread holds");
        EnterCriticalSection(&g_orphan_cs);
        say("entered (should not print)");
    }
    if (reason == DLL_THREAD_DETACH && is_case("x_thdetach_cancelled") && t_cancel_mark) {
        say("thread-detach tls callback of a thread ended by the exit calls ExitProcess(46) (should not print)");
        ExitProcess(46);
    }
    if (reason == DLL_PROCESS_DETACH && is_case("x_fp_detach")) {
        // Leaves the floating-point state of the thread that runs DLL_PROCESS_DETACH changed.
        _mm_setcsr((_mm_getcsr() & ~0x6000u) | 0x2000u | 0x8040u);  // round down, FTZ, DAZ
        unsigned cw = 0;
        _controlfp_s(&cw, _RC_UP, _MCW_RC);
        say("tls process_detach changed MXCSR and the x87 control word");
    }
}

#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:p_v3b_tls")
#pragma const_seg(".CRT$XLB")
extern "C" const PIMAGE_TLS_CALLBACK p_v3b_tls = v3b_tls;
#pragma const_seg()

// ---- traced exit-phase objects -----------------------------------------------------------------------------
static DWORD g_fls = FLS_OUT_OF_INDEXES;

static void WINAPI fls_cb(PVOID v) {
    sayf("fls callback %s", static_cast<const char*>(v));
    if (is_case("x_av_fls_worker") && std::strcmp(static_cast<const char*>(v), "worker") == 0) {
        *static_cast<volatile int*>(nullptr) = 1;
    }
    if (is_case("x_av_fls_main") && std::strcmp(static_cast<const char*>(v), "main") == 0) {
        *static_cast<volatile int*>(nullptr) = 1;
    }
    if (is_case("x_fls_exit") && std::strcmp(static_cast<const char*>(v), "joined") == 0) {
        say("fls callback calls exit(43)");
        std::exit(43);
    }
}

struct TlObj {
    const char* name = "unset";
    ~TlObj() {
        if (g_trace) {
            sayf("thread_local dtor %s", name);
        }
        if (is_case("x_av_tl_worker") && std::strcmp(name, "worker") == 0) {
            *static_cast<volatile int*>(nullptr) = 2;
        }
        if (is_case("x_av_tl_main") && std::strcmp(name, "main") == 0) {
            *static_cast<volatile int*>(nullptr) = 2;
        }
        // Once only: natively exit() runs the exiting thread's thread_local destructors again, so an unguarded
        // exit() here recurses until the stack overflows (measured).
        static bool once = false;
        if (once) {
            return;
        }
        if (is_case("x_tl_main_orphan_cs") && std::strcmp(name, "main") == 0) {
            once = true;
            say("main's thread_local dtor enters a critical section an ended thread holds");
            EnterCriticalSection(&g_orphan_cs);
            say("entered (should not print)");
        }
        if (is_case("x_tl_dtor_exit") && std::strcmp(name, "joined") == 0) {
            once = true;
            say("thread_local dtor calls exit(42)");
            std::exit(42);
        }
        if (is_case("x_tl_dtor_main_exit") && std::strcmp(name, "main") == 0) {
            once = true;
            say("main's thread_local dtor calls exit(47)");
            std::exit(47);
        }
    }
};
static thread_local TlObj t_tl;

struct StaticObj {
    ~StaticObj() {
        if (!g_trace) {
            return;
        }
        say("static dtor");
        if (is_case("x_exit_in_sdtor")) {
            say("static dtor calls exit(18)");
            std::exit(18);
        }
        if (is_case("x__exit_in_sdtor")) {
            say("static dtor calls _exit(20)");
            _exit(20);
        }
        if (is_case("x_av_sdtor")) {
            say("static dtor faults");
            *static_cast<volatile int*>(nullptr) = 3;
        }
    }
} g_static_obj;

static void atexit_h() {
    say("atexit handler");
    if (is_case("x_exit_in_atexit")) {
        say("atexit handler calls exit(17)");
        std::exit(17);
    }
    if (is_case("x_exitprocess_in_atexit")) {
        say("atexit handler calls ExitProcess(19)");
        ExitProcess(19);
    }
    if (is_case("x_quick_exit_in_atexit")) {
        say("atexit handler calls quick_exit(24)");
        std::quick_exit(24);
    }
    if (is_case("x_av_atexit")) {
        say("atexit handler faults");
        *static_cast<volatile int*>(nullptr) = 4;
    }
    if (is_case("x_tls_thdetach_nested")) {
        say("atexit handler calls _exit(40)");
        _exit(40);
    }
}
static void at_quick_exit_h() { say("at_quick_exit handler"); }

// Common set-up of every traced case: a thread_local and an FLS value on main, the handler tables, and
// one joined worker that ends normally (thread_local dtor, FLS callback, thread detach).
static void trace_setup() {
    t_tl.name = "main";
    g_fls = FlsAlloc(fls_cb);
    FlsSetValue(g_fls, const_cast<char*>("main"));
    std::atexit(atexit_h);
    std::at_quick_exit(at_quick_exit_h);
    HANDLE h = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        t_tl.name = "joined";
        FlsSetValue(g_fls, const_cast<char*>("joined"));
        say("joined worker runs");
        return 0;
    }, nullptr, 0, nullptr);
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    say("joined worker ended");
}

static DWORD WINAPI worker_ends_process(LPVOID p) {
    t_tl.name = "worker";
    FlsSetValue(g_fls, const_cast<char*>("worker"));
    const int how = static_cast<int>(reinterpret_cast<INT_PTR>(p));
    sayf("worker ends the process (how %d)", how);
    switch (how) {
        case 0: std::exit(51);
        case 1: std::quick_exit(52);
        case 2: _exit(53);
        case 3: ExitProcess(54);
        default: break;
    }
    return 0;
}

// ---- faults -------------------------------------------------------------------------------------------------
struct PureBase {
    PureBase() { call(); }
    virtual ~PureBase() = default;
    void call() { f(); }
    virtual void f() = 0;
};
struct PureDerived : PureBase {
    void f() override {}
};

#pragma warning(push)
#pragma warning(disable : 4717)
static int recurse(volatile char* p, int d) {
    volatile char buf[4096];
    buf[0] = static_cast<char>(d);
    if (p != nullptr) {
        buf[1] = p[0];
    }
    return recurse(buf, d + 1) + buf[2];
}
#pragma warning(pop)

static volatile size_t g_gs_len = 64;
static char g_gs_src[128];
__declspec(noinline) static void gs_victim() {
    char buf[16];
    std::memcpy(buf, g_gs_src, g_gs_len);
    sayf("gs victim copied %zu bytes (%c)", static_cast<size_t>(g_gs_len), buf[0]);
}

// ---- helpers ------------------------------------------------------------------------------------------------
template <typename F>
static HANDLE start(F f) {
    auto* heap_f = new F(std::move(f));
    return CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        auto* g = static_cast<F*>(p);
        (*g)();
        delete g;
        return 0;
    }, heap_f, 0, nullptr);
}

static void main_exits(int code) {
    Sleep(150);
    sayf("main calls exit(%d)", code);
    std::exit(code);
}

// Pass 3, ruling item 3 (blk_cv_cs flaked on msvc-asan): the blk_* cases no longer give the worker a fixed
// Sleep(150). The worker announces itself (blk_ready) right after its last line of output and right before its
// blocking call; main waits for that announcement, then until the worker's cycle count stops moving (it is parked
// in the wait; bounded at 2 s, a waiter that polls in slices still lets main go on), and only then exits.
static HANDLE g_blk_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
static HANDLE g_stage_a = CreateEventW(nullptr, TRUE, FALSE, nullptr);
static HANDLE g_blk_thread = nullptr;
// A real handle of the calling thread (OpenThread and GetThreadId are not offered to private-runtime guests).
static HANDLE self_handle(DWORD access) {
    HANDLE h = nullptr;
    return DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, access, FALSE, 0) ? h : nullptr;
}
static void blk_ready() {
    g_blk_thread = self_handle(THREAD_QUERY_LIMITED_INFORMATION);
    SetEvent(g_blk_ready);
}
static void main_exits_when_blocked(int code) {
    if (WaitForSingleObject(g_blk_ready, 20000) != WAIT_OBJECT_0) {
        say("handshake: the worker did not announce itself within 20 s");
    } else if (HANDLE t = g_blk_thread) {
        // QueryThreadCycleTime through GetProcAddress (a static import is rejected by the guest-process policy, which
        // would fail the load of every case); without it, the thread's CPU times (coarser, longer samples).
        using CycleFn = BOOL(WINAPI*)(HANDLE, PULONG64);
        static const auto cycles = reinterpret_cast<CycleFn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "QueryThreadCycleTime"));
        const auto sample = [t]() -> ULONG64 {
            ULONG64 v = 0;
            if (cycles != nullptr && cycles(t, &v)) return v;
            FILETIME c{}, e{}, k{}, u{};
            if (GetThreadTimes(t, &c, &e, &k, &u)) {
                return (static_cast<ULONG64>(k.dwHighDateTime) << 32 | k.dwLowDateTime) +
                       (static_cast<ULONG64>(u.dwHighDateTime) << 32 | u.dwLowDateTime);
            }
            return 0;
        };
        const DWORD step = cycles != nullptr ? 5 : 20;
        ULONG64 last = sample();
        int stable = 0;
        for (DWORD waited = 0; waited < 2000 && stable < 3; waited += step) {
            Sleep(step);
            const ULONG64 now = sample();
            stable = now == last ? stable + 1 : 0;
            last = now;
        }
        CloseHandle(t);
    }
    sayf("main calls exit(%d)", code);
    std::exit(code);
}

static CRITICAL_SECTION g_cs;
static SRWLOCK g_srw = SRWLOCK_INIT;
static CONDITION_VARIABLE g_cv = CONDITION_VARIABLE_INIT;
static std::mutex g_mutex;
static std::shared_mutex g_shmutex;
static std::condition_variable g_stdcv;
static std::once_flag g_once;

struct SlowStatic {
    SlowStatic() {
        say("worker A constructs a function-local static and blocks");
        SetEvent(g_stage_a);
        Sleep(INFINITE);
    }
    int v = 1;
};
static SlowStatic& slow_static() {
    static SlowStatic s;
    return s;
}

using HeapCreateFn = HANDLE(WINAPI*)(DWORD, SIZE_T, SIZE_T);
using GetProcessHeapsFn = DWORD(WINAPI*)(DWORD, PHANDLE);

static FARPROC k32(const char* name) {
    return GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name);
}

static void WINAPI tsl_noop(PVOID) {}
static void ipp_handler(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {}
static void sig_handler(int) {}
static void se_trans(unsigned, EXCEPTION_POINTERS*) {}
static void term_handler() { std::abort(); }
static BOOL WINAPI ctrl_handler(DWORD) { return FALSE; }

static void heapalloc_generate_exceptions() {
    __try {
        void* h = HeapAlloc(GetProcessHeap(), HEAP_GENERATE_EXCEPTIONS, static_cast<size_t>(1) << 50);
        sayf("HeapAlloc(HEAP_GENERATE_EXCEPTIONS, 2^50)=%s", h ? "non-null" : "null");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        sayf("HeapAlloc(HEAP_GENERATE_EXCEPTIONS, 2^50) raised 0x%08lX", GetExceptionCode());
    }
}

// ---- cases ----------------------------------------------------------------------------------------------------
static int run_case(int argc, char** argv) {
    const std::string m = g_case;

    // ======== exit routes (traced) ========
    if (g_trace) {
        trace_setup();
    }
    if (m == "x_ret") { say("main returns 31"); return 31; }
    if (m == "x_exit") { say("main calls exit(32)"); std::exit(32); }
    if (m == "x_quick_exit") { say("main calls quick_exit(33)"); std::quick_exit(33); }
    if (m == "x__exit") { say("main calls _exit(34)"); _exit(34); }
    if (m == "x__Exit") { say("main calls _Exit(35)"); _Exit(35); }
    if (m == "x_exitprocess") { say("main calls ExitProcess(36)"); ExitProcess(36); }
    if (m == "x_exit_worker" || m == "x_quick_exit_worker" || m == "x__exit_worker" || m == "x_exitprocess_worker") {
        const INT_PTR how = m == "x_exit_worker" ? 0 : m == "x_quick_exit_worker" ? 1 : m == "x__exit_worker" ? 2 : 3;
        HANDLE h = CreateThread(nullptr, 0, worker_ends_process, reinterpret_cast<LPVOID>(how), 0, nullptr);
        WaitForSingleObject(h, INFINITE);
        say("main after the worker ended the process (should not print)");
        return 99;
    }
    if (m == "x_exit_in_atexit" || m == "x_exitprocess_in_atexit" || m == "x_quick_exit_in_atexit" || m == "x_av_atexit") {
        say("main calls exit(1)");
        std::exit(1);
    }
    if (m == "x_exit_in_sdtor" || m == "x__exit_in_sdtor" || m == "x_av_sdtor") { say("main returns 2"); return 2; }
    if (m == "x_tls_exitprocess" || m == "x_tls_exit") { say("main runs (should not print)"); return 98; }
    if (m == "x_tls_thread_exitprocess") {
        HANDLE h = CreateThread(nullptr, 0, [](LPVOID) -> DWORD { say("worker body (should not print)"); return 0; }, nullptr, 0, nullptr);
        WaitForSingleObject(h, INFINITE);
        say("main after join (should not print)");
        return 97;
    }
    if (m == "x_fp_detach") { say("main returns 0"); return 0; }
    // Pass 3: V3B-14 edges. The joined worker of trace_setup already ended the process in these.
    if (m == "x_tls_thdetach_exit" || m == "x_tls_thdetach_terminate" || m == "x_tls_thdetach_abort" ||
        m == "x_tls_thdetach_av" || m == "x_tls_thdetach_nested" || m == "x_tl_dtor_exit" || m == "x_fls_exit") {
        say("main runs (should not print)");
        return 88;
    }
    if (m == "x_tl_dtor_main_exit") { say("main returns 4"); return 4; }
    if (m == "x_pdetach_orphan_cs" || m == "x_tl_main_orphan_cs") {
        InitializeCriticalSection(&g_orphan_cs);
        HANDLE h = CreateThread(nullptr, 0, [](LPVOID) -> DWORD { EnterCriticalSection(&g_orphan_cs); say("worker entered and returns"); return 0; }, nullptr, 0, nullptr);
        WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
        say("main returns 48");
        return 48;
    }
    if (m == "x_tls_main_exitthread") {
        // Main ends with ExitThread while a worker still runs; main's DLL_THREAD_DETACH calls ExitProcess(41).
        // The worker must be running first: otherwise main may be the last thread and ExitThread ends the process.
        static HANDLE running = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD { SetEvent(running); Sleep(3000); say("worker returns (should not print)"); return 0; }, nullptr, 0, nullptr));
        WaitForSingleObject(running, INFINITE);
        say("main calls ExitThread(5)");
        ExitThread(5);
    }
    if (m == "x_thdetach_cancelled") {
        // A worker blocked in a wait when main exits: natively it is killed without DLL_THREAD_DETACH (its TLS
        // callback would call ExitProcess(46)) and without its thread_local destructor.
        HANDLE never = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        CloseHandle(start([never] {
            t_cancel_mark = true;
            t_tl.name = "cancelled";
            say("worker blocks in WaitForSingleObject");
            blk_ready();
            WaitForSingleObject(never, INFINITE);
        }));
        main_exits_when_blocked(45);
    }
    if (m == "x_abort") { say("main calls abort"); std::abort(); }
    if (m == "x_terminate") { say("main calls std::terminate"); std::terminate(); }
    if (m == "x_throw_main") { say("main throws"); throw std::runtime_error("uncaught"); }
    if (m == "x_throw_worker") {
        std::thread t([] { say("worker throws"); throw std::runtime_error("uncaught on worker"); });
        t.join();
        say("main after join (should not print)");
        return 96;
    }
    if (m == "x_purecall") { say("pure virtual call"); PureDerived d; return 95; }
    if (m == "x_ipp_default") {
        say("strcpy_s overflow with the default invalid-parameter handler");
        char b[4];
        strcpy_s(b, sizeof b, argv[0]);
        return 94;
    }
    if (m == "x_gs_overrun") {
        std::memset(g_gs_src, 'A', sizeof g_gs_src);
        say("stack buffer overrun");
        gs_victim();
        return 93;
    }
    if (m == "x_av_main") { say("main faults"); *static_cast<volatile int*>(nullptr) = 5; return 92; }
    if (m == "x_av_fls_worker" || m == "x_av_tl_worker") {
        HANDLE h = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
            t_tl.name = "worker";
            FlsSetValue(g_fls, const_cast<char*>("worker"));
            say("worker returns");
            return 0;
        }, nullptr, 0, nullptr);
        WaitForSingleObject(h, INFINITE);
        say("main after join (should not print)");
        return 91;
    }
    if (m == "x_av_fls_main" || m == "x_av_tl_main") { say("main returns 3"); return 3; }
    if (m == "x_stackoverflow_main") { say("main recurses"); return recurse(nullptr, 0); }
    if (m == "x_stackoverflow_worker") {
        HANDLE h = CreateThread(nullptr, 0, [](LPVOID) -> DWORD { say("worker recurses"); return static_cast<DWORD>(recurse(nullptr, 0)); }, nullptr, 0, nullptr);
        WaitForSingleObject(h, INFINITE);
        say("main after join (should not print)");
        return 90;
    }
    if (m == "x_sigabrt_exit") {
        signal(SIGABRT, [](int) { say("SIGABRT handler calls exit(25)"); std::exit(25); });
        say("main calls abort");
        std::abort();
    }

    // ======== lifecycle ========
    if (m == "churn") {
        const int n = argc > 2 ? std::atoi(argv[2]) : 2000;
        std::atomic<int> ran{0};
        for (int i = 0; i < n; ++i) {
            std::thread([&ran] { ran.fetch_add(1); }).join();
        }
        sayf("churn: %d threads ran", ran.load());
        return 0;
    }
    if (m == "churn_parallel") {
        std::atomic<int> ran{0};
        for (int round = 0; round < 50; ++round) {
            std::vector<std::thread> v;
            for (int i = 0; i < 40; ++i) v.emplace_back([&ran] { ran.fetch_add(1); });
            for (auto& t : v) t.join();
        }
        sayf("churn_parallel: %d threads ran", ran.load());
        return 0;
    }
    if (m == "churn_exit") {
        // Threads keep starting and ending while main exits.
        std::thread([] {
            for (;;) {
                std::thread([] { Sleep(1); }).detach();
                Sleep(0);
            }
        }).detach();
        main_exits(43);
    }

    // ======== workers blocked in a lock when the guest exits ========
    if (m == "blk_cs") {
        InitializeCriticalSection(&g_cs);
        EnterCriticalSection(&g_cs);
        CloseHandle(start([] { say("worker blocks in EnterCriticalSection"); blk_ready(); EnterCriticalSection(&g_cs); say("worker got it (should not print)"); }));
        main_exits_when_blocked(61);
    }
    if (m == "blk_srw_x" || m == "blk_srw_s") {
        AcquireSRWLockExclusive(&g_srw);
        const bool shared = m == "blk_srw_s";
        CloseHandle(start([shared] {
            say("worker blocks in AcquireSRWLock");
            blk_ready();
            if (shared) AcquireSRWLockShared(&g_srw); else AcquireSRWLockExclusive(&g_srw);
            say("worker got it (should not print)");
        }));
        main_exits_when_blocked(62);
    }
    if (m == "blk_cv_srw") {
        CloseHandle(start([] {
            AcquireSRWLockExclusive(&g_srw);
            say("worker sleeps on a condition variable (SRW)");
            blk_ready();
            SleepConditionVariableSRW(&g_cv, &g_srw, INFINITE, 0);
            say("worker woke (should not print)");
        }));
        main_exits_when_blocked(63);
    }
    if (m == "blk_cv_cs") {
        InitializeCriticalSection(&g_cs);
        CloseHandle(start([] {
            EnterCriticalSection(&g_cs);
            say("worker sleeps on a condition variable (CS)");
            blk_ready();
            SleepConditionVariableCS(&g_cv, &g_cs, INFINITE);
            say("worker woke (should not print)");
        }));
        main_exits_when_blocked(64);
    }
    if (m == "blk_mutex") {
        g_mutex.lock();
        CloseHandle(start([] { say("worker blocks in std::mutex::lock"); blk_ready(); g_mutex.lock(); say("worker got it (should not print)"); }));
        main_exits_when_blocked(65);
    }
    if (m == "blk_shmutex") {
        g_shmutex.lock();
        CloseHandle(start([] { say("worker blocks in std::shared_mutex::lock_shared"); blk_ready(); g_shmutex.lock_shared(); say("worker got it (should not print)"); }));
        main_exits_when_blocked(66);
    }
    if (m == "blk_stdcv") {
        CloseHandle(start([] {
            std::unique_lock lk(g_mutex);
            say("worker waits on std::condition_variable");
            blk_ready();
            g_stdcv.wait(lk);
            say("worker woke (should not print)");
        }));
        main_exits_when_blocked(67);
    }
    if (m == "blk_callonce") {
        CloseHandle(start([] { std::call_once(g_once, [] { say("worker A inside call_once blocks"); SetEvent(g_stage_a); Sleep(INFINITE); }); }));
        WaitForSingleObject(g_stage_a, INFINITE);
        CloseHandle(start([] { say("worker B blocks in call_once"); blk_ready(); std::call_once(g_once, [] { say("B ran (should not print)"); }); say("B returned (should not print)"); }));
        main_exits_when_blocked(68);
    }
    if (m == "ctrl_exit") {
        // Control for ctrl_strand: the same handler, nothing stranded.
        SetConsoleCtrlHandler([](DWORD) -> BOOL { say("guest ctrl handler ran"); return TRUE; }, TRUE);
        main_exits(83);
    }
    if (m == "ctrl_strand") {
        // A console control handler, then one worker that never reaches a cancellation point (a pure compute loop)
        // and exit(82). Pass 1 stranded the worker in call_once; call_once waiters became cancellation points
        // (V3B-6 fix), so a compute loop is the only reliable way left to strand a thread and force quarantine.
        SetConsoleCtrlHandler([](DWORD) -> BOOL { say("guest ctrl handler ran"); return TRUE; }, TRUE);
        CloseHandle(start([] {
            say("worker spins without a cancellation point");
            volatile unsigned long long x = 0;
            for (;;) x = x + 1;
        }));
        Sleep(50);
        main_exits(82);
    }
    if (m == "blk_future") {
        auto* p = new std::promise<int>();
        std::future<int>* f = new std::future<int>(p->get_future());
        CloseHandle(start([f] { say("worker blocks in std::future::get"); blk_ready(); (void)f->get(); say("worker got a value (should not print)"); }));
        main_exits_when_blocked(69);
    }
    if (m == "blk_lockfile") {
        _lock_file(stdout);
        CloseHandle(start([] { say("worker blocks on the stdout stream lock"); blk_ready(); std::fputs("worker wrote (should not print)\n", stdout); }));
        main_exits_when_blocked(70);
    }
    if (m == "blk_locale") {
        _lock_locales();
        CloseHandle(start([] { say("worker blocks on the locale lock"); blk_ready(); setlocale(LC_ALL, "C"); say("worker set the locale (should not print)"); }));
        main_exits_when_blocked(71);
    }
    if (m == "blk_magic_static") {
        CloseHandle(start([] { (void)slow_static(); }));
        WaitForSingleObject(g_stage_a, INFINITE);
        CloseHandle(start([] { say("worker B waits for the static"); blk_ready(); (void)slow_static().v; say("B returned (should not print)"); }));
        main_exits_when_blocked(72);
    }
    if (m == "blk_join") {
        HANDLE inner = start([] { Sleep(INFINITE); });
        CloseHandle(start([inner] { say("worker blocks joining a sleeping thread"); blk_ready(); WaitForSingleObject(inner, INFINITE); }));
        main_exits_when_blocked(73);
    }
    // A worker holds a runtime lock and is blocked (cancellable) when the process ends.
    if (m == "held_lockfile_exit" || m == "held_lockfile_exitprocess" || m == "held_lockfile_ret" ||
        m == "held_locale_exit" || m == "held_locale_exitprocess" || m == "held_mutex_exitprocess") {
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        const bool lockfile = m.rfind("held_lockfile", 0) == 0;
        const bool locale = m.rfind("held_locale", 0) == 0;
        CloseHandle(start([ready, lockfile, locale] {
            if (lockfile) {
                _lock_file(stdout);
                std::fputs("buffered by the worker under the stream lock\n", stdout);
            } else if (locale) {
                _lock_locales();
            } else {
                g_mutex.lock();
            }
            say("worker holds the lock and sleeps");
            SetEvent(ready);
            Sleep(INFINITE);
        }));
        WaitForSingleObject(ready, INFINITE);
        if (m.find("exitprocess") != std::string::npos) { say("main calls ExitProcess(74)"); ExitProcess(74); }
        if (m.find("_exit") != std::string::npos && m.find("exitprocess") == std::string::npos) { say("main calls exit(75)"); std::exit(75); }
        say("main returns 76");
        return 76;
    }
    // A worker blocked reading standard input (it holds the stdin stream lock) when main exits.
    if (m == "held_stdin_exit") {
        CloseHandle(start([] {
            say("worker reads stdin");
            blk_ready();
            const int ch = std::fgetc(stdin);
            sayf("worker read %d (should not print)", ch);
        }));
        main_exits_when_blocked(81);
    }
    // Workers that take uncontended locks in a loop (a lock acquisition in every iteration).
    if (m == "loop_cs_worker") {
        CloseHandle(start([] {
            CRITICAL_SECTION cs;
            InitializeCriticalSection(&cs);
            for (volatile unsigned long long n = 0;; n = n + 1) { EnterCriticalSection(&cs); LeaveCriticalSection(&cs); }
        }));
        main_exits(77);
    }
    if (m == "loop_mutex_worker") {
        CloseHandle(start([] {
            std::mutex mx;
            for (volatile unsigned long long n = 0;; n = n + 1) { std::lock_guard g(mx); }
        }));
        main_exits(78);
    }
    if (m == "loop_yield_worker") {
        CloseHandle(start([] { for (;;) std::this_thread::yield(); }));
        main_exits(79);
    }
    if (m == "loop_printf_worker") {
        CloseHandle(start([] { for (;;) { std::fprintf(stderr, "%s", ""); } }));
        main_exits(80);
    }
    // Lost wake-up: the waiter's wait must survive a notify that arrives while the waiter reacquires the lock.
    if (m == "lostwake_stdcv" || m == "lostwake_srw") {
        static bool pred = false;
        const bool raw = m == "lostwake_srw";
        HANDLE waiter = start([raw] {
            if (raw) {
                AcquireSRWLockExclusive(&g_srw);
                while (!pred) SleepConditionVariableSRW(&g_cv, &g_srw, INFINITE, 0);
                ReleaseSRWLockExclusive(&g_srw);
            } else {
                std::unique_lock lk(g_mutex);
                g_stdcv.wait(lk, [] { return pred; });
            }
        });
        HANDLE notifier = start([raw] {
            Sleep(80);
            if (raw) {
                AcquireSRWLockExclusive(&g_srw);
                Sleep(60);  // holds the lock across the waiter's 100 ms point
                pred = true;
                WakeConditionVariable(&g_cv);
                ReleaseSRWLockExclusive(&g_srw);
            } else {
                std::lock_guard g(g_mutex);
                Sleep(60);
                pred = true;
                g_stdcv.notify_one();
            }
        });
        const DWORD w = WaitForSingleObject(waiter, 3000);
        sayf("waiter %s", w == WAIT_OBJECT_0 ? "woke and saw the predicate" : "STILL WAITING after 3 s (lost wake-up)");
        WaitForSingleObject(notifier, INFINITE);
        std::exit(w == WAIT_OBJECT_0 ? 0 : 1);
    }
    if (m == "lock_semantics") {
        InitializeCriticalSection(&g_cs);
        EnterCriticalSection(&g_cs);
        EnterCriticalSection(&g_cs);
        sayf("recursive enter ok, TryEnter same thread=%d", TryEnterCriticalSection(&g_cs));
        HANDLE h = start([] { sayf("TryEnter other thread while held=%d", TryEnterCriticalSection(&g_cs)); });
        WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
        LeaveCriticalSection(&g_cs);
        LeaveCriticalSection(&g_cs);
        LeaveCriticalSection(&g_cs);
        h = start([] {
            const BOOL t = TryEnterCriticalSection(&g_cs);
            sayf("TryEnter other thread after release=%d", t);
            if (t) LeaveCriticalSection(&g_cs);
        });
        WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
        std::recursive_mutex rm;
        rm.lock();
        sayf("recursive_mutex try_lock same thread=%d", rm.try_lock() ? 1 : 0);
        h = start([&rm] { sayf("recursive_mutex try_lock other thread=%d", rm.try_lock() ? 1 : 0); });
        WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
        rm.unlock();
        rm.unlock();
        std::timed_mutex tm;
        tm.lock();
        h = start([&tm] {
            const ULONGLONG t0 = GetTickCount64();
            const bool got = tm.try_lock_for(std::chrono::milliseconds(150));
            sayf("timed_mutex try_lock_for(150ms) while held=%d elapsed>=140:%d", got ? 1 : 0, (GetTickCount64() - t0) >= 140 ? 1 : 0);
        });
        WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
        tm.unlock();
        AcquireSRWLockExclusive(&g_srw);
        sayf("TryAcquireSRWLockExclusive while held by self=%d", TryAcquireSRWLockExclusive(&g_srw));
        const ULONGLONG t0 = GetTickCount64();
        const BOOL r = SleepConditionVariableSRW(&g_cv, &g_srw, 250, 0);
        const DWORD e = GetLastError();
        const ULONGLONG el = GetTickCount64() - t0;
        sayf("SleepConditionVariableSRW(250ms)=%d err=%lu elapsed>=240:%d <1000:%d", r, e, el >= 240 ? 1 : 0, el < 1000 ? 1 : 0);
        ReleaseSRWLockExclusive(&g_srw);
        std::unique_lock lk(g_mutex);
        const auto st = g_stdcv.wait_for(lk, std::chrono::milliseconds(120));
        sayf("condition_variable::wait_for(120ms) timeout=%d", st == std::cv_status::timeout ? 1 : 0);
        return 0;
    }

    // ======== heap ========
    if (m == "hf_malloc") {
        void* p = std::malloc(16);
        sayf("HeapFree(GetProcessHeap(), malloc block)=%d", HeapFree(GetProcessHeap(), 0, p));
        return 0;
    }
    if (m == "free_aligned") {
        void* p = _aligned_malloc(64, 64);
        say("free(_aligned_malloc block)");
        std::free(p);
        say("returned");
        return 0;
    }
    if (m == "msize_interior") {
        char* p = static_cast<char*>(std::malloc(64));
        say("_msize(interior)");
        sayf("%zu", _msize(p + 16));
        return 0;
    }
    if (m == "heapsize_stack") {
        char buf[32] = {};
        say("HeapSize(GetProcessHeap(), stack)");
        sayf("%zd", static_cast<SSIZE_T>(HeapSize(GetProcessHeap(), 0, buf)));
        return 0;
    }
    if (m == "heapfree_stack") {
        char buf[32] = {};
        say("HeapFree(GetProcessHeap(), stack)");
        const BOOL r = HeapFree(GetProcessHeap(), 0, buf);
        sayf("returned %d err=%lu", r, r ? 0ul : GetLastError());
        return 0;
    }
    if (m == "realloc_freed") {
        void* p = std::malloc(32);
        std::free(p);
        say("realloc(freed block)");
        void* q = std::realloc(p, 64);
        sayf("returned %s", q ? "non-null" : "null");
        return 0;
    }
    if (m == "huge") {
        errno = 0;
        void* a = std::malloc(static_cast<size_t>(1) << 50);
        sayf("malloc(2^50)=%s errno=%d", a ? "non-null" : "null", errno);
        SetLastError(0);
        void* b = HeapAlloc(GetProcessHeap(), 0, static_cast<size_t>(1) << 50);
        sayf("HeapAlloc(2^50)=%s lasterr=%lu", b ? "non-null" : "null", GetLastError());
        void* c = std::calloc(static_cast<size_t>(1) << 40, static_cast<size_t>(1) << 40);
        sayf("calloc overflow=%s errno=%d", c ? "non-null" : "null", errno);
        void* d = std::malloc(100);
        void* e = std::realloc(d, static_cast<size_t>(1) << 50);
        sayf("realloc(2^50)=%s old block still valid msize=%zu", e ? "non-null" : "null", _msize(d));
        std::free(d);
        try {
            char* f = new char[static_cast<size_t>(1) << 50];
            sayf("new[2^50] returned %p", static_cast<void*>(f));
        } catch (const std::bad_alloc&) {
            say("new[2^50] threw bad_alloc");
        }
        char* g = new (std::nothrow) char[static_cast<size_t>(1) << 50];
        sayf("new(nothrow)[2^50]=%s", g ? "non-null" : "null");
        heapalloc_generate_exceptions();
        return 0;
    }
    if (m == "heap_apis") {
        const char* names[] = {"HeapCreate", "HeapDestroy", "GetProcessHeaps", "HeapLock", "HeapUnlock", "HeapSetInformation", "HeapSummary"};
        for (const char* n : names) sayf("GetProcAddress(%s)=%s", n, k32(n) ? "found" : "null");
        if (auto gph = reinterpret_cast<GetProcessHeapsFn>(k32("GetProcessHeaps")); gph != nullptr) {
            HANDLE hs[64] = {};
            const DWORD n = gph(64, hs);
            bool has_own = false;
            for (DWORD i = 0; i < n && i < 64; ++i) has_own = has_own || hs[i] == GetProcessHeap();
            sayf("GetProcessHeaps count>0:%d includes GetProcessHeap():%d", n > 0 ? 1 : 0, has_own ? 1 : 0);
        }
        if (auto hc = reinterpret_cast<HeapCreateFn>(k32("HeapCreate")); hc != nullptr) {
            HANDLE h = hc(0, 0, 0);
            void* p = h ? HeapAlloc(h, 0, 100) : nullptr;
            sayf("HeapCreate=%s HeapAlloc on it=%s", h ? "ok" : "null", p ? "ok" : "null");
        }
        PROCESS_HEAP_ENTRY e{};
        int entries = 0;
        while (HeapWalk(GetProcessHeap(), &e) && entries < 100000) ++entries;
        sayf("HeapWalk(GetProcessHeap()) entries>0:%d", entries > 0 ? 1 : 0);
        ULONG hci = 0;
        sayf("HeapQueryInformation(compat)=%d", HeapQueryInformation(GetProcessHeap(), HeapCompatibilityInformation, &hci, sizeof hci, nullptr));
        return 0;
    }
    if (m == "leak50") {
        char* p = static_cast<char*>(std::malloc(50u << 20));
        if (p != nullptr) {
            for (size_t i = 0; i < (50u << 20); i += 4096) p[i] = 1;
        }
        std::vector<void*> smalls;
        for (int i = 0; i < 20000; ++i) smalls.push_back(std::malloc(48));
        auto* leaked = new std::vector<void*>(std::move(smalls));
        (void)leaked;
        say(p ? "leaked 50 MiB" : "malloc failed");
        return 0;
    }
    // Halves of leak50, to attribute per-cycle growth: only the 50 MiB block, or only the 20000 small blocks.
    if (m == "leak_big") {
        char* p = static_cast<char*>(std::malloc(50u << 20));
        if (p != nullptr) {
            for (size_t i = 0; i < (50u << 20); i += 4096) p[i] = 1;
        }
        say(p ? "leaked 50 MiB" : "malloc failed");
        return 0;
    }
    if (m == "leak_small") {
        std::vector<void*> smalls;
        for (int i = 0; i < 20000; ++i) smalls.push_back(std::malloc(48));
        auto* leaked = new std::vector<void*>(std::move(smalls));
        (void)leaked;
        say("leaked 20000 small blocks");
        return 0;
    }
    // Pass 3, ruling item 1 (V3B-16): the same 20000 small blocks, freed again. The control for leak_small: the
    // destroyed guest heap leaves a residue under ASan whether or not its blocks were freed (measured, x6 probe).
    if (m == "churn_small") {
        std::vector<void*> smalls;
        for (int i = 0; i < 20000; ++i) smalls.push_back(std::malloc(48));
        for (void* p : smalls) std::free(p);
        say("allocated and freed 20000 small blocks");
        return 0;
    }
    if (m == "realloc_stress") {
        std::atomic<int> bad{0};
        std::vector<std::thread> v;
        for (int t = 0; t < 8; ++t) {
            v.emplace_back([&bad, t] {
                std::vector<char*> blocks(64, nullptr);
                unsigned x = 12345u + static_cast<unsigned>(t);
                for (int i = 0; i < 30000; ++i) {
                    x = x * 1103515245u + 12345u;
                    char*& b = blocks[x % 64];
                    const size_t n = 1 + (x >> 8) % 3000;
                    char* q = static_cast<char*>(std::realloc(b, n));
                    if (q == nullptr) { bad.fetch_add(1); continue; }
                    q[0] = static_cast<char>(n);
                    q[n - 1] = 1;
                    b = q;
                    if ((x & 7u) == 0u) { std::free(b); b = nullptr; }
                }
                for (char* b : blocks) std::free(b);
            });
        }
        for (auto& th : v) th.join();
        sayf("realloc_stress bad=%d", bad.load());
        return 0;
    }

    // ======== state left behind / state seen ========
    if (m == "set_state") {
        setlocale(LC_ALL, "de-DE");
        std::locale::global(std::locale("de-DE"));
        std::setvbuf(stdout, nullptr, _IOFBF, 1 << 16);
        _set_invalid_parameter_handler(ipp_handler);
        signal(SIGINT, sig_handler);
        signal(SIGTERM, sig_handler);
        _set_se_translator(se_trans);
        std::set_terminate(term_handler);
        _putenv("V3B_LEAK=1");
        SetCurrentDirectoryW(L"..");
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
        SetConsoleCtrlHandler(ctrl_handler, TRUE);
        for (int i = 0; i < 16; ++i) FlsSetValue(FlsAlloc(tsl_noop), reinterpret_cast<PVOID>(1));
        std::srand(12345);
        errno = 77;
        unsigned cw = 0;
        _controlfp_s(&cw, _RC_DOWN | _PC_24, _MCW_RC | _MCW_PC);
        _mm_setcsr((_mm_getcsr() & ~0x6000u) | 0x4000u | 0x8040u);
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
        _set_error_mode(_OUT_TO_MSGBOX);
        std::printf("state set, printf %.2f\n", 1.5);
        return 0;
    }
    if (m == "probe_state") {
        const char* l = setlocale(LC_ALL, nullptr);
        std::printf("setlocale=%s\n", l ? l : "(null)");
        std::printf("locale().name=%s\n", std::locale().name().c_str());
        std::printf("printf %.2f\n", 1.5);
        std::printf("rand=%d\n", std::rand());
        std::printf("errno=%d\n", errno);
        char* v = nullptr;
        size_t vl = 0;
        _dupenv_s(&v, &vl, "V3B_LEAK");
        std::printf("V3B_LEAK=%s\n", v ? v : "(unset)");
        std::free(v);
        std::printf("invalid_parameter_handler set=%d\n", _get_invalid_parameter_handler() != nullptr ? 1 : 0);
        const auto prev = signal(SIGINT, SIG_DFL);
        std::printf("SIGINT handler default=%d\n", prev == SIG_DFL ? 1 : 0);
        std::printf("terminate handler null=%d\n", std::get_terminate() == nullptr ? 1 : 0);
        unsigned cw = 0;
        _controlfp_s(&cw, 0, 0);
        std::printf("controlfp=0x%08X mxcsr=0x%08X\n", cw, _mm_getcsr());
        std::printf("abort_behavior=%u error_mode=%d\n", _set_abort_behavior(0, 0), _set_error_mode(_REPORT_ERRMODE));
        std::printf("SetErrorMode prev=0x%X\n", SetErrorMode(0));
        const DWORD idx = FlsAlloc(nullptr);
        std::printf("FlsAlloc index<64:%d\n", idx < 64 ? 1 : 0);
        std::printf("probe_state done\n");
        return 0;
    }
    if (m == "stdout_order") {
        std::printf("guest line 1 (buffered)\n");
        std::printf("guest line 2 (buffered)\n");
        return 0;
    }
    if (m == "freopen_fail") {
        FILE* f = std::freopen("no_such_dir\\out.txt", "w", stdout);
        std::fprintf(stderr, "freopen into a missing directory -> %s errno=%d\n", f ? "non-null" : "null", errno);
        std::printf("printf to the stream freopen failed on\n");
        std::fprintf(stderr, "after printf\n");
        return 0;
    }

    if (m == "ok") { say("ok"); return 0; }
    if (m == "timeout") { say("main sleeps forever"); Sleep(INFINITE); return 0; }
    sayf("unknown case '%s'", m.c_str());
    return 100;
}

// ======== second verification pass (p2_ cases) ========

static volatile LONG g_p2_stop = 0;

static void busy_ms(ULONGLONG ms) {
    const ULONGLONG end = GetTickCount64() + ms;
    volatile unsigned long long x = 0;
    while (GetTickCount64() < end) x = x + 1;
}

static void spin_forever() {
    volatile unsigned long long x = 0;
    for (;;) x = x + 1;
}

// Condition variables shared by p2_cvq_* (first guest leaves waiters queued) and p2_cv_wakeall (second guest).
static CONDITION_VARIABLE g_cvq[4] = {CONDITION_VARIABLE_INIT, CONDITION_VARIABLE_INIT, CONDITION_VARIABLE_INIT,
                                      CONDITION_VARIABLE_INIT};
static SRWLOCK g_cvq_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_cv_many[4096];

static void cvq_start_waiters() {
    for (int i = 0; i < 4; ++i) {
        CloseHandle(start([i] {
            AcquireSRWLockExclusive(&g_cvq_lock);
            for (;;) SleepConditionVariableSRW(&g_cvq[i], &g_cvq_lock, i % 2 == 0 ? INFINITE : 10000, 0);
        }));
    }
    Sleep(100);
    say("four waiters queued (two untimed, two timed)");
}

// Thread-pool functions through GetProcAddress: a static import of one the guest-process policy rejects would
// fail the load of every case of this EXE. p2_tp_avail reports which ones an EXE can reach.
struct TpApi {
    decltype(&::TrySubmitThreadpoolCallback) submit_cb = nullptr;
    decltype(&::CreateThreadpoolWork) create_work = nullptr;
    decltype(&::SubmitThreadpoolWork) submit_work = nullptr;
    decltype(&::WaitForThreadpoolWorkCallbacks) wait_work = nullptr;
    decltype(&::CloseThreadpoolWork) close_work = nullptr;
    decltype(&::CreateThreadpoolTimer) create_timer = nullptr;
    decltype(&::SetThreadpoolTimer) set_timer = nullptr;
    decltype(&::CreateThreadpoolWait) create_wait = nullptr;
    decltype(&::SetThreadpoolWait) set_wait = nullptr;
};
static FARPROC k32p(const char* n) { return GetProcAddress(GetModuleHandleW(L"kernel32.dll"), n); }
static const TpApi& tp() {
    static const TpApi a = [] {
        TpApi t;
        t.submit_cb = reinterpret_cast<decltype(t.submit_cb)>(k32p("TrySubmitThreadpoolCallback"));
        t.create_work = reinterpret_cast<decltype(t.create_work)>(k32p("CreateThreadpoolWork"));
        t.submit_work = reinterpret_cast<decltype(t.submit_work)>(k32p("SubmitThreadpoolWork"));
        t.wait_work = reinterpret_cast<decltype(t.wait_work)>(k32p("WaitForThreadpoolWorkCallbacks"));
        t.close_work = reinterpret_cast<decltype(t.close_work)>(k32p("CloseThreadpoolWork"));
        t.create_timer = reinterpret_cast<decltype(t.create_timer)>(k32p("CreateThreadpoolTimer"));
        t.set_timer = reinterpret_cast<decltype(t.set_timer)>(k32p("SetThreadpoolTimer"));
        t.create_wait = reinterpret_cast<decltype(t.create_wait)>(k32p("CreateThreadpoolWait"));
        t.set_wait = reinterpret_cast<decltype(t.set_wait)>(k32p("SetThreadpoolWait"));
        return t;
    }();
    return a;
}
// TrySubmitThreadpoolCallback equivalent through a work object (the same in both runs).
static BOOL tp_submit(PTP_SIMPLE_CALLBACK f, PVOID ctx, PTP_CALLBACK_ENVIRON) {
    struct Thunk {
        PTP_SIMPLE_CALLBACK f;
        PVOID ctx;
    };
    auto* th = new Thunk{f, ctx};
    PTP_WORK w = tp().create_work([](PTP_CALLBACK_INSTANCE i, PVOID p, PTP_WORK) {
        auto* t = static_cast<Thunk*>(p);
        const Thunk copy = *t;
        delete t;
        copy.f(i, copy.ctx);
    }, th, nullptr);
    if (w == nullptr) {
        delete th;
        return FALSE;
    }
    tp().submit_work(w);
    tp().close_work(w);
    return TRUE;
}

static bool tp_ok() {
    const TpApi& t = tp();
    if (t.create_work && t.submit_work && t.wait_work && t.close_work && t.create_timer && t.set_timer &&
        t.create_wait && t.set_wait) {
        return true;
    }
    say("thread-pool functions not reachable from the EXE");
    return false;
}

static thread_local int t_p2_items = 0;
static std::atomic<int> g_tp_count{0};
static HANDLE g_tp_event = nullptr;

static LRESULT CALLBACK p2_wndproc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_USER + 77) {
        say("guest wndproc ran");
        return 0x77;
    }
    using DefFn = LRESULT(WINAPI*)(HWND, UINT, WPARAM, LPARAM);
    static DefFn def = reinterpret_cast<DefFn>(GetProcAddress(LoadLibraryW(L"user32.dll"), "DefWindowProcW"));
    return def != nullptr ? def(h, msg, w, l) : 0;
}

static bool p2_create_window() {
    HMODULE u = LoadLibraryW(L"user32.dll");
    if (u == nullptr) {
        sayf("user32.dll not loadable (error %lu)", GetLastError());
        return false;
    }
    using RegFn = ATOM(WINAPI*)(const WNDCLASSW*);
    using CreFn = HWND(WINAPI*)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
    auto reg = reinterpret_cast<RegFn>(GetProcAddress(u, "RegisterClassW"));
    auto cre = reinterpret_cast<CreFn>(GetProcAddress(u, "CreateWindowExW"));
    if (reg == nullptr || cre == nullptr) {
        say("RegisterClassW/CreateWindowExW not available");
        return false;
    }
    WNDCLASSW wc{};
    wc.lpfnWndProc = p2_wndproc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"V3bP2Window";
    reg(&wc);
    HWND h = cre(0, L"V3bP2Window", L"v3b", WS_OVERLAPPED, 0, 0, 10, 10, nullptr, nullptr, wc.hInstance, nullptr);
    sayf("window created: %d", h != nullptr ? 1 : 0);
    return h != nullptr;
}

static int run_p2(const std::string& m) {
    // ---- condition variables (V3B-1 re-test) ----
    if (m == "p2_cv_storm") {
        // 8 untimed and 8 timed consumers on one std::condition_variable, 4000 notify_one, then notify_all.
        static std::mutex mx;
        static std::condition_variable cv;
        static int tokens = 0, consumed = 0;
        static bool done = false;
        std::vector<std::thread> ts;
        for (int k = 0; k < 16; ++k) {
            ts.emplace_back([k] {
                std::unique_lock lk(mx);
                for (;;) {
                    if (k < 8) {
                        cv.wait(lk, [] { return tokens > 0 || done; });
                    } else {
                        while (!(tokens > 0 || done)) cv.wait_for(lk, std::chrono::milliseconds(5));
                    }
                    if (tokens > 0) {
                        --tokens;
                        ++consumed;
                    } else if (done) {
                        return;
                    }
                }
            });
        }
        for (int i = 0; i < 4000; ++i) {
            {
                std::lock_guard g(mx);
                ++tokens;
            }
            cv.notify_one();
            if (i % 64 == 0) std::this_thread::yield();
        }
        const ULONGLONG end = GetTickCount64() + 10000;
        for (;;) {
            {
                std::lock_guard g(mx);
                if (consumed == 4000 || GetTickCount64() > end) break;
            }
            Sleep(1);
        }
        {
            std::lock_guard g(mx);
            done = true;
        }
        cv.notify_all();
        for (auto& t : ts) t.join();
        sayf("consumed=%d tokens_left=%d all 16 consumers joined", consumed, tokens);
        return 0;
    }
    if (m == "p2_cv_shards") {
        // 192 condition variables (more than the shard count, so addresses share shards), one waiter each,
        // woken one by one in reverse order; each must wake exactly for its own variable.
        static CONDITION_VARIABLE cvs[192];
        static SRWLOCK l = SRWLOCK_INIT;
        static volatile LONG flag[192];
        static volatile LONG wrong[192];
        HANDLE hs[192];
        for (int i = 0; i < 192; ++i) {
            InitializeConditionVariable(&cvs[i]);
            hs[i] = start([i] {
                AcquireSRWLockExclusive(&l);
                while (!flag[i]) {
                    if (SleepConditionVariableSRW(&cvs[i], &l, INFINITE, 0) && !flag[i]) InterlockedIncrement(&wrong[i]);
                }
                ReleaseSRWLockExclusive(&l);
            });
        }
        Sleep(400);
        for (int i = 191; i >= 0; --i) {
            AcquireSRWLockExclusive(&l);
            flag[i] = 1;
            ReleaseSRWLockExclusive(&l);
            WakeConditionVariable(&cvs[i]);
        }
        int ended = 0, wrong_total = 0;
        for (int i = 0; i < 192; ++i) {
            if (WaitForSingleObject(hs[i], 10000) == WAIT_OBJECT_0) ++ended;
            wrong_total += wrong[i];
            CloseHandle(hs[i]);
        }
        sayf("ended=%d of 192, wrong-variable wakes=%s", ended, wrong_total == 0 ? "none" : "SOME");
        return 0;
    }
    if (m == "p2_cv_timed") {
        std::mutex mx;
        std::condition_variable cv;
        std::unique_lock lk(mx);
        ULONGLONG t0 = GetTickCount64();
        const bool st = cv.wait_for(lk, std::chrono::milliseconds(200)) == std::cv_status::timeout;
        ULONGLONG e = GetTickCount64() - t0;
        sayf("wait_for 200ms: timeout=%d in_window=%d", st ? 1 : 0, e >= 180 && e <= 900 ? 1 : 0);
        t0 = GetTickCount64();
        const bool st2 = cv.wait_until(lk, std::chrono::steady_clock::now() + std::chrono::milliseconds(150)) == std::cv_status::timeout;
        e = GetTickCount64() - t0;
        sayf("wait_until +150ms: timeout=%d in_window=%d", st2 ? 1 : 0, e >= 130 && e <= 900 ? 1 : 0);
        lk.unlock();
        SRWLOCK l = SRWLOCK_INIT;
        CONDITION_VARIABLE c = CONDITION_VARIABLE_INIT;
        AcquireSRWLockExclusive(&l);
        SetLastError(0);
        const BOOL r0 = SleepConditionVariableSRW(&c, &l, 0, 0);
        sayf("SleepConditionVariableSRW(0 ms): ret=%d error=%lu", r0, GetLastError());
        ReleaseSRWLockExclusive(&l);
        CRITICAL_SECTION cs;
        InitializeCriticalSection(&cs);
        EnterCriticalSection(&cs);
        SetLastError(0);
        const BOOL r1 = SleepConditionVariableCS(&c, &cs, 50);
        sayf("SleepConditionVariableCS(50 ms): ret=%d error=%lu", r1, GetLastError());
        LeaveCriticalSection(&cs);
        // condition_variable_any with std::shared_mutex
        std::shared_mutex sm;
        std::condition_variable_any cva;
        bool ready = false;
        std::thread n([&] {
            Sleep(50);
            std::unique_lock g(sm);
            ready = true;
            cva.notify_one();
        });
        {
            std::unique_lock g(sm);
            const bool ok = cva.wait_for(g, std::chrono::seconds(5), [&] { return ready; });
            sayf("condition_variable_any + shared_mutex: woke=%d", ok ? 1 : 0);
        }
        n.join();
        // shared-mode SRW waiters and mixed timed/untimed waiters on one variable, woken by WakeAll
        static SRWLOCK sl = SRWLOCK_INIT;
        static CONDITION_VARIABLE sc = CONDITION_VARIABLE_INIT;
        static volatile LONG go = 0, woke_true = 0, woke_any = 0;
        HANDLE hs[10];
        for (int i = 0; i < 10; ++i) {
            hs[i] = start([i] {
                if (i < 4) {
                    AcquireSRWLockShared(&sl);
                    while (!go) {
                        if (SleepConditionVariableSRW(&sc, &sl, INFINITE, CONDITION_VARIABLE_LOCKMODE_SHARED)) InterlockedIncrement(&woke_true);
                    }
                    ReleaseSRWLockShared(&sl);
                } else {
                    AcquireSRWLockExclusive(&sl);
                    while (!go) {
                        if (SleepConditionVariableSRW(&sc, &sl, i % 2 == 0 ? INFINITE : 5000, 0)) InterlockedIncrement(&woke_true);
                    }
                    ReleaseSRWLockExclusive(&sl);
                }
                InterlockedIncrement(&woke_any);
            });
        }
        Sleep(200);
        t0 = GetTickCount64();
        AcquireSRWLockExclusive(&sl);
        go = 1;
        ReleaseSRWLockExclusive(&sl);
        WakeAllConditionVariable(&sc);
        int ended = 0;
        for (HANDLE h : hs) {
            if (WaitForSingleObject(h, 3000) == WAIT_OBJECT_0) ++ended;
            CloseHandle(h);
        }
        e = GetTickCount64() - t0;
        sayf("WakeAll on 4 shared + 6 mixed exclusive waiters: ended=%d woke_any=%ld fast=%d", ended, woke_any, e < 1000 ? 1 : 0);
        return 0;
    }
    if (m == "p2_cvq_exit") {
        cvq_start_waiters();
        main_exits(88);
    }
    if (m == "p2_cvq_fault") {
        cvq_start_waiters();
        say("main faults with waiters queued");
        *static_cast<volatile int*>(nullptr) = 7;
        return 89;
    }
    if (m == "p2_cvq_timeout") {
        cvq_start_waiters();
        say("main waits on a condition variable nobody wakes (host timeout)");
        AcquireSRWLockExclusive(&g_cvq_lock);
        for (;;) SleepConditionVariableSRW(&g_cvq[1], &g_cvq_lock, INFINITE, 0);
    }
    if (m == "p2_cv_wakeall") {
        // Wakes the variables an earlier guest left waiters on, and 4096 more (every shard), then a normal wait.
        for (auto& c : g_cvq) WakeAllConditionVariable(&c);
        for (auto& c : g_cv_many) WakeAllConditionVariable(&c);
        for (auto& c : g_cvq) WakeConditionVariable(&c);
        static volatile LONG f = 0;
        HANDLE h = start([] {
            AcquireSRWLockExclusive(&g_cvq_lock);
            while (!f) SleepConditionVariableSRW(&g_cvq[0], &g_cvq_lock, INFINITE, 0);
            ReleaseSRWLockExclusive(&g_cvq_lock);
        });
        Sleep(50);
        AcquireSRWLockExclusive(&g_cvq_lock);
        f = 1;
        ReleaseSRWLockExclusive(&g_cvq_lock);
        WakeAllConditionVariable(&g_cvq[0]);
        sayf("wakeall guest: waiter %s", WaitForSingleObject(h, 3000) == WAIT_OBJECT_0 ? "woke" : "STUCK");
        return 0;
    }

    // ---- the exit owner (V3B-2 re-test) ----
    if (m == "p2_late_release_150" || m == "p2_late_release_600") {
        // A living worker holds the stdout lock in a stretch of compute without calls that are cancellation
        // points, and releases it later; main exits meanwhile.
        const ULONGLONG ms = m == "p2_late_release_150" ? 150 : 600;
        static volatile LONG held = 0;
        CloseHandle(start([ms] {
            _lock_file(stdout);
            held = 1;
            busy_ms(ms);
            _unlock_file(stdout);
            std::printf("worker printed after releasing the lock\n");
            std::fflush(stdout);
            Sleep(INFINITE);
        }));
        while (!held) Sleep(1);
        std::printf("main buffered line\n");  // blocks natively until the worker releases (stdout locked)
        say("main calls exit");
        std::exit(ms == 150 ? 90 : 91);
    }
    if (m == "p2_owner_cv_atexit") {
        // The exit owner waits (atexit) on a condition variable that a living worker signals 100 ms later.
        static std::mutex mx;
        static std::condition_variable cv;
        static bool ready = false;
        std::atexit([] {
            say("atexit waits for the worker");
            std::unique_lock lk(mx);
            const bool ok = cv.wait_for(lk, std::chrono::seconds(5), [] { return ready; });
            sayf("atexit: worker signalled=%d", ok ? 1 : 0);
        });
        CloseHandle(start([] {
            Sleep(250);
            {
                std::lock_guard g(mx);
                ready = true;
            }
            cv.notify_all();
            Sleep(INFINITE);
        }));
        say("main calls exit(92)");
        std::exit(92);
    }
    if (m == "p2_owner_once_atexit") {
        // The exit owner (atexit) enters call_once while a living worker is inside it for 200 ms more.
        static std::once_flag of;
        static volatile LONG in = 0;
        CloseHandle(start([] {
            std::call_once(of, [] {
                in = 1;
                Sleep(300);
                say("worker finished the call_once function");
            });
            Sleep(INFINITE);
        }));
        while (!in) Sleep(1);
        std::atexit([] {
            say("atexit enters call_once");
            std::call_once(of, [] { say("atexit ran the function (should not print)"); });
            say("atexit returned from call_once");
        });
        say("main calls exit(93)");
        std::exit(93);
    }
    if (m == "p2_heap_lock_orphan") {
        // A worker holds the stdout lock and loops in malloc/free (heap entries are cancellation points);
        // main has buffered output and exits.
        static volatile LONG held = 0;
        CloseHandle(start([] {
            _lock_file(stdout);
            held = 1;
            for (;;) {
                void* p = std::malloc(64);
                std::free(p);
            }
        }));
        while (!held) Sleep(1);
        say("main calls exit(94) while a worker holds stdout and loops in malloc/free");
        std::exit(94);
    }
    if (m == "p2_fls_orphan") {
        // main's FLS callback (run at its exit) takes a std::mutex a worker holds while looping in malloc/free.
        static std::mutex mx;
        static volatile LONG held = 0;
        DWORD idx = FlsAlloc([](PVOID) {
            say("main FLS callback takes the mutex");
            mx.lock();
            say("main FLS callback got the mutex (should not print)");
        });
        FlsSetValue(idx, reinterpret_cast<void*>(1));
        CloseHandle(start([] {
            mx.lock();
            held = 1;
            for (;;) {
                void* p = std::malloc(64);
                std::free(p);
            }
        }));
        while (!held) Sleep(1);
        say("main calls exit(95)");
        std::exit(95);
    }
    if (m == "p2_suspended_exit") {
        HANDLE w = start([] { for (;;) Sleep(1); });
        Sleep(50);
        const DWORD prev = SuspendThread(w);
        sayf("SuspendThread -> %lu; main calls exit(96)", prev);
        std::exit(96);
    }

    // ---- thread pool (T4-1) ----
    if (m == "p2_tp_avail") {
        const TpApi& t = tp();
        sayf("TrySubmitThreadpoolCallback=%d CreateThreadpoolWork=%d SubmitThreadpoolWork=%d WaitForThreadpoolWorkCallbacks=%d CloseThreadpoolWork=%d CreateThreadpoolTimer=%d SetThreadpoolTimer=%d CreateThreadpoolWait=%d SetThreadpoolWait=%d",
             t.submit_cb != nullptr, t.create_work != nullptr, t.submit_work != nullptr, t.wait_work != nullptr, t.close_work != nullptr,
             t.create_timer != nullptr, t.set_timer != nullptr, t.create_wait != nullptr, t.set_wait != nullptr);
        return 0;
    }
    if (m.rfind("p2_tp_", 0) == 0 && !tp_ok()) {
        return 0;
    }
    if (m == "p2_tp_cap") {
        // 600 work items that each block until main releases them: past the 500-thread default maximum.
        g_tp_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        int submitted = 0;
        for (int i = 0; i < 600; ++i) {
            if (tp_submit([](PTP_CALLBACK_INSTANCE, PVOID) {
                    WaitForSingleObject(g_tp_event, 60000);
                    g_tp_count.fetch_add(1);
                }, nullptr, nullptr)) {
                ++submitted;
            }
        }
        Sleep(500);
        SetEvent(g_tp_event);
        const ULONGLONG end = GetTickCount64() + 60000;
        while (g_tp_count.load() < submitted && GetTickCount64() < end) Sleep(10);
        sayf("submitted=%d completed=%d", submitted, g_tp_count.load());
        return 0;
    }
    if (m == "p2_tp_nested") {
        // Each of 40 items submits a child item and waits for it (nested blocking tasks).
        static std::atomic<int> children{0};
        g_tp_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        for (int i = 0; i < 40; ++i) {
            tp_submit([](PTP_CALLBACK_INSTANCE, PVOID) {
                HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                tp_submit([](PTP_CALLBACK_INSTANCE, PVOID d) {
                    children.fetch_add(1);
                    SetEvent(static_cast<HANDLE>(d));
                }, done, nullptr);
                WaitForSingleObject(done, 30000);
                CloseHandle(done);
                g_tp_count.fetch_add(1);
            }, nullptr, nullptr);
        }
        const ULONGLONG end = GetTickCount64() + 30000;
        while (g_tp_count.load() < 40 && GetTickCount64() < end) Sleep(5);
        sayf("parents=%d children=%d", g_tp_count.load(), children.load());
        return 0;
    }
    if (m == "p2_tp_tls") {
        // 200 sequential items; per worker thread the thread_local item counter must count up by one.
        static std::atomic<int> bad{0};
        static DWORD tid_seen[4096];
        static int tl_seen[4096];
        for (int i = 0; i < 200; ++i) {
            PTP_WORK w = tp().create_work([](PTP_CALLBACK_INSTANCE, PVOID p, PTP_WORK) {
                const int i = static_cast<int>(reinterpret_cast<intptr_t>(p));
                tid_seen[i] = GetCurrentThreadId();
                tl_seen[i] = t_p2_items++;
            }, reinterpret_cast<PVOID>(static_cast<intptr_t>(i)), nullptr);
            tp().submit_work(w);
            tp().wait_work(w, FALSE);
            tp().close_work(w);
        }
        for (int i = 0; i < 200; ++i) {
            int expect = 0;
            for (int j = 0; j < i; ++j) if (tid_seen[j] == tid_seen[i]) ++expect;
            if (tl_seen[i] != expect) bad.fetch_add(1);
        }
        sayf("thread_local across items on one worker consistent=%d", bad.load() == 0 ? 1 : 0);
        return 0;
    }
    if (m == "p2_tp_exit") {
        tp_submit([](PTP_CALLBACK_INSTANCE, PVOID) {
            say("pool callback calls exit(97)");
            std::exit(97);
        }, nullptr, nullptr);
        Sleep(INFINITE);
    }
    if (m == "p2_tp_av") {
        tp_submit([](PTP_CALLBACK_INSTANCE, PVOID) {
            say("pool callback faults");
            *static_cast<volatile int*>(nullptr) = 9;
        }, nullptr, nullptr);
        Sleep(INFINITE);
    }
    if (m == "p2_tp_exitthread") {
        static volatile LONG first = 0, second = 0;
        tp_submit([](PTP_CALLBACK_INSTANCE, PVOID) {
            first = 1;
            ExitThread(0);
        }, nullptr, nullptr);
        for (int i = 0; i < 300 && !first; ++i) Sleep(10);
        Sleep(100);
        tp_submit([](PTP_CALLBACK_INSTANCE, PVOID) { second = 1; }, nullptr, nullptr);
        for (int i = 0; i < 300 && !second; ++i) Sleep(10);
        sayf("callback that called ExitThread ran=%ld, next callback ran=%ld", first, second);
        return 0;
    }
    if (m == "p2_tp_timer_exit") {
        static std::atomic<int> ticks{0};
        PTP_TIMER t = tp().create_timer([](PTP_CALLBACK_INSTANCE, PVOID, PTP_TIMER) { ticks.fetch_add(1); busy_ms(2); },
                                            nullptr, nullptr);
        FILETIME due{};
        ULARGE_INTEGER u{};
        u.QuadPart = static_cast<ULONGLONG>(-(10LL * 10000));
        due.dwLowDateTime = u.LowPart;
        due.dwHighDateTime = u.HighPart;
        tp().set_timer(t, &due, 5, 0);
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        PTP_WAIT wt = tp().create_wait([](PTP_CALLBACK_INSTANCE, PVOID, PTP_WAIT, TP_WAIT_RESULT) { say("wait fired (should not print)"); },
                                           nullptr, nullptr);
        tp().set_wait(wt, ev, nullptr);
        Sleep(200);
        sayf("timer ticked: %d; main calls exit(98) with a timer and a wait active", ticks.load() > 5 ? 1 : 0);
        std::exit(98);
    }
    if (m == "p2_tp_simple") {
        g_tp_count = 0;
        for (int i = 0; i < 10; ++i) {
            tp_submit([](PTP_CALLBACK_INSTANCE, PVOID) { g_tp_count.fetch_add(1); }, nullptr, nullptr);
        }
        for (int i = 0; i < 300 && g_tp_count.load() < 10; ++i) Sleep(10);
        sayf("tp simple %d", g_tp_count.load());
        return 0;
    }

    // ---- quarantine: host-to-guest entry paths (V3B-5 re-test) ----
    if (m == "p2_ctrl_late") {
        // A stranded worker (pure compute) registers a console control handler 1.5 s after the guest ended.
        CloseHandle(start([] {
            busy_ms(1500);
            SetConsoleCtrlHandler([](DWORD) -> BOOL { say("late guest ctrl handler ran"); return TRUE; }, TRUE);
            spin_forever();
        }));
        main_exits(99);
    }
    if (m == "p2_win_exit" || m == "p2_win_strand") {
        p2_create_window();
        if (m == "p2_win_strand") {
            CloseHandle(start([] { spin_forever(); }));
        }
        main_exits(m == "p2_win_exit" ? 101 : 102);
    }
    return -1;
}

// ======== pass 3 ========================================================================================
// Lock objects placed in a 64 KiB pool so that several of them share one shard of the private runtime's waiter
// table (shard = ((address >> 3) ^ (address >> 12)) % 64, read from src/abi/core/private_sync.cpp). Natively the
// placement means nothing; the cases print only what is the same natively.
alignas(4096) static unsigned char g_p3_pool[64 * 1024];
static void* p3_same_shard(int i) {
    static void* picked[16] = {};
    static int n = -1;
    if (n < 0) {
        int count[64] = {};
        for (std::size_t off = 0; off < sizeof g_p3_pool; off += 64) {
            const auto v = reinterpret_cast<std::uintptr_t>(g_p3_pool + off);
            ++count[((v >> 3) ^ (v >> 12)) % 64];
        }
        int best = 0;
        for (int b = 1; b < 64; ++b) if (count[b] > count[best]) best = b;
        n = 0;
        for (std::size_t off = 0; off < sizeof g_p3_pool && n < 16; off += 64) {
            const auto v = reinterpret_cast<std::uintptr_t>(g_p3_pool + off);
            if (static_cast<int>(((v >> 3) ^ (v >> 12)) % 64) == best) picked[n++] = g_p3_pool + off;
        }
    }
    return i < n ? picked[i] : nullptr;
}
static CRITICAL_SECTION* p3_cs(int i) { return static_cast<CRITICAL_SECTION*>(p3_same_shard(i)); }
static SRWLOCK* p3_srw(int i) { return static_cast<SRWLOCK*>(p3_same_shard(i)); }

static double p3_ms_since(LARGE_INTEGER t0) {
    LARGE_INTEGER f{}, t{};
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}
static LARGE_INTEGER p3_now() {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t;
}

// Locks shared by p3_waiters_* (the first guest leaves waiters registered on them) and p3_waiters_reuse (the
// second guest of the same EXE uses the same storage).
static CRITICAL_SECTION g_p3_wcs[8];
static SRWLOCK g_p3_wsrw[8];

static int run_p3(const std::string& m) {
    // ---- lock table: storm on one shard (CS recursive, TryEnter, SRW exclusive, shared and mixed) ----
    if (m == "p3_lock_storm") {
        CRITICAL_SECTION* cs0 = p3_cs(0);
        CRITICAL_SECTION* cs1 = p3_cs(1);
        SRWLOCK* s0 = p3_srw(2);
        SRWLOCK* s1 = p3_srw(3);
        SRWLOCK* s2 = p3_srw(4);
        InitializeCriticalSection(cs0);
        InitializeCriticalSection(cs1);
        InitializeSRWLock(s0);
        InitializeSRWLock(s1);
        InitializeSRWLock(s2);
        static long long c[5] = {};
        static volatile LONG writer = 0;
        static std::atomic<int> violations{0};
        constexpr int kThreads = 16;
        constexpr int kIters = 12000;
        std::vector<std::thread> v;
        for (int t = 0; t < kThreads; ++t) {
            v.emplace_back([=] {
                for (int i = 0; i < kIters; ++i) {
                    switch ((i + t) % 6) {
                        case 0:
                            EnterCriticalSection(cs0);
                            EnterCriticalSection(cs0);
                            ++c[0];
                            LeaveCriticalSection(cs0);
                            LeaveCriticalSection(cs0);
                            break;
                        case 1:
                            if (!TryEnterCriticalSection(cs1)) EnterCriticalSection(cs1);
                            ++c[1];
                            LeaveCriticalSection(cs1);
                            break;
                        case 2:
                            AcquireSRWLockExclusive(s0);
                            ++c[2];
                            ReleaseSRWLockExclusive(s0);
                            break;
                        case 3:
                            if (!TryAcquireSRWLockExclusive(s1)) AcquireSRWLockExclusive(s1);
                            ++c[3];
                            ReleaseSRWLockExclusive(s1);
                            break;
                        case 4:
                            if (!TryAcquireSRWLockShared(s2)) AcquireSRWLockShared(s2);
                            if (writer != 0) violations.fetch_add(1);
                            ReleaseSRWLockShared(s2);
                            break;
                        default:
                            AcquireSRWLockExclusive(s2);
                            writer = 1;
                            ++c[4];
                            YieldProcessor();
                            writer = 0;
                            ReleaseSRWLockExclusive(s2);
                            break;
                    }
                }
            });
        }
        for (auto& th : v) th.join();
        sayf("storm: cs_recursive=%lld cs_try=%lld srw_x=%lld srw_tryx=%lld srw_mixed_writes=%lld shared_saw_writer=%d",
             c[0], c[1], c[2], c[3], c[4], violations.load());
        return 0;
    }
    // ---- lock table: an SRW lock released by a thread other than the one that acquired it ----
    if (m == "p3_srw_cross") {
        SRWLOCK* s = p3_srw(0);
        InitializeSRWLock(s);
        int slow = 0, acquired = 0;
        for (int round = 0; round < 20; ++round) {
            AcquireSRWLockExclusive(s);
            static volatile LONG waiting;
            static LARGE_INTEGER released_at;
            static double latency;
            waiting = 0;
            HANDLE w = start([s] {
                waiting = 1;
                AcquireSRWLockExclusive(s);
                latency = p3_ms_since(released_at);
                ReleaseSRWLockExclusive(s);
            });
            while (!waiting) Sleep(0);
            Sleep(20);
            HANDLE r = start([s] {
                released_at = p3_now();
                ReleaseSRWLockExclusive(s);  // released by a third thread
            });
            if (WaitForSingleObject(w, 5000) == WAIT_OBJECT_0) ++acquired;
            WaitForSingleObject(r, 5000);
            CloseHandle(w);
            CloseHandle(r);
            if (latency > 60.0) ++slow;
        }
        sayf("cross-thread SRW releases: rounds=20 acquired=%d handoffs_over_60ms=%d", acquired, slow);
        return 0;
    }
    // ---- lock table: the last error across contended acquisitions and waking releases ----
    if (m == "p3_lasterr") {
        static CRITICAL_SECTION cs;
        static SRWLOCK s = SRWLOCK_INIT;
        InitializeCriticalSection(&cs);
        static volatile LONG phase = 0;
        static DWORD e_enter = 0, e_srw = 0;
        EnterCriticalSection(&cs);
        AcquireSRWLockExclusive(&s);
        HANDLE w1 = start([] {
            SetLastError(1111);
            phase = 1;
            EnterCriticalSection(&cs);
            e_enter = GetLastError();
            LeaveCriticalSection(&cs);
        });
        HANDLE w2 = start([] {
            SetLastError(2222);
            AcquireSRWLockExclusive(&s);
            e_srw = GetLastError();
            ReleaseSRWLockExclusive(&s);
        });
        while (!phase) Sleep(1);
        Sleep(200);  // both are in their contended wait
        SetLastError(3333);
        LeaveCriticalSection(&cs);  // wakes w1
        const DWORD e_leave = GetLastError();
        SetLastError(4444);
        ReleaseSRWLockExclusive(&s);  // wakes w2
        const DWORD e_release = GetLastError();
        WaitForSingleObject(w1, INFINITE);
        WaitForSingleObject(w2, INFINITE);
        EnterCriticalSection(&cs);
        static volatile DWORD e_try = 0;
        HANDLE w3 = start([] {
            SetLastError(5555);
            const BOOL got = TryEnterCriticalSection(&cs);
            e_try = got ? 1 : GetLastError();
        });
        WaitForSingleObject(w3, INFINITE);
        LeaveCriticalSection(&cs);
        sayf("last error: contended EnterCriticalSection keeps %lu, contended AcquireSRWLockExclusive keeps %lu, "
             "waking LeaveCriticalSection keeps %lu, waking ReleaseSRWLockExclusive keeps %lu, failed TryEnter keeps %lu",
             e_enter, e_srw, e_leave, e_release, static_cast<DWORD>(e_try));
        return 0;
    }
    // ---- lock table: waiters registered when the guest ends (exit, fault, host timeout) ----
    if (m == "p3_waiters_exit" || m == "p3_waiters_fault" || m == "p3_waiters_timeout") {
        for (int i = 0; i < 8; ++i) {
            InitializeCriticalSection(&g_p3_wcs[i]);
            InitializeSRWLock(&g_p3_wsrw[i]);
            EnterCriticalSection(&g_p3_wcs[i]);
            AcquireSRWLockExclusive(&g_p3_wsrw[i]);
        }
        static std::atomic<int> started{0};
        for (int t = 0; t < 48; ++t) {
            CloseHandle(start([t] {
                started.fetch_add(1);
                if (t % 3 == 0) EnterCriticalSection(&g_p3_wcs[t % 8]);
                else if (t % 3 == 1) AcquireSRWLockExclusive(&g_p3_wsrw[t % 8]);
                else AcquireSRWLockShared(&g_p3_wsrw[t % 8]);
                say("a waiter acquired (should not print)");
            }));
        }
        while (started.load() < 48) Sleep(1);
        Sleep(300);
        if (m == "p3_waiters_exit") { say("48 waiters registered; main calls exit(108)"); std::exit(108); }
        if (m == "p3_waiters_fault") { say("48 waiters registered; main faults"); *static_cast<volatile int*>(nullptr) = 7; }
        say("48 waiters registered; main sleeps until the host's timeout");
        Sleep(INFINITE);
    }
    if (m == "p3_waiters_reuse") {
        for (int i = 0; i < 8; ++i) {
            InitializeCriticalSection(&g_p3_wcs[i]);
            InitializeSRWLock(&g_p3_wsrw[i]);
        }
        static long long n_cs = 0, n_srw = 0;
        std::vector<std::thread> v;
        for (int t = 0; t < 12; ++t) {
            v.emplace_back([] {
                for (int i = 0; i < 3000; ++i) {
                    EnterCriticalSection(&g_p3_wcs[0]); ++n_cs; LeaveCriticalSection(&g_p3_wcs[0]);
                    AcquireSRWLockExclusive(&g_p3_wsrw[0]); ++n_srw; ReleaseSRWLockExclusive(&g_p3_wsrw[0]);
                }
            });
        }
        for (auto& th : v) th.join();
        sayf("reuse: cs=%lld srw=%lld", n_cs, n_srw);
        return 0;
    }
    // ---- lock table: re-initialising / deleting a lock that has waiters (undefined natively; nothing printed by
    // the waiters, only the guest's end is compared) ----
    if (m == "p3_reinit_waiters" || m == "p3_delete_waiters") {
        static CRITICAL_SECTION cs;
        static SRWLOCK s = SRWLOCK_INIT;
        InitializeCriticalSection(&cs);
        EnterCriticalSection(&cs);
        AcquireSRWLockExclusive(&s);
        for (int t = 0; t < 6; ++t) {
            CloseHandle(start([t] {
                if (t % 2 == 0) EnterCriticalSection(&cs); else AcquireSRWLockExclusive(&s);
                Sleep(INFINITE);
            }));
        }
        Sleep(200);
        if (m == "p3_reinit_waiters") {
            InitializeCriticalSection(&cs);
            InitializeSRWLock(&s);
            say("main re-initialised a critical section and an SRW lock that have waiters");
        } else {
            DeleteCriticalSection(&cs);
            say("main deleted a critical section that has waiters");
        }
        Sleep(200);
        say("main calls exit(109)");
        std::exit(109);
    }
    // ---- lock table: an unmapped lock address; an SRW lock released that nobody holds ----
    if (m == "p3_lock_unmapped") {
        say("EnterCriticalSection on an unmapped address");
        EnterCriticalSection(reinterpret_cast<CRITICAL_SECTION*>(static_cast<std::uintptr_t>(0x10)));
        say("returned (should not print)");
        return 1;
    }
    if (m == "p3_srw_unowned") {
        static SRWLOCK s = SRWLOCK_INIT;
        say("ReleaseSRWLockExclusive on a free SRW lock");
        ReleaseSRWLockExclusive(&s);
        say("returned (should not print)");
        return 1;
    }
    // ---- lock table: throughput, contended (elapsed time printed for the test; not compared with native) ----
    if (m == "p3_lock_bench") {
        static CRITICAL_SECTION cs;
        static SRWLOCK s = SRWLOCK_INIT;
        InitializeCriticalSection(&cs);
        static long long n_cs = 0, n_srw = 0;
        const LARGE_INTEGER t0 = p3_now();
        std::vector<std::thread> v;
        for (int t = 0; t < 4; ++t) {
            v.emplace_back([] {
                for (int i = 0; i < 250000; ++i) {
                    EnterCriticalSection(&cs); ++n_cs; LeaveCriticalSection(&cs);
                    AcquireSRWLockExclusive(&s); ++n_srw; ReleaseSRWLockExclusive(&s);
                }
            });
        }
        for (auto& th : v) th.join();
        sayf("bench n=%lld elapsed_ms=%.1f", n_cs + n_srw, p3_ms_since(t0));
        return 0;
    }
    // ---- lock table: a thread suspended while it releases a lock (V3B-18 reproducer) ----
    // W waits on L2 (held by main), so the shard of L1/L2/L3 has a registered waiter and every release of a lock of
    // that shard takes the shard's lock. A releases L1 in a loop; H suspends A, takes and releases L3 (free,
    // uncontended, unrelated to A), and resumes A. Natively an uncontended release never waits for anything, so H
    // never stalls. A watchdog in main resumes A when H made no progress for 1 s.
    if (m == "p3_shard_suspend") {
        CRITICAL_SECTION* l1 = p3_cs(0);
        CRITICAL_SECTION* l2 = p3_cs(1);
        CRITICAL_SECTION* l3 = p3_cs(2);
        InitializeCriticalSection(l1);
        InitializeCriticalSection(l2);
        InitializeCriticalSection(l3);
        EnterCriticalSection(l2);
        CloseHandle(start([l2] { EnterCriticalSection(l2); Sleep(INFINITE); }));
        Sleep(200);
        static volatile LONG stop = 0;
        HANDLE a = start([l1] {
            while (!stop) { EnterCriticalSection(l1); LeaveCriticalSection(l1); }
        });
        static volatile LONG progress = 0;
        static volatile LONG done = 0;
        HANDLE h = start([a, l3] {
            for (int i = 0; i < 3000 && !stop; ++i) {
                SuspendThread(a);
                EnterCriticalSection(l3);
                LeaveCriticalSection(l3);
                ResumeThread(a);
                InterlockedIncrement(&progress);
            }
            done = 1;
        });
        int stalls = 0;
        LONG last = -1;
        ULONGLONG last_change = GetTickCount64();
        const ULONGLONG give_up = GetTickCount64() + 30000;
        while (!done && GetTickCount64() < give_up) {
            Sleep(10);
            const LONG p = progress;
            if (p != last) { last = p; last_change = GetTickCount64(); continue; }
            if (GetTickCount64() - last_change > 1000) {
                ++stalls;
                stop = 1;  // one stall is enough: let H finish
                while (ResumeThread(a) > 1) {}
                last_change = GetTickCount64();
            }
        }
        stop = 1;
        WaitForSingleObject(h, 10000);
        while (ResumeThread(a) > 1) {}
        WaitForSingleObject(a, 10000);
        sayf("suspend/uncontended-release rounds: stalled=%s", stalls != 0 ? "yes" : "no");
        say("main calls exit(107)");
        std::exit(107);
    }

    // ---- suspend/resume (V3B-13 re-test) ----
    if (m == "p3_kb_suspend_exit" || m == "p3_wow64_suspend_exit") {
        HANDLE w = start([] { for (;;) Sleep(1); });
        Sleep(50);
        using SuspendFn = DWORD(WINAPI*)(HANDLE);
        const bool kb = m == "p3_kb_suspend_exit";
        const auto f = reinterpret_cast<SuspendFn>(
            GetProcAddress(GetModuleHandleW(kb ? L"kernelbase.dll" : L"kernel32.dll"), kb ? "SuspendThread" : "Wow64SuspendThread"));
        const DWORD prev = f != nullptr ? f(w) : static_cast<DWORD>(-2);
        sayf("%s -> %ld; main calls exit(103)", kb ? "kernelbase!SuspendThread" : "Wow64SuspendThread", static_cast<long>(prev));
        std::exit(103);
    }
    if (m == "p3_suspend_main_exit") {
        HANDLE mainh = self_handle(THREAD_SUSPEND_RESUME | THREAD_QUERY_LIMITED_INFORMATION);
        CloseHandle(start([mainh] {
            const DWORD prev = SuspendThread(mainh);
            sayf("worker suspended main (prev %lu) and calls exit(104)", prev);
            std::exit(104);
        }));
        for (;;) Sleep(1);
    }
    if (m == "p3_suspend_pool_exit") {
        if (!tp_ok()) return 0;
        static HANDLE volatile pool_thread = nullptr;
        tp_submit([](PTP_CALLBACK_INSTANCE, PVOID) {
            pool_thread = self_handle(THREAD_SUSPEND_RESUME | THREAD_QUERY_LIMITED_INFORMATION);
            for (;;) Sleep(1);
        }, nullptr, nullptr);
        while (pool_thread == nullptr) Sleep(1);
        HANDLE t = pool_thread;
        const DWORD prev = SuspendThread(t);
        sayf("main suspended a pool worker (prev %lu) and calls exit(105)", prev);
        std::exit(105);
    }
    if (m == "p3_suspend_race_exit") {
        HANDLE target = start([] { for (;;) Sleep(0); });
        for (int i = 0; i < 4; ++i) {
            CloseHandle(start([target] {
                for (;;) {
                    SuspendThread(target);
                    ResumeThread(target);
                }
            }));
        }
        Sleep(100);
        say("suspenders running; main calls exit(106)");
        std::exit(106);
    }
    // V3B-20 reproducer: a thread that calls FlsGetValue in a loop (the private FlsGetValue takes a runtime mutex)
    // is suspended and resumed 20000 times, the pattern of a sampling profiler. Natively this takes a fraction of a
    // second. p3_suspend_race_exit hits the same deadlock by chance (a thread suspended inside its
    // DLL_THREAD_ATTACH FlsSetValue).
    if (m == "p3_suspend_in_runtime_lock") {
        // The handle CreateThread returned (an issued thread handle: the private ResumeThread classifies it under
        // GuestRuntime::mutex; a duplicated handle is classified under another lock first).
        static DWORD idx = FlsAlloc(nullptr);
        static volatile LONG running = 0;
        HANDLE th = start([] {
            running = 1;
            for (unsigned i = 0;; ++i) {
                (void)FlsGetValue(idx);
                if ((i & 63u) == 0u) Sleep(0);
            }
        });
        while (!running) Sleep(1);
        for (int i = 0; i < 20000; ++i) {
            SuspendThread(th);
            ResumeThread(th);
        }
        say("20000 suspend/resume rounds done; main calls exit(110)");
        std::exit(110);
    }
    if (m == "p3_suspend_noquery") {
        static HANDLE volatile wh = nullptr;
        CloseHandle(start([] { wh = self_handle(THREAD_SUSPEND_RESUME); for (;;) Sleep(1); }));
        while (wh == nullptr) Sleep(1);
        HANDLE h = wh;
        SetLastError(0);
        const DWORD prev = SuspendThread(h);
        const DWORD err = GetLastError();
        if (prev != static_cast<DWORD>(-1)) ResumeThread(h);
        sayf("SuspendThread(handle without query access) -> %ld err %lu", static_cast<long>(prev), prev == static_cast<DWORD>(-1) ? err : 0ul);
        return 0;
    }
    return -1;
}

// Pass 3 (X4 false positive): an EXE that, like a crash reporter's self-test, probes PF_FASTFAIL_AVAILABLE, clears
// its top-level filter and hands UnhandledExceptionFilter a non-continuable STATUS_STACK_BUFFER_OVERRUN record whose
// address is the context's Rip in its own image - then goes on and exits 0. Natively UnhandledExceptionFilter
// returns (no debugger, no filter, SEM_NOGPFAULTERRORBOX) and the program continues.
__declspec(noinline) static int ff_mimic() {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    (void)IsProcessorFeaturePresent(PF_FASTFAIL_AVAILABLE);
    SetUnhandledExceptionFilter(nullptr);
    CONTEXT ctx{};
    RtlCaptureContext(&ctx);
    EXCEPTION_RECORD rec{};
    rec.ExceptionCode = STATUS_STACK_BUFFER_OVERRUN;
    rec.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
    rec.ExceptionAddress = reinterpret_cast<PVOID>(ctx.Rip);
    rec.NumberParameters = 1;
    rec.ExceptionInformation[0] = 2;
    EXCEPTION_POINTERS ep{&rec, &ctx};
    const LONG r = UnhandledExceptionFilter(&ep);
    sayf("UnhandledExceptionFilter returned %ld; the program goes on and returns 0", r);
    return 0;
}

int main(int argc, char** argv) {
    if (g_case[0] == 0) {
        parse_case();
        g_main_tid = GetCurrentThreadId();
    }
    if (std::strcmp(g_case, "x_ff_mimic") == 0) {
        return ff_mimic();
    }
    if (std::strcmp(g_case, "x_gs_dll") == 0) {
        // Pass 3 (X4 false negative): the /GS failure is in a guest DLL's own image (its statically linked
        // __report_gsfailure), not the EXE's.
        HMODULE dll = LoadLibraryW(L"m11_v3b_gsdll.dll");
        using Fn = void (*)(const char*, size_t);
        const auto f = dll != nullptr ? reinterpret_cast<Fn>(GetProcAddress(dll, "v3b_gs_overrun")) : nullptr;
        if (f == nullptr) { say("m11_v3b_gsdll.dll not loaded"); return 90; }
        say("stack buffer overrun in a DLL");
        static char src[128];
        std::memset(src, 'A', sizeof src);
        f(src, 64);
        say("returned (should not print)");
        return 89;
    }
    if (std::strncmp(g_case, "p3_", 3) == 0) {
        const int r = run_p3(g_case);
        if (r != -1) {
            return r;
        }
    }
    if (std::strncmp(g_case, "p2_", 3) == 0) {
        const int r = run_p2(g_case);
        if (r != -1) {
            return r;
        }
    }
    return run_case(argc, argv);
}
