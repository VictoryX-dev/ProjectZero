// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A WP-E3 regression guest: an ordinary MSVC /MD console program (no Project Zero
// headers) for the exit-path findings of verification wave 2 (W2A-3, -7, -8, -9). Each mode is run
// natively and through pz_m11_guest_runner by pz_m11_abi_tests, which compares the two.
//
// Output: every line is written with printf + fflush (ordering is exact on a pipe). Code that runs
// in exit phases (thread_local destructors, FLS callbacks) writes with WriteFile instead.
// A thread_local object prints "thread_local dtor <main|worker>" from its destructor only when the
// thread touched it, so the output does not depend on whether thread_locals are initialized eagerly
// on DLL_THREAD_ATTACH. An FLS callback prints "fls callback <main|worker>".
//
// Modes (argv[1]); an optional argv[2] "noreport" first clears _CALL_REPORTFAULT with
// _set_abort_behavior:
//   nested_exit        atexit h1, h2 (calls exit(5)), h3; main returns 0 (W2A-7)
//   tl_order           thread_local, FLS value and atexit handler armed; main returns 0
//   tl_fault           as tl_order, the thread_local destructor faults (W2A-9)
//   tl_fault_worker    a worker's thread_local destructor faults at thread exit (W2A-9)
//   fls_fault_worker   a worker's FLS callback faults at thread exit (W2A-9)
//   abort | terminate | throw_main | throw_worker | fault_main | fault_worker | terminate_process |
//   heap_corrupt       fatal ends with thread_local, FLS value and atexit handler armed (W2A-8/9)
//   exitprocess | _exit | quick_exit
//                      non-fatal immediate ends with everything armed (W2A-9)
//   exit_worker_sleep | exit_worker_wfso | exit_worker_join
//                      main armed and blocked (Sleep / WaitForSingleObject / join); a worker calls
//                      exit(23|24|25) (W2A-9)
//   late_print <ms> | late_free <ms>
//                      main returns at once; a busy worker (no cancellation point) prints / frees
//                      after <ms> milliseconds (W2A-3; meant to be stranded under the runtime)

#include <Windows.h>
#include <process.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <thread>

namespace {

const DWORD g_main_tid = GetCurrentThreadId();  // dynamic initializer: runs on the main thread
bool g_fault_in_dtor = false;
bool g_fault_in_fls = false;
DWORD g_fls = FLS_OUT_OF_INDEXES;
char g_not_heap[64];

const char* who() {
    return GetCurrentThreadId() == g_main_tid ? "main" : "worker";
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
        if (!touched) {
            return;
        }
        raw("thread_local dtor", who());
        if (g_fault_in_dtor) {
            volatile int* p = nullptr;
            *p = 1;
        }
    }
};
thread_local TlObj t_obj;

struct StaticObj {
    ~StaticObj() { say("static dtor"); }
} g_static_obj;

void NTAPI fls_cb(void* v) {
    if (v != nullptr) {
        raw("fls callback", who());
        if (g_fault_in_fls) {
            volatile int* p = nullptr;
            *p = 2;
        }
    }
}

// Touches this thread's thread_local and stores an FLS value whose callback prints.
void arm_thread() {
    t_obj.touched = true;
    if (g_fls == FLS_OUT_OF_INDEXES) {
        g_fls = FlsAlloc(&fls_cb);
    }
    (void)FlsSetValue(g_fls, &g_fls);
}

void h_atexit() {
    say("atexit handler");
}

void arm_process() {
    arm_thread();
    std::atexit(h_atexit);
}

void h1() {
    say("atexit h1");
}
void h2() {
    say("atexit h2 calls exit(5)");
    std::exit(5);
}
void h3() {
    say("atexit h3");
}
void hq() {
    say("at_quick_exit handler");
}

int mode_nested_exit() {
    std::atexit(h1);
    std::atexit(h2);
    std::atexit(h3);
    say("main returns 0");
    return 0;
}

int mode_tl_order(bool fault) {
    arm_process();
    g_fault_in_dtor = fault;
    say("main returns 0");
    return 0;
}

int mode_tl_fault_worker(bool fls) {
    std::thread t([fls] {
        arm_thread();
        if (fls) {
            g_fault_in_fls = true;
        } else {
            g_fault_in_dtor = true;
        }
        say("worker returns");
    });
    t.join();
    say("main after join");
    return 0;
}

