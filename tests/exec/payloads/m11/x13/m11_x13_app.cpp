// SPDX-License-Identifier: GPL-3.0-or-later
// Fix worker X13: FLS slot operations inside an FLS callback (V3B-23, V3B-24). The same EXE runs natively and as a
// private-runtime guest (tests/m11/m11_x13_tests.cpp). Output is written with WriteFile (unbuffered), so what a run
// printed does not depend on stream flushing.
//
//   ok                     prints "ok"
//   ff <site> <op>         slot A's callback performs <op> on its first call for the value <site> set
//     site: join      a worker sets A = "joined", B = "joinedB" and returns 5; main joins it, prints its code, returns 7
//           owner     main sets A = "main", B = "mainB" and returns 7 (the callbacks run at process exit)
//           freeself  main sets A = "main", B = "mainB", calls FlsFree(A) outside any callback, then returns 7
//           freeother a worker sets A = "w", B = "wB" and waits; main (no values) calls FlsFree(A), then lets the
//                     worker return 5, joins it and returns 7
//     op:   none | get (FlsGetValue(A)) | free (FlsFree(A)) | setown (FlsSetValue(A, "again")) |
//           setnull (FlsSetValue(A, NULL)) | freeother (FlsFree(B)) | setother (FlsSetValue(B, "fromcb")) |
//           freeotherrev / setotherrev (the same with B allocated first, a lower index) | exitthread (ExitThread(61)) |
//           exitthreadall (ExitThread(61) on every call of A's callback, for any value)
//   reuse <read|set>       slot A freed and allocated again (callback C) while a worker holds a value in it (case_reuse)
//   Every callback call prints "<slot> <value> #<n for that value> (<thread>)"; every static-TLS notification for
//   a thread prints "tls <reason> <thread>".
#define NOMINMAX
#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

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

char g_args[3][32] = {};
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

DWORD g_a = FLS_OUT_OF_INDEXES;
DWORD g_b = FLS_OUT_OF_INDEXES;

// Calls per value (the values are string literals; a small table keyed by the pointer).
struct Count {
    const void* v;
    LONG n;
};
Count g_counts[16] = {};

LONG count(const void* v) {
    for (Count& c : g_counts) {
        if (c.v == v) {
            return InterlockedIncrement(&c.n);
        }
        if (c.v == nullptr) {
            c.v = v;
            return InterlockedIncrement(&c.n);
        }
    }
    return 99;
}

const char* str(const void* v) {
    return v != nullptr ? static_cast<const char*>(v) : "NULL";
}

bool primary(const char* v) {
    return is(v, "joined") || is(v, "main") || is(v, "w");
}

void do_op() {
    const char* op = g_args[2];
    SetLastError(0);
    if (is(op, "get")) {
        const void* now = FlsGetValue(g_a);
        sayf("FlsGetValue(A) in callback: %s err=%lu", str(now), GetLastError());
    } else if (is(op, "free")) {
        const BOOL ok = FlsFree(g_a);
        sayf("FlsFree(A) in callback: %d err=%lu", ok ? 1 : 0, ok ? 0ul : GetLastError());
    } else if (is(op, "setown")) {
        const BOOL ok = FlsSetValue(g_a, const_cast<char*>("again"));
        sayf("FlsSetValue(A, again) in callback: %d err=%lu", ok ? 1 : 0, ok ? 0ul : GetLastError());
    } else if (is(op, "setnull")) {
        const BOOL ok = FlsSetValue(g_a, nullptr);
        sayf("FlsSetValue(A, NULL) in callback: %d err=%lu", ok ? 1 : 0, ok ? 0ul : GetLastError());
    } else if (is(op, "freeother") || is(op, "freeotherrev")) {
        const BOOL ok = FlsFree(g_b);
        sayf("FlsFree(B) in callback: %d err=%lu", ok ? 1 : 0, ok ? 0ul : GetLastError());
    } else if (is(op, "setother") || is(op, "setotherrev")) {
        const BOOL ok = FlsSetValue(g_b, const_cast<char*>("fromcb"));
        sayf("FlsSetValue(B, fromcb) in callback: %d err=%lu", ok ? 1 : 0, ok ? 0ul : GetLastError());
    } else if (is(op, "exitthread")) {
        say("ExitThread(61) in callback");
        ExitThread(61);
    }
}

void WINAPI cb_a(PVOID p) {
    const char* v = static_cast<const char*>(p);
    const LONG n = count(p);
    if (is(g_args[2], "exitthreadall")) {
        // ExitThread on every call: the first calls and then every 1000th are printed.
        if (n <= 3 || n % 1000 == 0) {
            sayf("A %s #%ld (%s) ExitThread(61)", str(v), n, who());
        }
        ExitThread(61);
    }
    sayf("A %s #%ld (%s)", str(v), n, who());
    if (n == 1 && v != nullptr && primary(v)) {
        do_op();
    }
}

void WINAPI cb_c(PVOID p) {
    const LONG n = count(p);
    sayf("C %s #%ld (%s)", str(p), n, who());
}

void WINAPI cb_b(PVOID p) {
    const LONG n = count(p);
    sayf("B %s #%ld (%s)", str(p), n, who());
}

