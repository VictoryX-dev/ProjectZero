// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11 private-runtime regression guest (ADR-062, package R3): an ordinary MSVC /MD console
// program (no Project Zero headers). pz_m11_private_runtime_tests runs each mode natively and as a guest
// with a private runtime instance, and compares the two.
//
// Output: ordinary lines are written with printf + fflush (ordering is exact on a pipe). Code that
// runs in exit phases (thread_local destructors, the EXE's TLS callback, atexit handlers, static
// destructors) writes with WriteFile, so its lines never wait in a stdio buffer.
// Every thread has a name (thread_local): "main", or the one its creator gave it.
//
// Modes (argv[1]):
//   exit_route <route>  main touches its thread_local and registers an atexit and an at_quick_exit
//                       handler, then ends by <route>: return (main returns 9) | exit (10) |
//                       quick_exit (11) | _exit (12) | _Exit (13) | exitprocess (ExitProcess(14)) |
//                       exit_worker (main blocks; a worker calls exit(15))
//   cancel <how>        a worker that ends normally (joined), then three workers that touch their
//                       thread_local and block (Sleep / WaitForSingleObject / alertable SleepEx); then
//                       <how>: exit (a fourth worker calls exit(31)) | exitprocess (a fourth worker calls
//                       ExitProcess(32)) | return (main returns 33). The EXE's TLS callback records the
//                       threads that receive DLL_THREAD_DETACH; the list is printed after the join and
//                       from its DLL_PROCESS_DETACH.
//   reallocrace <threads> <iterations>
//                       threads realloc and free their own blocks of the CRT heap concurrently; prints
//                       REALLOC_RACE bad=<blocks whose contents changed>; exit code 0 when none did.
//   tlsorder <route>    three TLS callbacks of the EXE (one array, entries 0, 1, 2) print every
//                       notification they receive on the main thread and on one worker (created and
//                       joined by main): "tls<index> <reason> <main|worker>". Then main ends by
//                       <route>: return (main returns 0) | exit (exit(3)) | exitprocess (ExitProcess(4)).
//                       Only this mode prints from these callbacks (decided from the command line,
//                       since DLL_PROCESS_ATTACH runs before main).

#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace {

thread_local const char* t_name = nullptr;
const DWORD g_main_tid = GetCurrentThreadId();  // dynamic initializer: runs on the main thread

const char* who() {
    if (t_name != nullptr) {
        return t_name;
    }
    return GetCurrentThreadId() == g_main_tid ? "main" : "unnamed";
}

void say(const char* s) {
    std::printf("%s\n", s);
    std::fflush(stdout);
}

void raw(const char* a, const char* b) {
    char line[128];
    const int n = std::snprintf(line, sizeof(line), "%s %s\n", a, b);
    DWORD written = 0;
    (void)WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, static_cast<DWORD>(n), &written, nullptr);
}

struct TlObj {
    bool touched{false};
    ~TlObj() {
        if (touched) {
            raw("thread_local dtor", who());
        }
    }
};
thread_local TlObj t_obj;

void arm_thread(const char* name) {
    t_name = name;
    t_obj.touched = true;
}

bool g_report_static = false;  // the exit_route and cancel modes

struct StaticObj {
    ~StaticObj() {
        if (g_report_static) {
            raw("static dtor", "runs");
        }
    }
} g_static_obj;

// The EXE's TLS callback records the threads that receive DLL_THREAD_DETACH (by name) instead of
// printing them, so the output does not depend on its order relative to the runtime's own TLS
// callback (__dyn_tls_dtor, which runs the thread_local destructors).
bool g_report_tls = false;
SRWLOCK g_detached_lock = SRWLOCK_INIT;
char g_detached[512] = "";

const char* detached_names() {
    return g_detached[0] != '\0' ? g_detached : "none";
}

void NTAPI tls_cb(PVOID, DWORD reason, PVOID) {
    if (!g_report_tls) {
        return;
    }
    if (reason == DLL_THREAD_DETACH) {
        AcquireSRWLockExclusive(&g_detached_lock);
        if (g_detached[0] != '\0') {
            (void)strcat_s(g_detached, " ");
        }
        (void)strcat_s(g_detached, who());
        ReleaseSRWLockExclusive(&g_detached_lock);
    } else if (reason == DLL_PROCESS_DETACH) {
        char line[600];
        AcquireSRWLockExclusive(&g_detached_lock);
        (void)std::snprintf(line, sizeof(line), "on %s, thread detaches: %s", who(), detached_names());
        ReleaseSRWLockExclusive(&g_detached_lock);
        raw("tls process detach", line);
    }
}

void h_atexit() {
    raw("atexit handler", "runs");
}

void h_quick() {
    raw("at_quick_exit handler", "runs");
}

