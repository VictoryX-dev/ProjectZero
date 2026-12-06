// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-G2 exit-path conformance guest (ADR-061 item 5): an ordinary /MD console program whose
// exit phase does what real programs do. No Project Zero headers, no thread_local, no
// function-local statics.
//
//   --mode=atexit-fault           main returns 0; an atexit handler writes through a null pointer.
//   --mode=cvexit                 a worker waits on a Win32 condition variable; an atexit handler
//                                 stops it under the lock and joins it ("cleanup done", exit 0).
//   --mode=atexit-exitprocess     main returns 0; an atexit handler calls ExitProcess(7).
//   --mode=worker-atexit-exit     a worker calls exit(9); the atexit handler (running on that
//                                 worker) calls exit(11). The main thread blocks meanwhile.
//   --mode=worker-atexit-fault    a worker calls exit(9); the atexit handler (on that worker)
//                                 writes through a null pointer. The main thread blocks meanwhile.

#include <Windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

SRWLOCK g_lock = SRWLOCK_INIT;
CONDITION_VARIABLE g_cv = CONDITION_VARIABLE_INIT;
bool g_stop = false;
HANDLE g_thread = nullptr;
HANDLE g_forever = nullptr;

void fault_handler() {
    std::puts("atexit handler about to fault");
    std::fflush(stdout);
    volatile int* p = nullptr;
    *p = 1;
}

DWORD WINAPI cv_worker(LPVOID) {
    AcquireSRWLockExclusive(&g_lock);
    while (!g_stop) {
        SleepConditionVariableSRW(&g_cv, &g_lock, INFINITE, 0);
    }
    ReleaseSRWLockExclusive(&g_lock);
    return 0;
}

void cv_cleanup() {
    Sleep(300);  // e.g. flushing something before stopping the worker
    AcquireSRWLockExclusive(&g_lock);
    g_stop = true;
    ReleaseSRWLockExclusive(&g_lock);
    WakeAllConditionVariable(&g_cv);
    WaitForSingleObject(g_thread, INFINITE);
    std::puts("cleanup done");
    std::fflush(stdout);
}

void exitprocess_handler() {
    std::puts("atexit handler calls ExitProcess(7)");
    std::fflush(stdout);
    ExitProcess(7);
}

void exit_handler() {
    std::puts("atexit handler calls exit(11)");
    std::fflush(stdout);
    std::exit(11);
}

DWORD WINAPI exiting_worker(LPVOID) {
    std::puts("worker calls exit(9)");
    std::fflush(stdout);
    std::exit(9);
}

int block_main_while_worker_exits() {
    g_forever = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 0, exiting_worker, nullptr, 0, nullptr);
    if (g_forever == nullptr || g_thread == nullptr) {
        return 90;
    }
    WaitForSingleObject(g_forever, INFINITE);  // never signalled: the process ends from the worker
    return 91;
}

}  // namespace

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "";
    if (std::strcmp(mode, "--mode=atexit-fault") == 0) {
        std::atexit(fault_handler);
        std::puts("main returns 0");
        std::fflush(stdout);
        return 0;
    }
    if (std::strcmp(mode, "--mode=cvexit") == 0) {
        g_thread = CreateThread(nullptr, 0, cv_worker, nullptr, 0, nullptr);
        if (g_thread == nullptr) {
            return 90;
        }
        Sleep(100);
        std::atexit(cv_cleanup);
        std::puts("main returns");
        std::fflush(stdout);
        return 0;
    }
    if (std::strcmp(mode, "--mode=atexit-exitprocess") == 0) {
        std::atexit(exitprocess_handler);
        std::puts("main returns 0");
        std::fflush(stdout);
        return 0;
    }
    if (std::strcmp(mode, "--mode=worker-atexit-exit") == 0) {
        std::atexit(exit_handler);
        return block_main_while_worker_exits();
    }
    if (std::strcmp(mode, "--mode=worker-atexit-fault") == 0) {
        std::atexit(fault_handler);
        return block_main_while_worker_exits();
    }
    std::fputs("usage: m11_gate_exit_app --mode=<atexit-fault|cvexit|atexit-exitprocess|worker-atexit-exit|"
               "worker-atexit-fault>\n",
               stderr);
    return 2;
}