void set_both(const char* a, const char* b) {
    (void)FlsSetValue(g_a, const_cast<char*>(a));
    (void)FlsSetValue(g_b, const_cast<char*>(b));
}

HANDLE g_ready = nullptr;
HANDLE g_go = nullptr;

void join(HANDLE h) {
    (void)WaitForSingleObject(h, INFINITE);
    DWORD code = 0;
    (void)GetExitCodeThread(h, &code);
    CloseHandle(h);
    sayf("worker ended code=%lu", code);
}

int case_ff() {
    const char* site = g_args[1];
    const char* op = g_args[2];
    if (is(op, "freeotherrev") || is(op, "setotherrev")) {
        g_b = FlsAlloc(cb_b);
        g_a = FlsAlloc(cb_a);
    } else {
        g_a = FlsAlloc(cb_a);
        g_b = FlsAlloc(cb_b);
    }
    g_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (is(site, "join")) {
        HANDLE h = CreateThread(
            nullptr, 0,
            [](LPVOID) -> DWORD {
                set_both("joined", "joinedB");
                say("worker returns 5");
                return 5;
            },
            nullptr, 0, nullptr);
        join(h);
    } else if (is(site, "owner")) {
        set_both("main", "mainB");
    } else if (is(site, "freeself")) {
        set_both("main", "mainB");
        say("main calls FlsFree(A)");
        const BOOL ok = FlsFree(g_a);
        sayf("FlsFree(A) from main returned %d", ok ? 1 : 0);
    } else if (is(site, "freeother")) {
        HANDLE h = CreateThread(
            nullptr, 0,
            [](LPVOID) -> DWORD {
                set_both("w", "wB");
                (void)SetEvent(g_ready);
                (void)WaitForSingleObject(g_go, INFINITE);
                say("worker returns 5");
                return 5;
            },
            nullptr, 0, nullptr);
        (void)WaitForSingleObject(g_ready, INFINITE);
        say("main calls FlsFree(A)");
        const BOOL ok = FlsFree(g_a);
        sayf("FlsFree(A) from main returned %d", ok ? 1 : 0);
        (void)SetEvent(g_go);
        join(h);
    } else {
        say("unknown site");
        return 2;
    }
    say("main returns 7");
    return 7;
}

// A slot freed and allocated again while another thread holds a value in it (coordinator review, X13 point 1): a
// worker sets slot A = "w" and waits; main frees A, allocates a slot with callback C (the same index), reads it; the
// worker reads the slot, with `set` sets it to "w2", and returns 5.
DWORD g_c = FLS_OUT_OF_INDEXES;

int case_reuse() {
    g_a = FlsAlloc(cb_a);
    g_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE h = CreateThread(
        nullptr, 0,
        [](LPVOID) -> DWORD {
            (void)FlsSetValue(g_a, const_cast<char*>("w"));
            (void)SetEvent(g_ready);
            (void)WaitForSingleObject(g_go, INFINITE);
            SetLastError(0);
            const void* now = FlsGetValue(g_c);
            sayf("worker reads the new slot: %s err=%lu", str(now), GetLastError());
            if (is(g_args[1], "set")) {
                const BOOL ok = FlsSetValue(g_c, const_cast<char*>("w2"));
                sayf("worker sets the new slot: %d", ok ? 1 : 0);
            }
            say("worker returns 5");
            return 5;
        },
        nullptr, 0, nullptr);
    (void)WaitForSingleObject(g_ready, INFINITE);
    say("main calls FlsFree(A)");
    const BOOL ok = FlsFree(g_a);
    sayf("FlsFree(A) from main returned %d", ok ? 1 : 0);
    g_c = FlsAlloc(cb_c);
    sayf("FlsAlloc(C) returned the same index: %d", g_c == g_a ? 1 : 0);
    SetLastError(0);
    const void* mine = FlsGetValue(g_c);
    sayf("main reads the new slot: %s err=%lu", str(mine), GetLastError());
    (void)SetEvent(g_go);
    join(h);
    say("main returns 7");
    return 7;
}

void NTAPI x13_tls(PVOID, DWORD reason, PVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        parse();
        g_main_tid = GetCurrentThreadId();
        return;
    }
    if (!is(g_args[0], "ff") && !is(g_args[0], "reuse")) {
        return;
    }
    if (reason == DLL_THREAD_ATTACH) {
        sayf("tls thread_attach %s", who());
    } else if (reason == DLL_THREAD_DETACH) {
        sayf("tls thread_detach %s", who());
    } else if (reason == DLL_PROCESS_DETACH) {
        sayf("tls process_detach %s", who());
    }
}

}  // namespace

#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:p_x13_tls")
#pragma const_seg(".CRT$XLB")
extern "C" const PIMAGE_TLS_CALLBACK p_x13_tls = x13_tls;
#pragma const_seg()

int main() {
    if (is(g_args[0], "ok")) {
        say("ok");
        return 0;
    }
    if (is(g_args[0], "ff")) {
        return case_ff();
    }
    if (is(g_args[0], "reuse")) {
        return case_reuse();
    }
    say("unknown case");
    return 2;
}