[[noreturn]] void fatal_on_this_thread(const char* mode) {
    if (std::strcmp(mode, "abort") == 0) {
        say("calls abort");
        std::abort();
    }
    if (std::strcmp(mode, "terminate") == 0) {
        say("calls std::terminate");
        std::terminate();
    }
    if (std::strcmp(mode, "throw") == 0) {
        say("throws");
        throw std::runtime_error("uncaught");
    }
    if (std::strcmp(mode, "fault") == 0) {
        say("faults");
        volatile int* p = nullptr;
        *p = 1;
        std::abort();
    }
    if (std::strcmp(mode, "terminate_process") == 0) {
        say("calls TerminateProcess(self, 11)");
        TerminateProcess(GetCurrentProcess(), 11);
        say("after TerminateProcess");
        std::abort();
    }
    if (std::strcmp(mode, "heap_corrupt") == 0) {
        say("frees a pointer that is not a heap block");
        char* volatile p = g_not_heap + 16;
        std::free(p);
        say("after the bad free");
        std::abort();
    }
    std::abort();
}

int mode_fatal_main(const char* what) {
    arm_process();
    fatal_on_this_thread(what);
}

int mode_fatal_worker(const char* what) {
    arm_process();
    std::thread t([what] {
        arm_thread();
        fatal_on_this_thread(what);
    });
    t.join();
    say("main after join");
    return 0;
}

int mode_immediate(const char* what) {
    arm_process();
    if (std::strcmp(what, "exitprocess") == 0) {
        say("calls ExitProcess(41)");
        ExitProcess(41);
    }
    if (std::strcmp(what, "_exit") == 0) {
        say("calls _exit(7)");
        _exit(7);
    }
    std::at_quick_exit(hq);
    say("calls quick_exit(4)");
    std::quick_exit(4);
}

int mode_exit_worker(const char* how) {
    arm_process();
    const int code = std::strcmp(how, "sleep") == 0 ? 23 : (std::strcmp(how, "wfso") == 0 ? 24 : 25);
    std::thread([code] {
        arm_thread();
        Sleep(200);
        say("worker calls exit");
        std::exit(code);
    }).detach();
    if (code == 23) {
        Sleep(INFINITE);
    } else if (code == 24) {
        HANDLE e = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        (void)WaitForSingleObject(e, INFINITE);
    } else {
        std::thread blocker([] { Sleep(INFINITE); });
        blocker.join();
    }
    say("main woke");
    return 0;
}

int mode_late(bool print, unsigned ms) {
    char* const block = _strdup("late");
    std::thread([print, ms, block] {
        const ULONGLONG end = GetTickCount64() + ms;
        volatile unsigned long long spin = 0;
        while (GetTickCount64() < end) {
            spin = spin + 1;  // busy: never a cancellation point
        }
        if (print) {
            std::printf("late worker prints after %u ms\n", ms);
            std::fflush(stdout);
        } else {
            void* q = std::malloc(16);
            std::free(q);
            std::free(block);
        }
    }).detach();
    Sleep(50);
    say(print ? "main returns 0 with a busy worker that prints later" : "main returns 0 with a busy worker that frees later");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        return 98;
    }
    if (argc > 2 && std::strcmp(argv[2], "noreport") == 0) {
        (void)_set_abort_behavior(0, _CALL_REPORTFAULT);
    }
    const char* const m = argv[1];
    const auto is = [m](const char* s) { return std::strcmp(m, s) == 0; };
    if (is("nested_exit")) return mode_nested_exit();
    if (is("tl_order")) return mode_tl_order(false);
    if (is("tl_fault")) return mode_tl_order(true);
    if (is("tl_fault_worker")) return mode_tl_fault_worker(false);
    if (is("fls_fault_worker")) return mode_tl_fault_worker(true);
    if (is("abort")) return mode_fatal_main("abort");
    if (is("terminate")) return mode_fatal_main("terminate");
    if (is("throw_main")) return mode_fatal_main("throw");
    if (is("fault_main")) return mode_fatal_main("fault");
    if (is("terminate_process")) return mode_fatal_main("terminate_process");
    if (is("heap_corrupt")) return mode_fatal_main("heap_corrupt");
    if (is("throw_worker")) return mode_fatal_worker("throw");
    if (is("fault_worker")) return mode_fatal_worker("fault");
    if (is("abort_worker")) return mode_fatal_worker("abort");
    if (is("exitprocess") || is("_exit") || is("quick_exit")) return mode_immediate(m);
    if (is("exit_worker_sleep")) return mode_exit_worker("sleep");
    if (is("exit_worker_wfso")) return mode_exit_worker("wfso");
    if (is("exit_worker_join")) return mode_exit_worker("join");
    if (is("late_print")) return mode_late(true, argc > 2 ? static_cast<unsigned>(std::atoi(argv[2])) : 3000u);
    if (is("late_free")) return mode_late(false, argc > 2 ? static_cast<unsigned>(std::atoi(argv[2])) : 3000u);
    return 99;
}