[[noreturn]] void block_forever() {
    HANDLE never = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    (void)WaitForSingleObject(never, INFINITE);
    say("main woke");
    std::abort();
}

int mode_exit_route(const char* route) {
    g_report_static = true;
    arm_thread("main");
    std::atexit(h_atexit);
    std::at_quick_exit(h_quick);
    if (std::strcmp(route, "return") == 0) {
        say("main returns 9");
        return 9;
    }
    if (std::strcmp(route, "exit") == 0) {
        say("calls exit(10)");
        std::exit(10);
    }
    if (std::strcmp(route, "quick_exit") == 0) {
        say("calls quick_exit(11)");
        std::quick_exit(11);
    }
    if (std::strcmp(route, "_exit") == 0) {
        say("calls _exit(12)");
        _exit(12);
    }
    if (std::strcmp(route, "_Exit") == 0) {
        say("calls _Exit(13)");
        _Exit(13);
    }
    if (std::strcmp(route, "exitprocess") == 0) {
        say("calls ExitProcess(14)");
        ExitProcess(14);
    }
    if (std::strcmp(route, "exit_worker") == 0) {
        std::thread([] {
            arm_thread("worker");
            say("worker calls exit(15)");
            std::exit(15);
        }).detach();
        block_forever();
    }
    return 98;
}

int mode_cancel(const char* how) {
    g_report_tls = true;
    g_report_static = true;
    arm_thread("main");
    std::atexit(h_atexit);
    std::thread([] { arm_thread("joined"); }).join();
    {
        char line[600];
        AcquireSRWLockExclusive(&g_detached_lock);
        (void)std::snprintf(line, sizeof(line), "joined worker ended, thread detaches: %s", detached_names());
        ReleaseSRWLockExclusive(&g_detached_lock);
        say(line);
    }

    static std::atomic<int> armed{0};
    static HANDLE never = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    for (int i = 0; i < 3; ++i) {
        std::thread([i] {
            arm_thread("blocked");
            armed.fetch_add(1);
            if (i == 0) {
                Sleep(INFINITE);
            } else if (i == 1) {
                (void)WaitForSingleObject(never, INFINITE);
            } else {
                for (;;) {
                    (void)SleepEx(INFINITE, TRUE);
                }
            }
            raw("blocked worker woke", who());
        }).detach();
    }
    while (armed.load() != 3) {
        Sleep(1);
    }
    say("three workers blocked");
    if (std::strcmp(how, "return") == 0) {
        say("main returns 33");
        return 33;
    }
    const bool via_exit = std::strcmp(how, "exit") == 0;
    std::thread([via_exit] {
        // Named, but its thread_local is not touched: after ExitProcess its destructor would run
        // from the runtime's TLS callback, whose order relative to this EXE's callback is not
        // what this mode tests.
        t_name = "exiter";
        if (via_exit) {
            say("exiter calls exit(31)");
            std::exit(31);
        }
        say("exiter calls ExitProcess(32)");
        ExitProcess(32);
    }).detach();
    block_forever();
}

DWORD WINAPI realloc_worker(void* arg) {
    const auto iterations = static_cast<int>(reinterpret_cast<std::uintptr_t>(arg) >> 8);
    unsigned s = static_cast<unsigned>(reinterpret_cast<std::uintptr_t>(arg) & 0xFFu) * 7919u + 1u;
    unsigned char* blocks[16] = {};
    DWORD bad = 0;
    for (int i = 0; i < iterations; ++i) {
        s = s * 1103515245u + 12345u;
        const unsigned k = (s >> 16) & 15u;
        const std::size_t n = 16u + ((s >> 4) & 1023u);
        if ((s & 3u) == 0u) {
            std::free(blocks[k]);
            blocks[k] = nullptr;
            continue;
        }
        const bool had = blocks[k] != nullptr;
        auto* const r = static_cast<unsigned char*>(std::realloc(blocks[k], n));
        if (r == nullptr) {
            return 1000u;
        }
        if (had && r[0] != static_cast<unsigned char>(k + 1u)) {
            ++bad;
        }
        std::memset(r, static_cast<int>(k + 1u), n);
        blocks[k] = r;
    }
    for (unsigned char* b : blocks) {
        std::free(b);
    }
    return bad;
}

