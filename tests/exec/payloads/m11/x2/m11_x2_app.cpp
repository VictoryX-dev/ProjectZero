// SPDX-License-Identifier: GPL-3.0-or-later
// X2 guest (V3B-5, V3B-11): a stock /MD console program; argv[1] names one case.
//   spin_ctrl   registers a console control handler, starts a worker that spins in pure guest code
//               (never reaches a cancellation point: it is stranded and the host is quarantined),
//               then exit(5).
//   ok          prints "ok", returns 0.
//   modid       module identity answers for KERNEL32 / KERNELBASE (see the case).
#include <windows.h>

#include <cstdio>
#include <utility>
#include <cstdlib>
#include <cstring>

namespace {

void say(const char* s) {
    DWORD w = 0;
    const HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    WriteFile(h, s, static_cast<DWORD>(std::strlen(s)), &w, nullptr);
    WriteFile(h, "\n", 1, &w, nullptr);
}

volatile long g_spin_started = 0;
volatile unsigned long long g_sink = 0;

DWORD WINAPI spinner(LPVOID) {
    g_spin_started = 1;
    for (;;) {
        g_sink = g_sink + 1;
    }
}

}  // namespace

int main(int argc, char** argv) {
    const char* m = argc > 1 ? argv[1] : "";
    if (std::strcmp(m, "spin_ctrl") == 0) {
        SetConsoleCtrlHandler([](DWORD) -> BOOL { say("guest ctrl handler ran"); return TRUE; }, TRUE);
        const HANDLE t = CreateThread(nullptr, 0, spinner, nullptr, 0, nullptr);
        while (g_spin_started == 0) {
            Sleep(1);
        }
        if (t != nullptr) {
            CloseHandle(t);
        }
        say("main calls exit(5) while a worker spins");
        std::exit(5);
    }
    if (std::strcmp(m, "ok") == 0) {
        say("ok");
        return 0;
    }
    if (std::strcmp(m, "modid") == 0) {
        // Module identity of KERNEL32 and KERNELBASE (ID lines compare with native) and, in PRIV
        // lines, whether either handle yields a function the other does not.
        char b[256];
        const HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        const HMODULE kb = GetModuleHandleW(L"KERNELBASE");
        const HMODULE kba = GetModuleHandleA("kernelbase.dll");
        const HMODULE kbl = LoadLibraryW(L"KERNELBASE.dll");
        std::snprintf(b, sizeof b, "ID kernelbase present=%d distinct_from_kernel32=%d ansi_same=%d loadlibrary_same=%d",
                      kb != nullptr, kb != k32, kba == kb, kbl == kb);
        say(b);
        for (const auto& [label, h] : {std::pair{"kernel32", k32}, std::pair{"kernelbase", kb}}) {
            HMODULE by_addr = nullptr;
            const BOOL ok = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                               reinterpret_cast<LPCWSTR>(h), &by_addr);
            std::snprintf(b, sizeof b, "ID by_address(%s base) ok=%d same=%d", label, ok != 0, by_addr == h);
            say(b);
        }
        const HMODULE api = GetModuleHandleW(L"api-ms-win-core-synch-l1-2-0.dll");
        std::snprintf(b, sizeof b, "ID api-ms-win-core-synch-l1-2-0 is %s",
                      api == nullptr ? "null" : api == kb ? "kernelbase" : api == k32 ? "kernel32" : "other");
        say(b);
        wchar_t path[MAX_PATH] = {};
        SetLastError(0);
        const DWORD n = GetModuleFileNameW(kb, path, MAX_PATH);
        const wchar_t* leaf = path;
        for (const wchar_t* p = path; *p != L'\0'; ++p) {
            if (*p == L'\\') leaf = p + 1;
        }
        std::snprintf(b, sizeof b, "FILE kernelbase n=%s leaf=%ls error=%lu", n != 0 ? ">0" : "0", leaf, n != 0 ? 0ul : GetLastError());
        say(b);
        static const char* const names[] = {"GetTickCount64", "CreateRemoteThread", "VirtualAllocEx", "WriteProcessMemory",
                                            "SetConsoleCtrlHandler", "AddVectoredExceptionHandler", "QueueUserAPC",
                                            "CreateTimerQueueTimer", "SetUnhandledExceptionFilter", "LoadLibraryExW",
                                            "GetProcAddress", "HeapCreate", "SetProcessAffinityMask", "TerminateProcess"};
        int kb_only = 0;
        int differ = 0;
        for (const char* nm : names) {
            const FARPROC a = GetProcAddress(k32, nm);
            const FARPROC c = kb != nullptr ? GetProcAddress(kb, nm) : nullptr;
            kb_only += (c != nullptr && a == nullptr) ? 1 : 0;
            differ += (c != nullptr && a != nullptr && c != a) ? 1 : 0;
        }
        std::snprintf(b, sizeof b, "PRIV kernelbase_only=%d different_pointer=%d", kb_only, differ);
        say(b);
        return 0;
    }
    say("unknown case");
    return 100;
}
