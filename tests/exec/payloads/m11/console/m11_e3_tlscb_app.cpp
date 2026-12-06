// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A WP-E3 regression guest (W2A-6): an ordinary MSVC /MD console program (no Project
// Zero headers) with its own TLS callback. On DLL_PROCESS_ATTACH the callback changes per-thread
// host CRT state of the thread it runs on (_controlfp_s rounding, _configthreadlocale,
// _set_se_translator) and sets a thread_local; main() reports what it sees. Every callback
// invocation is logged with WriteFile ("tls callback <reason> on <main|other>").
//
// Natively the loader runs DLL_PROCESS_ATTACH on the main thread before the entry point and
// DLL_PROCESS_DETACH on the thread that ends the process. Modes (argv[1]): "run" (default) and
// "worker" (also starts and joins one worker thread, so THREAD_ATTACH/THREAD_DETACH are logged).

#include <Windows.h>
#include <eh.h>
#include <float.h>
#include <locale.h>

#include <cstdio>
#include <cstring>
#include <thread>

// The translator is only installed and read back, never invoked (C4535: it would need /EHa).
#pragma warning(disable : 4535)

namespace {

DWORD g_attach_tid = 0;
int g_attach_calls = 0;
thread_local int t_set_by_callback = 0;  // zero-initialized static TLS (no dynamic initializer)

void __cdecl translator(unsigned int, EXCEPTION_POINTERS*) {}

const char* reason_name(DWORD r) {
    switch (r) {
        case DLL_PROCESS_ATTACH:
            return "PROCESS_ATTACH";
        case DLL_PROCESS_DETACH:
            return "PROCESS_DETACH";
        case DLL_THREAD_ATTACH:
            return "THREAD_ATTACH";
        case DLL_THREAD_DETACH:
            return "THREAD_DETACH";
        default:
            return "OTHER";
    }
}

void NTAPI tls_cb(PVOID, DWORD reason, PVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_attach_tid = GetCurrentThreadId();
        ++g_attach_calls;
        unsigned int cw = 0;
        (void)_controlfp_s(&cw, _RC_DOWN, _MCW_RC);
        (void)_configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
        (void)_set_se_translator(translator);
        t_set_by_callback = 42;
    }
    char line[96];
    const char* const on = (g_attach_tid != 0 && GetCurrentThreadId() == g_attach_tid) ? "attach-thread" : "other";
    const int n = std::snprintf(line, sizeof(line), "tls callback %s on %s\n", reason_name(reason), on);
    DWORD written = 0;
    (void)WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, static_cast<DWORD>(n), &written, nullptr);
}

}  // namespace

#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:pz_e3_tls_cb")
#pragma const_seg(".CRT$XLB")
extern "C" const PIMAGE_TLS_CALLBACK pz_e3_tls_cb = tls_cb;
#pragma const_seg()

int main(int argc, char** argv) {
    unsigned int cw = 0;
    (void)_controlfp_s(&cw, 0, 0);
    const _se_translator_function cur = _set_se_translator(nullptr);
    (void)_set_se_translator(cur);
    std::printf("attach calls=%d on_main=%d\n", g_attach_calls, g_attach_tid == GetCurrentThreadId() ? 1 : 0);
    std::printf("thread_local set by callback=%d\n", t_set_by_callback);
    std::printf("rounding down=%d\n", (cw & _MCW_RC) == _RC_DOWN ? 1 : 0);
    std::printf("per-thread locale=%d\n", _configthreadlocale(0) == _ENABLE_PER_THREAD_LOCALE ? 1 : 0);
    std::printf("se translator is ours=%d\n", cur == &translator ? 1 : 0);
    std::fflush(stdout);
    if (argc > 1 && std::strcmp(argv[1], "worker") == 0) {
        std::thread t([] {
            std::printf("worker thread_local=%d\n", t_set_by_callback);
            std::fflush(stdout);
        });
        t.join();
    }
    std::printf("main returns 0\n");
    std::fflush(stdout);
    return 0;
}
