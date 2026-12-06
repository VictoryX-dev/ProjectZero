// SPDX-License-Identifier: GPL-3.0-or-later
// Package R2 guest (private-runtime mode): handle provenance and CREATE_SUSPENDED.
// A stock /MD console program, built like the other M11 guests; it runs natively as well.
//
//   probe <handle>      calls one function of every handle family (file I/O, duplicate, close, wait,
//                       file information, console) with <handle> (decimal) - a value the guest was
//                       never issued - and prints "<function> ok=<0|1> err=<GetLastError>" per call
//   suspended           CreateThread(CREATE_SUSPENDED) / SuspendThread / ResumeThread semantics
//   suspended_never     creates a suspended thread, never resumes it and exits with code 7

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

void line(const char* fn, BOOL ok) {
    const DWORD e = ok ? 0u : GetLastError();
    std::printf("%s ok=%d err=%lu\n", fn, ok ? 1 : 0, e);
}

int mode_probe(HANDLE h) {
    char buf[16] = {};
    DWORD n = 0;
    SetLastError(0);
    line("WriteFile", WriteFile(h, "GUEST-WROTE", 11, &n, nullptr));
    SetLastError(0);
    line("ReadFile", ReadFile(h, buf, sizeof(buf), &n, nullptr));
    HANDLE dup = nullptr;
    SetLastError(0);
    const BOOL dup_ok = DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS);
    line("DuplicateHandle", dup_ok);
    if (dup_ok) {
        CloseHandle(dup);
    }
    SetLastError(0);
    const DWORD w = WaitForSingleObject(h, 0);
    line("WaitForSingleObject", w != WAIT_FAILED);
    SetLastError(0);
    BY_HANDLE_FILE_INFORMATION info{};
    line("GetFileInformationByHandle", GetFileInformationByHandle(h, &info));
    SetLastError(0);
    LARGE_INTEGER size{};
    line("GetFileSizeEx", GetFileSizeEx(h, &size));
    SetLastError(0);
    DWORD mode = 0;
    line("GetConsoleMode", GetConsoleMode(h, &mode));
    SetLastError(0);
    line("SetEvent", SetEvent(h));
    SetLastError(0);
    line("CloseHandle", CloseHandle(h));
    return 0;
}

volatile LONG g_ran = 0;

DWORD WINAPI worker(LPVOID p) {
    InterlockedExchange(&g_ran, 1);
    return static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(p));
}

int mode_suspended() {
    DWORD tid = 0;
    HANDLE t = CreateThread(nullptr, 0, &worker, reinterpret_cast<LPVOID>(ULONG_PTR{41}), CREATE_SUSPENDED, &tid);
    std::printf("created=%d tid_nonzero=%d\n", t != nullptr ? 1 : 0, tid != 0u ? 1 : 0);
    if (t == nullptr) {
        return 1;
    }
    Sleep(100);
    DWORD code = 0;
    GetExitCodeThread(t, &code);
    std::printf("before resume: ran=%ld still_active=%d wait=%s\n", g_ran, code == STILL_ACTIVE ? 1 : 0,
                WaitForSingleObject(t, 0) == WAIT_TIMEOUT ? "timeout" : "signalled");
    std::printf("SuspendThread=%lu\n", SuspendThread(t));   // 1 -> 2
    std::printf("ResumeThread=%lu\n", ResumeThread(t));     // 2 -> 1
    Sleep(50);
    std::printf("after first resume: ran=%ld\n", g_ran);
    std::printf("ResumeThread=%lu\n", ResumeThread(t));     // 1 -> 0: starts
    std::printf("wait=%s\n", WaitForSingleObject(t, 10000) == WAIT_OBJECT_0 ? "signalled" : "timeout");
    GetExitCodeThread(t, &code);
    std::printf("ran=%ld exit=%lu\n", g_ran, code);
    std::printf("ResumeThread(ended)=%lu\n", ResumeThread(t));
    CloseHandle(t);
    return 0;
}

int mode_suspended_never() {
    DWORD tid = 0;
    HANDLE t = CreateThread(nullptr, 0, &worker, nullptr, CREATE_SUSPENDED, &tid);
    std::printf("created=%d\n", t != nullptr ? 1 : 0);
    std::fflush(stdout);
    std::exit(7);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 2 && std::strcmp(argv[1], "probe") == 0) {
        return mode_probe(reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(std::strtoull(argv[2], nullptr, 10))));
    }
    if (argc > 1 && std::strcmp(argv[1], "suspended") == 0) {
        return mode_suspended();
    }
    if (argc > 1 && std::strcmp(argv[1], "suspended_never") == 0) {
        return mode_suspended_never();
    }
    return 99;
}