int mode_reallocrace(unsigned threads, unsigned iterations) {
    if (threads == 0u || threads > 64u || iterations == 0u) {
        return 97;
    }
    HANDLE hs[64] = {};
    for (unsigned i = 0; i < threads; ++i) {
        const std::uintptr_t arg = (static_cast<std::uintptr_t>(iterations) << 8) | (i & 0xFFu);
        hs[i] = CreateThread(nullptr, 0, &realloc_worker, reinterpret_cast<void*>(arg), 0, nullptr);
        if (hs[i] == nullptr) {
            return 96;
        }
    }
    (void)WaitForMultipleObjects(threads, hs, TRUE, INFINITE);
    DWORD total = 0;
    for (unsigned i = 0; i < threads; ++i) {
        DWORD code = 0;
        (void)GetExitCodeThread(hs[i], &code);
        total += code;
        CloseHandle(hs[i]);
    }
    std::printf("REALLOC_RACE bad=%lu\n", total);
    std::fflush(stdout);
    return total == 0u ? 0 : 1;
}

// ---- tlsorder ------------------------------------------------------------------------------------------------

int g_tlsorder = -1;                  // -1 not decided yet, 0 other mode, 1 tlsorder
DWORD g_tlsorder_main_tid = 0;        // the thread that received DLL_PROCESS_ATTACH
volatile LONG g_tlsorder_window = 0;  // 1 while main creates and joins its worker

bool tlsorder_mode() {
    if (g_tlsorder < 0) {
        const char* const cl = GetCommandLineA();
        g_tlsorder = (cl != nullptr && std::strstr(cl, " tlsorder ") != nullptr) ? 1 : 0;
    }
    return g_tlsorder == 1;
}

void tlsorder_log(int index, DWORD reason) {
    if (!tlsorder_mode()) {
        return;
    }
    if (reason == DLL_PROCESS_ATTACH) {
        g_tlsorder_main_tid = GetCurrentThreadId();
    }
    const bool on_main = GetCurrentThreadId() == g_tlsorder_main_tid;
    if (!on_main && g_tlsorder_window == 0) {
        return;  // a thread the program did not create (none expected)
    }
    const char* const what = reason == DLL_PROCESS_ATTACH   ? "process_attach"
                             : reason == DLL_THREAD_ATTACH  ? "thread_attach"
                             : reason == DLL_THREAD_DETACH  ? "thread_detach"
                             : reason == DLL_PROCESS_DETACH ? "process_detach"
                                                            : "unknown";
    char line[96];
    const int n = std::snprintf(line, sizeof(line), "tls%d %s %s\n", index, what, on_main ? "main" : "worker");
    DWORD written = 0;
    (void)WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, static_cast<DWORD>(n), &written, nullptr);
}

void NTAPI tlsorder_cb0(PVOID, DWORD reason, PVOID) {
    tlsorder_log(0, reason);
}
void NTAPI tlsorder_cb1(PVOID, DWORD reason, PVOID) {
    tlsorder_log(1, reason);
}
void NTAPI tlsorder_cb2(PVOID, DWORD reason, PVOID) {
    tlsorder_log(2, reason);
}

DWORD WINAPI tlsorder_worker(void*) {
    raw("worker", "runs");
    return 0;
}

int mode_tlsorder(const char* route) {
    say("main runs");
    InterlockedExchange(&g_tlsorder_window, 1);
    HANDLE t = CreateThread(nullptr, 0, &tlsorder_worker, nullptr, 0, nullptr);
    if (t == nullptr) {
        return 97;
    }
    (void)WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    InterlockedExchange(&g_tlsorder_window, 0);
    if (std::strcmp(route, "exit") == 0) {
        say("main calls exit(3)");
        std::exit(3);
    }
    if (std::strcmp(route, "exitprocess") == 0) {
        say("main calls ExitProcess(4)");
        ExitProcess(4);
    }
    say("main returns 0");
    return 0;
}

}  // namespace

// The three callbacks are one array, so their order in the image's callback table is 0, 1, 2.
#pragma comment(linker, "/INCLUDE:pz_l1_tls_cbs")
#pragma const_seg(".CRT$XLE")
extern "C" const PIMAGE_TLS_CALLBACK pz_l1_tls_cbs[3] = {tlsorder_cb0, tlsorder_cb1, tlsorder_cb2};
#pragma const_seg()

#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:pz_r3_tls_cb")
#pragma const_seg(".CRT$XLB")
extern "C" const PIMAGE_TLS_CALLBACK pz_r3_tls_cb = tls_cb;
#pragma const_seg()

int main(int argc, char** argv) {
    if (argc < 2) {
        return 98;
    }
    const char* const m = argv[1];
    if (std::strcmp(m, "exit_route") == 0 && argc > 2) return mode_exit_route(argv[2]);
    if (std::strcmp(m, "cancel") == 0 && argc > 2) return mode_cancel(argv[2]);
    if (std::strcmp(m, "tlsorder") == 0 && argc > 2) return mode_tlsorder(argv[2]);
    if (std::strcmp(m, "reallocrace") == 0 && argc > 3) {
        return mode_reallocrace(static_cast<unsigned>(std::atoi(argv[2])), static_cast<unsigned>(std::atoi(argv[3])));
    }
    return 99;
}
