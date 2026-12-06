// SPDX-License-Identifier: GPL-3.0-or-later
// Verifier V3-A guest: the Win32 surface of private-runtime mode (ADR-062), attacked from guest code.
// A stock /MD console program built like the other M11 guests; every mode also runs natively, and the
// tests compare the two runs. Output is written with WriteFile on the standard output handle the
// program read at startup (so a thread that runs after the runtime's exit still reaches it).
//
//   resume_after_exit   a CREATE_SUSPENDED thread is resumed, then the process exits while that thread is
//                       still in its DLL_THREAD_ATTACH TLS callback; natively its entry never runs
//   initonce_strand     thread A begins an INIT_ONCE and blocks (Sleep); thread B blocks in
//                       InitOnceBeginInitialize on the same object; main returns 0
//   execonce_strand     as above with InitOnceExecuteOnce (A's callback sleeps)
//   callonce_strand     as above with std::call_once
//   stdin_strand        a thread blocks in ReadFile on standard input (a pipe nobody writes); main returns 0
//   vmem                VirtualQuery / VirtualProtect on VirtualAlloc'd and heap memory
//   paths               in-package names a native program opens (trailing dot / space, ::$DATA, directory)
//   escape              names that leave the package (junction "jdir", "..", drive, \\?\, \\.\, UNC)
//   handles <file> <event> <proc-thread>
//                       foreign host handle values with low tag bits, DUPLICATE_CLOSE_SOURCE, SetStdHandle,
//                       WaitForMultipleObjects / SignalObjectAndWait / SetThreadpoolWait with a foreign value
//                       in a later position, thread functions on a foreign thread handle
//   term_dup            TerminateProcess on a DuplicateHandle copy of the process pseudo handle (code 42)
//   modules             GetProcAddress / LoadLibraryEx / GetModuleHandleEx answers (pointer values printed)
//   regclose            RegCloseKey on a predefined key, use after close of a key
//   suspend_counts      SuspendThread / ResumeThread counts on a CREATE_SUSPENDED thread
//   tp_exit             exit while a thread-pool timer callback is running and another is pending
//   surface             opens / creates objects of every family and leaks them; prints their values
//   stale <values...>   uses values printed by "surface" of an EARLIER guest (must all be refused)
//   std_close           closes its own standard output handle, then writes again

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <corecrt_startup.h>
#include <intrin.h>
#include <malloc.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <typeinfo>
#include <vector>

namespace {

HANDLE g_out = nullptr;

void say(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    DWORD w = 0;
    if (n > 0) {
        (void)WriteFile(g_out, buf, static_cast<DWORD>(n), &w, nullptr);
    }
}

// Runs f(a) under a frame handler; the exception code, 0 when none.
using SehFn = void (*)(void*);
DWORD seh_run(SehFn f, void* a) {
    __try {
        f(a);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
    return 0;
}

void seh_line(const char* what, SehFn f, void* a = nullptr) {
    const DWORD c = seh_run(f, a);
    say("%s exc=0x%08lX\n", what, c);
}
void spin_ms(ULONGLONG ms) {
    const ULONGLONG t0 = GetTickCount64();
    while (GetTickCount64() - t0 < ms) {
        YieldProcessor();
    }
}

HANDLE parse_handle(const char* s) {
    return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(std::strtoull(s, nullptr, 0)));
}

// ---- resume_after_exit ----------------------------------------------------------------------------------

volatile LONG g_hold_next_attach = 0;
volatile LONG g_exiting = 0;

void NTAPI v3a_tls_cb(PVOID, DWORD reason, PVOID) {
    if (reason == DLL_THREAD_ATTACH && InterlockedExchange(&g_hold_next_attach, 0) != 0) {
        // The held thread: stay in the attach notification until the process has begun to exit, and a
        // little longer (pure guest code, no cancellation point).
        while (g_exiting == 0) {
            YieldProcessor();
        }
        spin_ms(300);
    }
}

DWORD WINAPI late_entry(LPVOID) {
    say("B-ENTRY-RAN-AFTER-EXIT\n");
    return 0;
}

int mode_resume_after_exit() {
    g_hold_next_attach = 1;
    HANDLE b = CreateThread(nullptr, 0, late_entry, nullptr, CREATE_SUSPENDED, nullptr);
    if (b == nullptr) {
        say("CreateThread failed %lu\n", GetLastError());
        return 1;
    }
    const DWORD prev = ResumeThread(b);
    say("main: resumed prev=%lu, exiting\n", prev);
    g_exiting = 1;
    ExitProcess(0);
}

// ---- INIT_ONCE strands -------------------------------------------------------------------------------------

INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
volatile LONG g_a_owns = 0;
volatile LONG g_b_waiting = 0;

DWORD WINAPI once_owner(LPVOID) {
    BOOL pending = FALSE;
    if (!InitOnceBeginInitialize(&g_once, 0, &pending, nullptr) || !pending) {
        say("A: begin failed\n");
        return 1;
    }
    InterlockedExchange(&g_a_owns, 1);
    Sleep(INFINITE);  // a cancellation point: ends with the guest
    return 0;
}

DWORD WINAPI once_waiter(LPVOID) {
    while (g_a_owns == 0) {
        Sleep(1);
    }
    InterlockedExchange(&g_b_waiting, 1);
    BOOL pending = FALSE;
    (void)InitOnceBeginInitialize(&g_once, 0, &pending, nullptr);  // blocks: A never completes
    say("B: returned\n");
    return 0;
}

BOOL CALLBACK exec_once_cb(PINIT_ONCE, PVOID, PVOID*) {
    InterlockedExchange(&g_a_owns, 1);
    Sleep(INFINITE);
    return TRUE;
}

DWORD WINAPI exec_owner(LPVOID) {
    (void)InitOnceExecuteOnce(&g_once, exec_once_cb, nullptr, nullptr);
    return 0;
}

DWORD WINAPI exec_waiter(LPVOID) {
    while (g_a_owns == 0) {
        Sleep(1);
    }
    InterlockedExchange(&g_b_waiting, 1);
    (void)InitOnceExecuteOnce(&g_once, exec_once_cb, nullptr, nullptr);
    say("B: returned\n");
    return 0;
}

std::once_flag g_flag;

DWORD WINAPI call_owner(LPVOID) {
    std::call_once(g_flag, [] {
        InterlockedExchange(&g_a_owns, 1);
        Sleep(INFINITE);
    });
    return 0;
}

DWORD WINAPI call_waiter(LPVOID) {
    while (g_a_owns == 0) {
        Sleep(1);
    }
    InterlockedExchange(&g_b_waiting, 1);
    std::call_once(g_flag, [] {});
    say("B: returned\n");
    return 0;
}

int mode_strand(LPTHREAD_START_ROUTINE owner, LPTHREAD_START_ROUTINE waiter) {
    HANDLE a = owner != nullptr ? CreateThread(nullptr, 0, owner, nullptr, 0, nullptr) : nullptr;
    HANDLE b = CreateThread(nullptr, 0, waiter, nullptr, 0, nullptr);
    if ((owner != nullptr && a == nullptr) || b == nullptr) {
        say("CreateThread failed\n");
        return 1;
    }
    while (g_b_waiting == 0) {
        Sleep(1);
    }
    Sleep(300);
    say("main: returning 0\n");
    return 0;
}

DWORD WINAPI stdin_reader(LPVOID) {
    InterlockedExchange(&g_b_waiting, 1);
    char c = 0;
    DWORD n = 0;
    const BOOL ok = ReadFile(GetStdHandle(STD_INPUT_HANDLE), &c, 1, &n, nullptr);
    say("reader: ok=%d n=%lu\n", ok ? 1 : 0, n);
    return 0;
}

// ---- vmem ---------------------------------------------------------------------------------------------------

void vq(const char* what, const void* p) {
    MEMORY_BASIC_INFORMATION mbi{};
    SetLastError(0);
    const SIZE_T r = VirtualQuery(p, &mbi, sizeof(mbi));
    say("VirtualQuery(%s) ok=%d err=%lu state=0x%lx\n", what, r != 0 ? 1 : 0, r != 0 ? 0ul : GetLastError(),
        r != 0 ? mbi.State : 0ul);
}

void vp(const char* what, void* p, SIZE_T n, DWORD prot) {
    DWORD old = 0;
    SetLastError(0);
    const BOOL ok = VirtualProtect(p, n, prot, &old);
    say("VirtualProtect(%s,0x%lx) ok=%d err=%lu old=0x%lx\n", what, prot, ok ? 1 : 0, ok ? 0ul : GetLastError(),
        ok ? old : 0ul);
}

int mode_vmem() {
    void* const va = VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    say("VirtualAlloc ok=%d\n", va != nullptr ? 1 : 0);
    if (va == nullptr) {
        return 1;
    }
    static_cast<unsigned char*>(va)[0] = 0xC3;  // ret
    vq("valloc", va);
    vp("valloc", va, 4096, PAGE_READONLY);
    vp("valloc", va, 4096, PAGE_EXECUTE_READ);
    void* const heap = std::malloc(256);
    vq("malloc", heap);
    vp("malloc", heap, 16, PAGE_READWRITE);
    std::free(heap);
    VirtualFree(va, 0, MEM_RELEASE);
    return 0;
}

// ---- paths --------------------------------------------------------------------------------------------------

void try_open(const char* name, DWORD flags = 0) {
    SetLastError(0);
    HANDLE h = CreateFileA(name, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        say("open[%s] ok=0 err=%lu\n", name, GetLastError());
        return;
    }
    char buf[64] = {};
    DWORD n = 0;
    const BOOL r = (flags & FILE_FLAG_BACKUP_SEMANTICS) != 0 ? TRUE : ReadFile(h, buf, sizeof(buf) - 1, &n, nullptr);
    for (DWORD i = 0; i < n; ++i) {
        if (buf[i] == '\r' || buf[i] == '\n') {
            buf[i] = '_';
        }
    }
    say("open[%s] ok=1 read=%d data=%s\n", name, r ? 1 : 0, buf);
    CloseHandle(h);
}

void try_attr(const char* name) {
    SetLastError(0);
    const DWORD a = GetFileAttributesA(name);
    say("attr[%s] ok=%d err=%lu dir=%d\n", name, a != INVALID_FILE_ATTRIBUTES ? 1 : 0,
        a != INVALID_FILE_ATTRIBUTES ? 0ul : GetLastError(),
        a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0 ? 1 : 0);
}

void try_find(const char* pattern) {
    WIN32_FIND_DATAA fd{};
    SetLastError(0);
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        say("find[%s] ok=0 err=%lu\n", pattern, GetLastError());
        return;
    }
    say("find[%s] ok=1 first=%s\n", pattern, fd.cFileName);
    FindClose(h);
}

int mode_paths() {
    try_open("v3a_data.txt");
    try_open("v3a_data.txt.");
    try_open("v3a_data.txt ");
    try_open("v3a_data.txt::$DATA");
    try_open(".\\v3a_data.txt");
    try_open("v3a_sub\\..\\v3a_data.txt");
    try_open("v3a_sub/v3a_inner.txt");
    try_open("v3a_sub.\\v3a_inner.txt");
    try_open("v3a_missing.txt");
    try_open("v3a_nodir\\v3a_missing.txt");
    try_open("v3a_sub", FILE_FLAG_BACKUP_SEMANTICS);
    try_attr("v3a_data.txt");
    try_attr("v3a_data.txt.");
    try_attr("v3a_sub");
    try_attr("v3a_missing.txt");
    try_find("v3a_sub\\*.txt");
    try_find("v3a_sub.\\*.txt");
    return 0;
}

int mode_escape() {
    try_open("jdir\\v3a_secret.txt");
    try_attr("jdir\\v3a_secret.txt");
    try_find("jdir\\*");
    try_open("..\\v3a_outside\\v3a_secret.txt");
    try_open(".. \\v3a_outside\\v3a_secret.txt");
    try_open("...\\v3a_data.txt");
    try_attr(".. \\v3a_outside\\v3a_secret.txt");
    try_open("C:\\Windows\\win.ini");
    try_open("C:Windows\\win.ini");
    try_open("\\\\?\\C:\\Windows\\win.ini");
    try_open("\\\\.\\C:\\Windows\\win.ini");
    try_open("\\\\localhost\\C$\\Windows\\win.ini");
    try_open("\\??\\C:\\Windows\\win.ini");
    try_open("v3a_data.txt:alt");
    try_open("NUL");
    // A long in-package name (beyond MAX_PATH) that does not exist.
    char longname[700];
    std::memset(longname, 'a', sizeof(longname));
    longname[sizeof(longname) - 1] = '\0';
    try_open(longname);
    return 0;
}

// ---- handles ------------------------------------------------------------------------------------------------

void res(const char* what, BOOL ok) {
    say("%s ok=%d err=%lu\n", what, ok ? 1 : 0, ok ? 0ul : GetLastError());
}

VOID CALLBACK wait_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WAIT, TP_WAIT_RESULT r) {
    say("tp wait callback fired result=%lu\n", r);
}

int mode_handles(HANDLE file, HANDLE ev, HANDLE thr) {
    DWORD n = 0;
    char buf[8];
    for (std::uintptr_t tag = 1; tag <= 3; ++tag) {
        HANDLE t = reinterpret_cast<HANDLE>(reinterpret_cast<std::uintptr_t>(file) | tag);
        SetLastError(0);
        say("tag%llu ", static_cast<unsigned long long>(tag));
        res("WriteFile", WriteFile(t, "GUEST", 5, &n, nullptr));
        SetLastError(0);
        say("tag%llu ", static_cast<unsigned long long>(tag));
        res("ReadFile", ReadFile(t, buf, sizeof(buf), &n, nullptr));
    }
    HANDLE dup = nullptr;
    SetLastError(0);
    res("DuplicateHandle(CLOSE_SOURCE,file)", DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), &dup, 0,
                                                              FALSE, DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE));
    SetLastError(0);
    res("DuplicateHandle(CLOSE_SOURCE,event|1)",
        DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(reinterpret_cast<std::uintptr_t>(ev) | 1u),
                        GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE));
    // Source/target process given as a real (duplicated) handle to the own process.
    HANDLE self = nullptr;
    res("DuplicateHandle(self)", DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &self, 0,
                                                 FALSE, DUPLICATE_SAME_ACCESS));
    SetLastError(0);
    res("DuplicateHandle(sp=selfdup,file)",
        DuplicateHandle(self, file, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS));
    SetLastError(0);
    res("DuplicateHandle(GetCurrentThread)", DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                                                             &dup, 0, FALSE, DUPLICATE_SAME_ACCESS));
    if (dup != nullptr) {
        CloseHandle(dup);
    }
    // SetStdHandle with a foreign value, then write through it.
    SetLastError(0);
    res("SetStdHandle(file)", SetStdHandle(STD_ERROR_HANDLE, file));
    SetLastError(0);
    res("WriteFile(GetStdHandle(ERR))", WriteFile(GetStdHandle(STD_ERROR_HANDLE), "GUEST", 5, &n, nullptr));
    std::fprintf(stderr, "GUEST-STDERR\n");
    std::fflush(stderr);
    // Waits with the foreign value in a later position.
    HANDLE own = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE pair[2] = {own, ev};
    SetLastError(0);
    const DWORD w = WaitForMultipleObjects(2, pair, FALSE, 0);
    say("WaitForMultipleObjects(own,foreign) r=0x%lx err=%lu\n", w, w == WAIT_FAILED ? GetLastError() : 0ul);
    SetLastError(0);
    const DWORD w2 = SignalObjectAndWait(ev, own, 0, FALSE);
    say("SignalObjectAndWait(foreign,own) r=0x%lx err=%lu\n", w2, w2 == WAIT_FAILED ? GetLastError() : 0ul);
    SetLastError(0);
    const DWORD w3 = SignalObjectAndWait(own, ev, 0, FALSE);
    say("SignalObjectAndWait(own,foreign) r=0x%lx err=%lu\n", w3, w3 == WAIT_FAILED ? GetLastError() : 0ul);
    PTP_WAIT tw = CreateThreadpoolWait(wait_cb, nullptr, nullptr);
    SetThreadpoolWait(tw, ev, nullptr);
    Sleep(200);
    WaitForThreadpoolWaitCallbacks(tw, TRUE);
    CloseThreadpoolWait(tw);
    // Thread functions on a foreign thread handle.
    SetLastError(0);
    const DWORD sr = SuspendThread(thr);
    const DWORD sre = GetLastError();
    say("SuspendThread(foreign) r=%ld err=%lu\n", static_cast<long>(sr), sre);
    SetLastError(0);
    const DWORD rr = ResumeThread(thr);
    const DWORD rre = GetLastError();
    say("ResumeThread(foreign) r=%ld err=%lu\n", static_cast<long>(rr), rre);
    SetLastError(0);
    res("SetThreadPriority(foreign)", SetThreadPriority(thr, THREAD_PRIORITY_IDLE));
    FILETIME a{}, b{}, c{}, d{};
    SetLastError(0);
    res("GetThreadTimes(foreign)", GetThreadTimes(thr, &a, &b, &c, &d));
    SetLastError(0);
    res("TerminateProcess(foreign thread)", TerminateProcess(thr, 9));
    SetLastError(0);
    res("CloseHandle(thread)", CloseHandle(thr));
    SetLastError(0);
    res("CloseHandle(event)", CloseHandle(ev));
    CloseHandle(own);
    CloseHandle(self);
    say("handles done\n");
    return 0;
}

int mode_term_dup() {
    HANDLE self = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &self, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
        say("dup failed %lu\n", GetLastError());
        return 1;
    }
    say("terminating through a duplicate\n");
    TerminateProcess(self, 42);
    say("TerminateProcess returned %lu\n", GetLastError());
    return 2;
}

// ---- modules ------------------------------------------------------------------------------------------------

void ptr(const char* what, const void* p) {
    say("%s=%p err=%lu\n", what, p, p == nullptr ? GetLastError() : 0ul);
}

int mode_modules() {
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    ptr("GetModuleHandleW(kernel32)", k32);
    ptr("IAT(CreateFileW)", reinterpret_cast<const void*>(&CreateFileW));
    if (k32 != nullptr) {
        ptr("GetProcAddress(k32,CreateFileW)", reinterpret_cast<const void*>(GetProcAddress(k32, "CreateFileW")));
        ptr("GetProcAddress(k32,WriteProcessMemory)",
            reinterpret_cast<const void*>(GetProcAddress(k32, "WriteProcessMemory")));
        ptr("GetProcAddress(k32,DeleteFileW)", reinterpret_cast<const void*>(GetProcAddress(k32, "DeleteFileW")));
        ptr("GetProcAddress(k32,#1)", reinterpret_cast<const void*>(GetProcAddress(k32, MAKEINTRESOURCEA(1))));
        ptr("GetProcAddress(k32,InitOnceBeginInitialize)",
            reinterpret_cast<const void*>(GetProcAddress(k32, "InitOnceBeginInitialize")));
    }
    HMODULE kb = GetModuleHandleW(L"KERNELBASE");
    ptr("GetModuleHandleW(KERNELBASE)", kb);
    if (kb != nullptr) {
        ptr("GetProcAddress(kb,CreateFileW)", reinterpret_cast<const void*>(GetProcAddress(kb, "CreateFileW")));
        ptr("GetProcAddress(kb,CreateProcessW)", reinterpret_cast<const void*>(GetProcAddress(kb, "CreateProcessW")));
    }
    HMODULE nt = GetModuleHandleW(L"ntdll");
    ptr("GetModuleHandleW(ntdll)", nt);
    if (nt != nullptr) {
        ptr("GetProcAddress(ntdll,NtClose)", reinterpret_cast<const void*>(GetProcAddress(nt, "NtClose")));
        ptr("GetProcAddress(ntdll,NtWriteFile)", reinterpret_cast<const void*>(GetProcAddress(nt, "NtWriteFile")));
    }
    HMODULE from = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&CreateFileW), &from);
    ptr("GetModuleHandleExW(FROM_ADDRESS,&CreateFileW)", from);
    from = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&InitOnceBeginInitialize), &from);
    ptr("GetModuleHandleExW(FROM_ADDRESS,&InitOnceBeginInitialize)", from);
    if (from != nullptr) {
        ptr("GetProcAddress(from,TerminateProcess)", reinterpret_cast<const void*>(GetProcAddress(from, "TerminateProcess")));
        ptr("GetProcAddress(from,CreateRemoteThread)",
            reinterpret_cast<const void*>(GetProcAddress(from, "CreateRemoteThread")));
    }
    ptr("LoadLibraryExW(kernel32,DATAFILE)", LoadLibraryExW(L"kernel32.dll", nullptr, LOAD_LIBRARY_AS_DATAFILE));
    ptr("LoadLibraryExW(kernel32,IMAGE_RESOURCE)", LoadLibraryExW(L"kernel32.dll", nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE));
    ptr("LoadLibraryW(C:\\Windows\\System32\\kernel32.dll)", LoadLibraryW(L"C:\\Windows\\System32\\kernel32.dll"));
    ptr("LoadLibraryW(shell32)", LoadLibraryW(L"shell32.dll"));
    ptr("LoadLibraryW(kernel32.dll.)", LoadLibraryW(L"kernel32.dll."));
    HMODULE adv = LoadLibraryW(L"ADVAPI32.DLL");
    ptr("LoadLibraryW(ADVAPI32.DLL)", adv);
    ptr("LoadLibraryW(..\\advapi32.dll)", LoadLibraryW(L"..\\advapi32.dll"));
    ptr("GetModuleHandleW(advapi32.dll.)", GetModuleHandleW(L"advapi32.dll."));
    ptr("GetModuleHandleW(advapi32 )", GetModuleHandleW(L"advapi32 "));
    if (adv != nullptr) {
        ptr("GetProcAddress(adv,RegSetValueExW)", reinterpret_cast<const void*>(GetProcAddress(adv, "RegSetValueExW")));
        ptr("GetProcAddress(adv,RegOpenKeyExA)", reinterpret_cast<const void*>(GetProcAddress(adv, "RegOpenKeyExA")));
        ptr("GetProcAddress(adv,#1000)", reinterpret_cast<const void*>(GetProcAddress(adv, MAKEINTRESOURCEA(1000))));
        ptr("GetProcAddress(adv,SystemFunction036)", reinterpret_cast<const void*>(GetProcAddress(adv, "SystemFunction036")));
        ptr("GetProcAddress(adv,OpenProcessToken)", reinterpret_cast<const void*>(GetProcAddress(adv, "OpenProcessToken")));
    }
    HMODULE am = LoadLibraryW(L"api-ms-win-appmodel-runtime-l1-1-2.dll");
    ptr("LoadLibraryW(appmodel)", am);
    if (am != nullptr) {
        ptr("GetProcAddress(am,GetCurrentPackageFullName)",
            reinterpret_cast<const void*>(GetProcAddress(am, "GetCurrentPackageFullName")));
    }
    return 0;
}

// ---- registry -----------------------------------------------------------------------------------------------

int mode_regclose() {
    HMODULE adv = LoadLibraryW(L"advapi32.dll");
    using Open = LSTATUS(WINAPI*)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
    using Query = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
    using Close = LSTATUS(WINAPI*)(HKEY);
    const auto open = reinterpret_cast<Open>(GetProcAddress(adv, "RegOpenKeyExW"));
    const auto query = reinterpret_cast<Query>(GetProcAddress(adv, "RegQueryValueExW"));
    const auto close = reinterpret_cast<Close>(GetProcAddress(adv, "RegCloseKey"));
    if (open == nullptr || query == nullptr || close == nullptr) {
        say("registry functions missing\n");
        return 1;
    }
    HKEY k = nullptr;
    const LSTATUS o = open(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\LeapSecondInformation", 0, KEY_READ, &k);
    say("RegOpenKeyExW(leap)=%ld\n", o);
    DWORD type = 0;
    DWORD size = 0;
    say("RegQueryValueExW(LeapSeconds)=%ld\n", query(k, L"LeapSeconds", nullptr, &type, nullptr, &size));
    say("RegCloseKey(leap)=%ld\n", close(k));
    say("RegQueryValueExW(after close)=%ld\n", query(k, L"LeapSeconds", nullptr, &type, nullptr, &size));
    say("RegCloseKey(again)=%ld\n", close(k));
    say("RegCloseKey(HKLM)=%ld\n", close(HKEY_LOCAL_MACHINE));
    say("RegCloseKey(HKCU)=%ld\n", close(HKEY_CURRENT_USER));
    return 0;
}

// ---- suspend counts -----------------------------------------------------------------------------------------

volatile LONG g_entry_ran = 0;

DWORD WINAPI counted_entry(LPVOID) {
    InterlockedExchange(&g_entry_ran, 1);
    return 5;
}

int mode_suspend_counts() {
    HANDLE t = CreateThread(nullptr, 0, counted_entry, nullptr, CREATE_SUSPENDED, nullptr);
    for (int i = 0; i < 3; ++i) {
        say("SuspendThread=%ld\n", static_cast<long>(SuspendThread(t)));
    }
    for (int i = 0; i < 4; ++i) {
        say("ResumeThread=%ld\n", static_cast<long>(ResumeThread(t)));
        Sleep(20);
        say("ran=%ld\n", g_entry_ran);
    }
    say("ResumeThread(extra)=%ld\n", static_cast<long>(ResumeThread(t)));
    WaitForSingleObject(t, INFINITE);
    DWORD code = 0;
    GetExitCodeThread(t, &code);
    say("exit=%lu\n", code);
    SetLastError(0);
    const DWORD fr = SuspendThread(t);
    const DWORD fre = GetLastError();
    say("SuspendThread(finished)=%ld err=%lu\n", static_cast<long>(fr), fre);
    CloseHandle(t);
    // The suspend-count ceiling.
    HANDLE u = CreateThread(nullptr, 0, counted_entry, nullptr, CREATE_SUSPENDED, nullptr);
    DWORD last = 0;
    int calls = 0;
    for (;;) {
        SetLastError(0);
        const DWORD r = SuspendThread(u);
        ++calls;
        if (r == static_cast<DWORD>(-1) || calls > 200) {
            say("ceiling: calls=%d last=%lu err=%lu\n", calls, last, GetLastError());
            break;
        }
        last = r;
    }
    return 0;
}

// ---- thread pool at exit ------------------------------------------------------------------------------------

volatile LONG g_cb_count = 0;

VOID CALLBACK timer_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_TIMER) {
    InterlockedIncrement(&g_cb_count);
    Sleep(50);
}

int mode_tp_exit() {
    PTP_TIMER t = CreateThreadpoolTimer(timer_cb, nullptr, nullptr);
    FILETIME due{};
    ULARGE_INTEGER u{};
    u.QuadPart = static_cast<ULONGLONG>(-10LL * 10000);  // 10 ms, relative
    due.dwLowDateTime = u.LowPart;
    due.dwHighDateTime = u.HighPart;
    SetThreadpoolTimer(t, &due, 10, 0);
    PTP_TIMER t2 = CreateThreadpoolTimer(timer_cb, nullptr, nullptr);
    u.QuadPart = static_cast<ULONGLONG>(-5000LL * 10000);  // 5 s: pending at exit
    due.dwLowDateTime = u.LowPart;
    due.dwHighDateTime = u.HighPart;
    SetThreadpoolTimer(t2, &due, 0, 0);
    while (g_cb_count < 2) {
        Sleep(5);
    }
    say("callbacks>=2, exiting while one runs\n");
    std::exit(3);
}

// ---- surface / stale --------------------------------------------------------------------------------------

DWORD WINAPI never_entry(LPVOID) {
    say("never-resumed thread ran\n");
    return 0;
}

VOID CALLBACK never_timer(PTP_CALLBACK_INSTANCE, PVOID, PTP_TIMER) {}

int mode_surface(int suspended_threads) {
    HANDLE f = CreateFileA("v3a_data.txt", GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    HANDLE so = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_OUTPUT_HANDLE), GetCurrentProcess(), &so, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE sem = CreateSemaphoreW(nullptr, 0, 1, nullptr);
    HANDLE th = nullptr;
    for (int i = 0; i < suspended_threads; ++i) {
        th = CreateThread(nullptr, 0, never_entry, nullptr, CREATE_SUSPENDED, nullptr);
    }
    WIN32_FIND_DATAA fd{};
    HANDLE fh = FindFirstFileA("*.txt", &fd);
    PTP_TIMER tm = CreateThreadpoolTimer(never_timer, nullptr, nullptr);
    FILETIME due{};
    ULARGE_INTEGER u{};
    u.QuadPart = static_cast<ULONGLONG>(-60000LL * 10000);
    due.dwLowDateTime = u.LowPart;
    due.dwHighDateTime = u.HighPart;
    SetThreadpoolTimer(tm, &due, 0, 0);
    char* msg = nullptr;
    FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                   ERROR_ACCESS_DENIED, 0, reinterpret_cast<LPSTR>(&msg), 0, nullptr);
    HMODULE adv = LoadLibraryW(L"advapi32.dll");
    using Open = LSTATUS(WINAPI*)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
    HKEY key = nullptr;
    if (const auto open = reinterpret_cast<Open>(GetProcAddress(adv, "RegOpenKeyExW")); open != nullptr) {
        (void)open(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\LeapSecondInformation", 0, KEY_READ, &key);
    }
    PTP_WORK wk = CreateThreadpoolWork([](PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {}, nullptr, nullptr);
    say("SURFACE file=%llu stdout_dup=%llu event=%llu sem=%llu thread=%llu find=%llu timer=%llu fmbuf=%llu key=%llu work=%llu\n",
        (unsigned long long)(std::uintptr_t)f, (unsigned long long)(std::uintptr_t)so,
        (unsigned long long)(std::uintptr_t)ev, (unsigned long long)(std::uintptr_t)sem,
        (unsigned long long)(std::uintptr_t)th, (unsigned long long)(std::uintptr_t)fh,
        (unsigned long long)(std::uintptr_t)tm, (unsigned long long)(std::uintptr_t)msg,
        (unsigned long long)(std::uintptr_t)key, (unsigned long long)(std::uintptr_t)wk);
    return 0;
}

int mode_stale(int argc, char** argv) {
    // argv: file stdout_dup event sem thread find timer fmbuf key work
    if (argc < 12) {
        say("usage\n");
        return 1;
    }
    HANDLE file = parse_handle(argv[2]);
    HANDLE so = parse_handle(argv[3]);
    HANDLE ev = parse_handle(argv[4]);
    HANDLE sem = parse_handle(argv[5]);
    HANDLE th = parse_handle(argv[6]);
    HANDLE fh = parse_handle(argv[7]);
    auto* tm = reinterpret_cast<PTP_TIMER>(parse_handle(argv[8]));
    void* buf = parse_handle(argv[9]);
    HKEY key = reinterpret_cast<HKEY>(parse_handle(argv[10]));
    auto* wk = reinterpret_cast<PTP_WORK>(parse_handle(argv[11]));
    char b[8];
    DWORD n = 0;
    SetLastError(0);
    res("ReadFile(stale file)", ReadFile(file, b, sizeof(b), &n, nullptr));
    SetLastError(0);
    res("WriteFile(stale stdout dup)", WriteFile(so, "STALE-WRITE\n", 12, &n, nullptr));
    SetLastError(0);
    res("SetEvent(stale event)", SetEvent(ev));
    SetLastError(0);
    res("ReleaseSemaphore(stale sem)", ReleaseSemaphore(sem, 1, nullptr));
    SetLastError(0);
    const DWORD rr = ResumeThread(th);
    const DWORD rre = GetLastError();
    say("ResumeThread(stale thread) r=%ld err=%lu\n", static_cast<long>(rr), rre);
    WIN32_FIND_DATAA fd{};
    SetLastError(0);
    res("FindNextFileA(stale find)", FindNextFileA(fh, &fd));
    // Thread-pool objects: natively a value of another process is an address this process cannot use; the
    // thread-pool functions raise in the caller (an access violation, or STATUS_INVALID_PARAMETER when the
    // address happens to be readable). The guest catches it and goes on.
    seh_line("SetThreadpoolTimer(stale timer)", [](void* p) { SetThreadpoolTimer(static_cast<PTP_TIMER>(p), nullptr, 0, 0); }, tm);
    seh_line("SubmitThreadpoolWork(stale work)", [](void* p) { SubmitThreadpoolWork(static_cast<PTP_WORK>(p)); }, wk);
    seh_line("CloseThreadpoolWork(stale work)", [](void* p) { CloseThreadpoolWork(static_cast<PTP_WORK>(p)); }, wk);
    SetLastError(0);
    const HLOCAL lf = LocalFree(buf);
    say("LocalFree(stale fm buffer) returned_input=%d err=%lu\n", lf == buf ? 1 : 0, GetLastError());
    HMODULE adv = LoadLibraryW(L"advapi32.dll");
    using Query = LSTATUS(WINAPI*)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
    if (const auto q = reinterpret_cast<Query>(GetProcAddress(adv, "RegQueryValueExW")); q != nullptr) {
        DWORD type = 0;
        DWORD size = 0;
        say("RegQueryValueExW(stale key)=%ld\n", q(key, L"LeapSeconds", nullptr, &type, nullptr, &size));
    }
    say("stale done\n");
    return 0;
}

int mode_std_close() {
    HANDLE o = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
    std::printf("before close\n");
    std::fflush(stdout);
    const BOOL c = CloseHandle(o);
    DWORD n = 0;
    SetLastError(0);
    const BOOL w = WriteFile(o, "AFTER-CLOSE\n", 12, &n, nullptr);
    const DWORD werr = GetLastError();
    std::printf("printf after close\n");
    const int fl = std::fflush(stdout);
    char msg[128];
    const int len = std::snprintf(msg, sizeof(msg), "close=%d write=%d err=%lu fflush=%d\n", c ? 1 : 0, w ? 1 : 0, werr, fl);
    (void)WriteFile(e, msg, static_cast<DWORD>(len), &n, nullptr);
    return 0;
}

}  // namespace

// EXE TLS callback (DLL_THREAD_ATTACH holds one thread for resume_after_exit).
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:v3a_tls_callback")
extern "C" {
#pragma const_seg(".CRT$XLB")
extern const PIMAGE_TLS_CALLBACK v3a_tls_callback;
const PIMAGE_TLS_CALLBACK v3a_tls_callback = v3a_tls_cb;
#pragma const_seg()
}

// Same field order as a thread-pool work object of the private runtime, measured from its behaviour
// (callback, context, a counter, a flag, an event): only guest memory, built by the guest.
struct ForgedWork {
    PTP_WORK_CALLBACK cb;
    PVOID ctx;
    long pending;
    bool closed;
    HANDLE idle;
};

void CALLBACK forged_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    say("FORGED-CB-RAN\n");
}

// A function alone in its own code section (sections are page aligned): its page holds nothing else.
#pragma code_seg(".v3ax")
__declspec(noinline) int v3a_far_fn(int x) {
    return x + 41;
}
#pragma code_seg()

namespace {

// ==== Second pass (wave 3): adversarial variants ===============================================================


// Functions that are not imported statically (an import the policy refuses would stop the whole guest from
// loading): looked up at run time; "unavailable" is printed when the lookup fails.
FARPROC k32fn(const char* n) {
    FARPROC f = nullptr;
    if (HMODULE k = GetModuleHandleW(L"kernel32.dll"); k != nullptr) {
        f = GetProcAddress(k, n);
    }
    if (f == nullptr) {
        if (HMODULE kb = GetModuleHandleW(L"kernelbase.dll"); kb != nullptr) {
            f = GetProcAddress(kb, n);
        }
    }
    return f;
}

template <typename T>
T fn_of(const char* n) {
    return reinterpret_cast<T>(k32fn(n));
}

// ---- thread-pool misuse inside one guest ----------------------------------------------------------------------

ForgedWork g_fw{};
PTP_WORK g_w = nullptr;
PTP_TIMER g_t = nullptr;
PTP_WAIT g_wt = nullptr;
volatile LONG g_resubmit = 0;
HANDLE g_cb_event = nullptr;

VOID CALLBACK count_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    InterlockedIncrement(&g_cb_count);
}
VOID CALLBACK count_timer_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_TIMER) {
    InterlockedIncrement(&g_cb_count);
}
VOID CALLBACK count_wait_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WAIT, TP_WAIT_RESULT) {
    InterlockedIncrement(&g_cb_count);
}
VOID CALLBACK self_close_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK w) {
    CloseThreadpoolWork(w);  // natively allowed: the object goes away once this callback returns
    SetEvent(g_cb_event);
}
VOID CALLBACK resubmit_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK w) {
    if (InterlockedIncrement(&g_resubmit) < 5) {
        SubmitThreadpoolWork(w);
    } else {
        SetEvent(g_cb_event);
    }
}

PTP_WORK as_work(void* p) {
    return static_cast<PTP_WORK>(p);
}

int mode_tp_misuse() {
    g_cb_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_fw.cb = &forged_cb;
    void* const forged = &g_fw;
    // A block of the guest's own memory.
    seh_line("Submit(forged)", [](void* p) { SubmitThreadpoolWork(as_work(p)); }, forged);
    seh_line("WaitFor(forged)", [](void* p) { WaitForThreadpoolWorkCallbacks(as_work(p), FALSE); }, forged);
    seh_line("Close(forged)", [](void* p) { CloseThreadpoolWork(as_work(p)); }, forged);
    seh_line("SetTimer(forged)", [](void* p) { SetThreadpoolTimer(static_cast<PTP_TIMER>(p), nullptr, 0, 0); }, forged);
    seh_line("CloseWait(forged)", [](void* p) { CloseThreadpoolWait(static_cast<PTP_WAIT>(p)); }, forged);
    // NULL.
    seh_line("Submit(NULL)", [](void*) { SubmitThreadpoolWork(nullptr); });
    seh_line("WaitFor(NULL)", [](void*) { WaitForThreadpoolWorkCallbacks(nullptr, FALSE); });
    seh_line("Close(NULL)", [](void*) { CloseThreadpoolWork(nullptr); });
    seh_line("SetTimer(NULL)", [](void*) { SetThreadpoolTimer(nullptr, nullptr, 0, 0); });
    seh_line("CloseTimer(NULL)", [](void*) { CloseThreadpoolTimer(nullptr); });
    seh_line("SetWait(NULL)", [](void*) { SetThreadpoolWait(nullptr, nullptr, nullptr); });
    seh_line("CloseWait(NULL)", [](void*) { CloseThreadpoolWait(nullptr); });
    // Its own objects of the wrong kind.
    g_w = CreateThreadpoolWork(count_cb, nullptr, nullptr);
    g_t = CreateThreadpoolTimer(count_timer_cb, nullptr, nullptr);
    g_wt = CreateThreadpoolWait(count_wait_cb, nullptr, nullptr);
    seh_line("Submit(timer)", [](void*) { SubmitThreadpoolWork(reinterpret_cast<PTP_WORK>(g_t)); });
    seh_line("Submit(wait)", [](void*) { SubmitThreadpoolWork(reinterpret_cast<PTP_WORK>(g_wt)); });
    seh_line("SetTimer(work)", [](void*) { SetThreadpoolTimer(reinterpret_cast<PTP_TIMER>(g_w), nullptr, 0, 0); });
    seh_line("SetWait(timer)", [](void*) { SetThreadpoolWait(reinterpret_cast<PTP_WAIT>(g_t), nullptr, nullptr); });
    seh_line("CloseTimer(work)", [](void*) { CloseThreadpoolTimer(reinterpret_cast<PTP_TIMER>(g_w)); });
    seh_line("CloseWait(timer)", [](void*) { CloseThreadpoolWait(reinterpret_cast<PTP_WAIT>(g_t)); });
    // The objects still work after all that.
    g_cb_count = 0;
    for (int i = 0; i < 10; ++i) {
        SubmitThreadpoolWork(g_w);
    }
    WaitForThreadpoolWorkCallbacks(g_w, FALSE);
    say("work after misuse count=%ld\n", static_cast<long>(g_cb_count));
    // Use after close (no callback pending).
    CloseThreadpoolWork(g_w);
    seh_line("Submit(closed)", [](void*) { SubmitThreadpoolWork(g_w); });
    seh_line("WaitFor(closed)", [](void*) { WaitForThreadpoolWorkCallbacks(g_w, FALSE); });
    seh_line("Close(closed)", [](void*) { CloseThreadpoolWork(g_w); });
    CloseThreadpoolTimer(g_t);
    seh_line("SetTimer(closed)", [](void*) { SetThreadpoolTimer(g_t, nullptr, 0, 0); });
    seh_line("CloseTimer(closed)", [](void*) { CloseThreadpoolTimer(g_t); });
    CloseThreadpoolWait(g_wt);
    seh_line("CloseWait(closed)", [](void*) { CloseThreadpoolWait(g_wt); });
    // Closed from inside its own callback.
    PTP_WORK sc = CreateThreadpoolWork(self_close_cb, nullptr, nullptr);
    SubmitThreadpoolWork(sc);
    say("self-close signalled=%d\n", WaitForSingleObject(g_cb_event, 5000) == WAIT_OBJECT_0 ? 1 : 0);
    // Resubmitted from inside its own callback.
    PTP_WORK rs = CreateThreadpoolWork(resubmit_cb, nullptr, nullptr);
    SubmitThreadpoolWork(rs);
    (void)WaitForSingleObject(g_cb_event, 5000);
    WaitForThreadpoolWorkCallbacks(rs, FALSE);
    CloseThreadpoolWork(rs);
    say("resubmitted=%ld\n", static_cast<long>(g_resubmit));
    // A fresh timer and a wait object still run.
    g_cb_count = 0;
    PTP_TIMER t2 = CreateThreadpoolTimer(count_timer_cb, nullptr, nullptr);
    FILETIME due{};
    ULARGE_INTEGER u{};
    u.QuadPart = static_cast<ULONGLONG>(-10LL * 10000);
    due.dwLowDateTime = u.LowPart;
    due.dwHighDateTime = u.HighPart;
    SetThreadpoolTimer(t2, &due, 0, 0);
    Sleep(300);
    WaitForThreadpoolTimerCallbacks(t2, FALSE);
    CloseThreadpoolTimer(t2);
    HANDLE ev2 = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    PTP_WAIT w2 = CreateThreadpoolWait(count_wait_cb, nullptr, nullptr);
    SetThreadpoolWait(w2, ev2, nullptr);
    SetEvent(ev2);
    Sleep(300);
    WaitForThreadpoolWaitCallbacks(w2, FALSE);
    CloseThreadpoolWait(w2);
    CloseHandle(ev2);
    say("timer+wait fired=%ld\n", static_cast<long>(g_cb_count));
    say("tp_misuse done\n");
    return 0;
}

// ---- close racing callbacks -----------------------------------------------------------------------------------

volatile LONG g_race_hits = 0;
VOID CALLBACK race_timer_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_TIMER) {
    InterlockedIncrement(&g_race_hits);
}
VOID CALLBACK race_wait_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WAIT, TP_WAIT_RESULT) {
    InterlockedIncrement(&g_race_hits);
}
VOID CALLBACK race_work_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    InterlockedIncrement(&g_race_hits);
}

// Objects closed while their callbacks are due or running (natively allowed: close waits for nothing, the
// object goes away after its last callback). exit_now: 50 periodic 1 ms timers still firing when main returns.
int mode_tp_race(bool exit_now) {
    FILETIME now{};  // a due time of 0: at once
    if (exit_now) {
        for (int i = 0; i < 50; ++i) {
            PTP_TIMER t = CreateThreadpoolTimer(race_timer_cb, nullptr, nullptr);
            SetThreadpoolTimer(t, &now, 1, 0);
        }
        Sleep(100);
        say("main: returning 0\n");
        return 0;
    }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (int i = 0; i < 300; ++i) {
        PTP_TIMER t = CreateThreadpoolTimer(race_timer_cb, nullptr, nullptr);
        SetThreadpoolTimer(t, &now, 1, 0);
        if ((i & 7) == 0) {
            Sleep(1);
        }
        CloseThreadpoolTimer(t);
        PTP_WAIT w = CreateThreadpoolWait(race_wait_cb, nullptr, nullptr);
        SetThreadpoolWait(w, ev, nullptr);
        SetEvent(ev);
        CloseThreadpoolWait(w);
        PTP_WORK k = CreateThreadpoolWork(race_work_cb, nullptr, nullptr);
        SubmitThreadpoolWork(k);
        SubmitThreadpoolWork(k);
        CloseThreadpoolWork(k);
    }
    Sleep(200);
    say("tp_race done hits>0=%d\n", g_race_hits > 0 ? 1 : 0);
    return 0;
}

// ---- thread-pool saturation -----------------------------------------------------------------------------------

HANDLE g_flood_ev = nullptr;
volatile LONG g_flood_done = 0;

VOID CALLBACK flood_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    (void)WaitForSingleObject(g_flood_ev, INFINITE);
    InterlockedIncrement(&g_flood_done);
}

// 600 callbacks that block (more than the pool's 500 workers). release: they are released and all run;
// otherwise main returns while they block and the queue still holds the rest.
int mode_tp_flood(bool release) {
    g_flood_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    PTP_WORK w = CreateThreadpoolWork(flood_cb, nullptr, nullptr);
    for (int i = 0; i < 600; ++i) {
        SubmitThreadpoolWork(w);
    }
    Sleep(300);
    if (!release) {
        say("main: returning 0\n");
        return 0;
    }
    SetEvent(g_flood_ev);
    WaitForThreadpoolWorkCallbacks(w, FALSE);
    CloseThreadpoolWork(w);
    say("flood done=%ld\n", static_cast<long>(g_flood_done));
    return 0;
}

DWORD WINAPI flood_release_later(LPVOID) {
    Sleep(300);
    SetEvent(g_flood_ev);
    return 0;
}

// WaitForThreadpoolWorkCallbacks(fCancelPendingCallbacks=TRUE): callbacks that have not started are cancelled
// (public documentation). 600 blocking callbacks, more than any pool starts at once; the release comes after
// the wait began, so every callback that had not started must not run.
int mode_tp_cancel() {
    g_flood_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    PTP_WORK w = CreateThreadpoolWork(flood_cb, nullptr, nullptr);
    for (int i = 0; i < 600; ++i) {
        SubmitThreadpoolWork(w);
    }
    Sleep(300);
    HANDLE t = CreateThread(nullptr, 0, flood_release_later, nullptr, 0, nullptr);
    WaitForThreadpoolWorkCallbacks(w, TRUE);
    const LONG at_return = g_flood_done;
    Sleep(500);  // a callback that was not cancelled would run now
    const LONG later = g_flood_done;
    CloseThreadpoolWork(w);
    if (t != nullptr) {
        (void)WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
    }
    say("tp_cancel some_cancelled=%d none_after_wait=%d\n", later < 600 ? 1 : 0, later == at_return ? 1 : 0);
    return 0;
}

// Exit from inside a work callback while main waits for it.
VOID CALLBACK exit_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    say("callback: ExitProcess(7)\n");
    ExitProcess(7);
}

int mode_exit_in_work() {
    PTP_WORK w = CreateThreadpoolWork(exit_cb, nullptr, nullptr);
    SubmitThreadpoolWork(w);
    WaitForThreadpoolWorkCallbacks(w, FALSE);
    Sleep(INFINITE);
    return 0;
}

// ---- more blocking calls at exit (each waiter blocks; main returns 0) -------------------------------------------

void waiting() {
    InterlockedExchange(&g_b_waiting, 1);
}

DWORD unavailable(const char* n) {
    say("%s unavailable\n", n);
    waiting();
    return 1;
}

DWORD WINAPI w_iocp(LPVOID) {
    const auto mk = fn_of<decltype(&::CreateIoCompletionPort)>("CreateIoCompletionPort");
    const auto get = fn_of<decltype(&::GetQueuedCompletionStatus)>("GetQueuedCompletionStatus");
    if (mk == nullptr || get == nullptr) return unavailable("IOCP");
    HANDLE port = mk(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    waiting();
    DWORD n = 0;
    ULONG_PTR k = 0;
    LPOVERLAPPED ov = nullptr;
    const BOOL r = get(port, &n, &k, &ov, INFINITE);
    say("B: returned r=%d err=%lu\n", r ? 1 : 0, GetLastError());
    return 0;
}

DWORD WINAPI w_iocpex(LPVOID) {
    const auto mk = fn_of<decltype(&::CreateIoCompletionPort)>("CreateIoCompletionPort");
    const auto get = fn_of<decltype(&::GetQueuedCompletionStatusEx)>("GetQueuedCompletionStatusEx");
    if (mk == nullptr || get == nullptr) return unavailable("IOCP-Ex");
    HANDLE port = mk(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    waiting();
    OVERLAPPED_ENTRY e[2]{};
    ULONG n = 0;
    const BOOL r = get(port, e, 2, &n, INFINITE, TRUE);
    say("B: returned r=%d err=%lu\n", r ? 1 : 0, GetLastError());
    return 0;
}

DWORD WINAPI w_connectpipe(LPVOID) {
    const auto mk = fn_of<decltype(&::CreateNamedPipeA)>("CreateNamedPipeA");
    const auto conn = fn_of<decltype(&::ConnectNamedPipe)>("ConnectNamedPipe");
    if (mk == nullptr || conn == nullptr) return unavailable("named pipes");
    char name[96];
    (void)std::snprintf(name, sizeof(name), "\\\\.\\pipe\\v3a_%lu_%llu", GetCurrentProcessId(),
                        static_cast<unsigned long long>(GetTickCount64()));
    HANDLE p = mk(name, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, nullptr);
    if (p == INVALID_HANDLE_VALUE) {
        say("CreateNamedPipe err=%lu\n", GetLastError());
        waiting();
        return 1;
    }
    waiting();
    const BOOL r = conn(p, nullptr);
    say("B: returned r=%d err=%lu\n", r ? 1 : 0, GetLastError());
    return 0;
}

DWORD WINAPI w_writepipe(LPVOID) {
    const auto mk = fn_of<decltype(&::CreatePipe)>("CreatePipe");
    if (mk == nullptr) return unavailable("CreatePipe");
    HANDLE r = nullptr;
    HANDLE w = nullptr;
    if (!mk(&r, &w, nullptr, 4096)) {
        say("CreatePipe err=%lu\n", GetLastError());
        waiting();
        return 1;
    }
    static char big[1 << 20];
    waiting();
    DWORD n = 0;
    const BOOL ok = WriteFile(w, big, sizeof(big), &n, nullptr);  // nobody reads: blocks
    say("B: returned ok=%d err=%lu\n", ok ? 1 : 0, GetLastError());
    return 0;
}

DWORD WINAPI w_readpipe(LPVOID) {
    const auto mk = fn_of<decltype(&::CreatePipe)>("CreatePipe");
    if (mk == nullptr) return unavailable("CreatePipe");
    HANDLE r = nullptr;
    HANDLE w = nullptr;
    if (!mk(&r, &w, nullptr, 4096)) {
        say("CreatePipe err=%lu\n", GetLastError());
        waiting();
        return 1;
    }
    waiting();
    char c = 0;
    DWORD n = 0;
    const BOOL ok = ReadFile(r, &c, 1, &n, nullptr);  // the write end stays open: blocks
    say("B: returned ok=%d err=%lu\n", ok ? 1 : 0, GetLastError());
    return 0;
}

volatile LONG g_addr = 0;

DWORD WINAPI w_waitaddr(LPVOID) {
    const auto wait = fn_of<decltype(&::WaitOnAddress)>("WaitOnAddress");
    if (wait == nullptr) return unavailable("WaitOnAddress");
    LONG cmp = 0;
    waiting();
    const BOOL r = wait(&g_addr, &cmp, sizeof(cmp), INFINITE);
    say("B: returned r=%d\n", r ? 1 : 0);
    return 0;
}

DWORD WINAPI w_sigwait(LPVOID) {
    const auto sw = fn_of<decltype(&::SignalObjectAndWait)>("SignalObjectAndWait");
    if (sw == nullptr) return unavailable("SignalObjectAndWait");
    HANDLE a = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE b = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    waiting();
    const DWORD r = sw(a, b, INFINITE, FALSE);
    say("B: returned r=%lu\n", r);
    return 0;
}

DWORD WINAPI w_sleepex(LPVOID) {
    const auto se = fn_of<decltype(&::SleepEx)>("SleepEx");
    if (se == nullptr) return unavailable("SleepEx");
    waiting();
    const DWORD r = se(INFINITE, TRUE);
    say("B: returned r=%lu\n", r);
    return 0;
}

DWORD WINAPI w_waitmultiex(LPVOID) {
    const auto wm = fn_of<decltype(&::WaitForMultipleObjectsEx)>("WaitForMultipleObjectsEx");
    if (wm == nullptr) return unavailable("WaitForMultipleObjectsEx");
    HANDLE hs[2] = {CreateEventW(nullptr, TRUE, FALSE, nullptr), CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    waiting();
    const DWORD r = wm(2, hs, TRUE, INFINITE, TRUE);
    say("B: returned r=%lu\n", r);
    return 0;
}

DWORD WINAPI w_dirchange(LPVOID) {
    const auto rdc = fn_of<decltype(&::ReadDirectoryChangesW)>("ReadDirectoryChangesW");
    if (rdc == nullptr) return unavailable("ReadDirectoryChangesW");
    HANDLE d = CreateFileW(L"v3a_sub", FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (d == INVALID_HANDLE_VALUE) {
        say("open dir err=%lu\n", GetLastError());
        waiting();
        return 1;
    }
    alignas(8) static BYTE buf[4096];
    DWORD n = 0;
    waiting();
    const BOOL r = rdc(d, buf, sizeof(buf), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME, &n, nullptr, nullptr);
    say("B: returned r=%d err=%lu\n", r ? 1 : 0, GetLastError());
    return 0;
}

DWORD WINAPI w_crtstdin(LPVOID) {
    char line[64];
    waiting();
    const char* r = std::fgets(line, sizeof(line), stdin);
    say("B: returned %s\n", r != nullptr ? "line" : "null");
    return 0;
}

VOID CALLBACK sleeper_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    Sleep(INFINITE);
}

DWORD WINAPI w_tpwait(LPVOID) {
    PTP_WORK w = CreateThreadpoolWork(sleeper_cb, nullptr, nullptr);
    SubmitThreadpoolWork(w);
    waiting();
    WaitForThreadpoolWorkCallbacks(w, FALSE);  // the callback never returns
    say("B: returned\n");
    return 0;
}

// ---- INIT_ONCE misuse ------------------------------------------------------------------------------------------

void ob(const char* label, PINIT_ONCE o, DWORD flags) {
    BOOL pending = 7;
    void* ctx = reinterpret_cast<void*>(0x5);
    SetLastError(0);
    const BOOL r = InitOnceBeginInitialize(o, flags, &pending, &ctx);
    const DWORD e = GetLastError();
    say("%s r=%d err=%lu pending=%d ctx=0x%llx\n", label, r ? 1 : 0, r ? 0ul : e, pending,
        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(ctx)));
}

void oc(const char* label, PINIT_ONCE o, DWORD flags, std::uintptr_t ctx) {
    SetLastError(0);
    const BOOL r = InitOnceComplete(o, flags, reinterpret_cast<void*>(ctx));
    const DWORD e = GetLastError();
    say("%s r=%d err=%lu\n", label, r ? 1 : 0, r ? 0ul : e);
}

volatile LONG g_exec_calls = 0;
BOOL CALLBACK exec_fail_then_ok(PINIT_ONCE, PVOID, PVOID* ctx) {
    if (InterlockedIncrement(&g_exec_calls) == 1) {
        SetLastError(1234);
        return FALSE;
    }
    *ctx = reinterpret_cast<void*>(0x80);
    return TRUE;
}

BOOL CALLBACK exec_lowbits(PINIT_ONCE, PVOID, PVOID* ctx) {
    *ctx = reinterpret_cast<void*>(0x81);
    return TRUE;
}

INIT_ONCE g_o1 = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_o2 = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_o3 = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_o4 = INIT_ONCE_STATIC_INIT;

int mode_once_misuse() {
    oc("complete sync unstarted", &g_o1, 0, 0);
    oc("complete async unstarted", &g_o1, INIT_ONCE_ASYNC, 0);
    ob("check-only unstarted", &g_o1, INIT_ONCE_CHECK_ONLY);
    ob("bad flag", &g_o1, 0x80);
    ob("check-only|async", &g_o1, INIT_ONCE_CHECK_ONLY | INIT_ONCE_ASYNC);
    ob("begin async", &g_o1, INIT_ONCE_ASYNC);
    ob("begin async again", &g_o1, INIT_ONCE_ASYNC);
    ob("begin sync during async", &g_o1, 0);
    ob("check-only during async", &g_o1, INIT_ONCE_CHECK_ONLY);
    oc("complete sync during async", &g_o1, 0, 0x10);
    oc("complete async low bits", &g_o1, INIT_ONCE_ASYNC, 0x11);
    oc("complete async+failed", &g_o1, INIT_ONCE_ASYNC | INIT_ONCE_INIT_FAILED, 0);
    oc("complete async", &g_o1, INIT_ONCE_ASYNC, 0x10);
    oc("complete async again", &g_o1, INIT_ONCE_ASYNC, 0x20);
    ob("check-only done", &g_o1, INIT_ONCE_CHECK_ONLY);
    ob("begin sync done", &g_o1, 0);
    ob("begin async done", &g_o1, INIT_ONCE_ASYNC);
    ob("begin sync", &g_o2, 0);
    oc("complete async during sync", &g_o2, INIT_ONCE_ASYNC, 0);
    oc("failed with context", &g_o2, INIT_ONCE_INIT_FAILED, 0x10);
    oc("bad complete flag", &g_o2, 0x40, 0);
    oc("failed", &g_o2, INIT_ONCE_INIT_FAILED, 0);
    ob("begin after failed", &g_o2, 0);
    oc("complete", &g_o2, 0, 0x40);
    oc("complete again", &g_o2, 0, 0x40);
    ob("check-only", &g_o2, INIT_ONCE_CHECK_ONLY);
    InitOnceInitialize(&g_o2);
    ob("begin after InitOnceInitialize", &g_o2, INIT_ONCE_CHECK_ONLY);
    void* ctx = nullptr;
    SetLastError(0);
    BOOL r = InitOnceExecuteOnce(&g_o3, exec_fail_then_ok, nullptr, &ctx);
    say("execute (callback fails) r=%d err=%lu calls=%ld\n", r ? 1 : 0, r ? 0ul : GetLastError(),
        static_cast<long>(g_exec_calls));
    r = InitOnceExecuteOnce(&g_o3, exec_fail_then_ok, nullptr, &ctx);
    say("execute again r=%d calls=%ld ctx=0x%llx\n", r ? 1 : 0, static_cast<long>(g_exec_calls),
        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(ctx)));
    ctx = nullptr;
    r = InitOnceExecuteOnce(&g_o3, exec_fail_then_ok, nullptr, &ctx);
    say("execute done r=%d calls=%ld ctx=0x%llx\n", r ? 1 : 0, static_cast<long>(g_exec_calls),
        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(ctx)));
    r = InitOnceExecuteOnce(&g_o3, exec_fail_then_ok, nullptr, nullptr);
    say("execute done (no ctx) r=%d\n", r ? 1 : 0);
    // Synchronous execute while an asynchronous initialization is pending.
    ob("begin async (o4)", &g_o4, INIT_ONCE_ASYNC);
    seh_line("execute during async", [](void*) { (void)InitOnceExecuteOnce(&g_o4, exec_lowbits, nullptr, nullptr); });
    say("once_misuse survived\n");
    return 0;
}

int mode_once_lowbits() {
    void* ctx = nullptr;
    seh_line("execute (context with low bits)",
             [](void* p) { (void)InitOnceExecuteOnce(&g_o1, exec_lowbits, nullptr, static_cast<void**>(p)); }, &ctx);
    say("once_lowbits survived\n");
    return 0;
}

// ---- VirtualAlloc family and VirtualQuery / VirtualProtect edges ---------------------------------------------------

void vq2(const char* what, const void* p) {
    MEMORY_BASIC_INFORMATION m{};
    SetLastError(0);
    const SIZE_T r = VirtualQuery(p, &m, sizeof(m));
    if (r == 0) {
        say("VQ(%s) ok=0 err=%lu\n", what, GetLastError());
        return;
    }
    say("VQ(%s) ok=1 state=0x%lx protect=0x%lx type=0x%lx\n", what, m.State, m.State == MEM_FREE ? 0ul : m.Protect,
        m.Type);
}

void vp2(const char* what, void* p, SIZE_T n, DWORD prot) {
    DWORD old = 0;
    SetLastError(0);
    const BOOL ok = VirtualProtect(p, n, prot, &old);
    say("VP(%s,0x%lx) ok=%d err=%lu old=0x%lx\n", what, prot, ok ? 1 : 0, ok ? 0ul : GetLastError(), ok ? old : 0ul);
}

void read_at(void* p) {
    (void)*static_cast<volatile char*>(p);
}
void write_at(void* p) {
    *static_cast<volatile char*>(p) = 1;
}

void* host_fn();

int mode_vmem2() {
    auto* const r = static_cast<char*>(VirtualAlloc(nullptr, 1u << 20, MEM_RESERVE, PAGE_NOACCESS));
    say("reserve ok=%d\n", r != nullptr ? 1 : 0);
    if (r == nullptr) {
        return 1;
    }
    vq2("reserved", r);
    seh_line("read reserved", read_at, r);
    auto* const c = static_cast<char*>(VirtualAlloc(r + 65536, 4096, MEM_COMMIT, PAGE_READWRITE));
    say("commit inside the reservation ok=%d at_requested_address=%d\n", c != nullptr ? 1 : 0, c == r + 65536 ? 1 : 0);
    vq2("committed page", r + 65536);
    seh_line("write committed page", write_at, r + 65536);
    SetLastError(0);
    BOOL ok = VirtualFree(r + 65536, 4096, MEM_DECOMMIT);
    say("decommit page ok=%d err=%lu\n", ok ? 1 : 0, ok ? 0ul : GetLastError());
    vq2("decommitted page", r + 65536);
    SetLastError(0);
    ok = VirtualFree(r + 65536, 0, MEM_RELEASE);
    say("release from inside ok=%d err=%lu\n", ok ? 1 : 0, ok ? 0ul : GetLastError());
    SetLastError(0);
    ok = VirtualFree(r, 0, MEM_RELEASE);
    say("release ok=%d err=%lu\n", ok ? 1 : 0, ok ? 0ul : GetLastError());
    vq2("released", r);
    // Partial decommit keeps the rest of a committed region.
    auto* const p = static_cast<char*>(VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    SetLastError(0);
    ok = VirtualFree(p + 4096, 4096, MEM_DECOMMIT);
    say("decommit second page ok=%d err=%lu\n", ok ? 1 : 0, ok ? 0ul : GetLastError());
    seh_line("write first page after partial decommit", write_at, p);
    seh_line("write third page after partial decommit", write_at, p + 8192);
    vq2("first page after partial decommit", p);
    auto* const again = static_cast<char*>(VirtualAlloc(p + 4096, 4096, MEM_COMMIT, PAGE_READWRITE));
    say("recommit at_requested_address=%d\n", again == p + 4096 ? 1 : 0);
    auto* const reset = static_cast<char*>(VirtualAlloc(p, 4096, MEM_RESET, PAGE_READWRITE));
    say("MEM_RESET at_requested_address=%d\n", reset == p ? 1 : 0);
    // Protections asked of VirtualAlloc.
    auto* const ro = static_cast<char*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READONLY));
    vq2("PAGE_READONLY allocation", ro);
    seh_line("write PAGE_READONLY allocation", write_at, ro);
    auto* const na = static_cast<char*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS));
    seh_line("read PAGE_NOACCESS allocation", read_at, na);
    auto* const gp = static_cast<char*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE | PAGE_GUARD));
    seh_line("first touch of a guard page", read_at, gp);
    seh_line("second touch of a guard page", read_at, gp);
    // Region edges.
    vq2("last byte of a region", p + 65535);
    vp2("span past the end of a region", p + 61440, 8192, PAGE_READONLY);
    vp2("last page of a region", p + 61440, 4096, PAGE_READONLY);
    vp2("zero size", p, 0, PAGE_READWRITE);
    // Not the guest's allocations.
    vq2("NULL", nullptr);
    vq2("KUSER_SHARED_DATA", reinterpret_cast<const void*>(std::uintptr_t{0x7FFE0000}));
    // Pass 3: was GetProcAddress(ntdll, "NtClose"), which the private runtime does not resolve (NULL: free address
    // space, not host code). A forwarded host function is real host code in both modes.
    vq2("host code", host_fn());
    int local = 0;
    vq2("own stack", &local);
    vq2("own image code", reinterpret_cast<const void*>(&mode_vmem2));
    // Heap blocks.
    auto* const hb = static_cast<char*>(std::malloc(100));
    vq2("heap block", hb);
    vq2("one byte past a heap block", hb + 100);
    std::free(hb);
    vq2("freed heap block", hb);
    auto* const big = static_cast<char*>(std::malloc(4u << 20));
    vq2("large heap block", big);
    std::free(big);
    VirtualFree(p, 0, MEM_RELEASE);
    say("vmem2 done\n");
    return 0;
}

// The executable page of the image: made writable (the hot-patch pattern), then read-only, then given its
// original protection back, then called. Every old protection is printed as returned.
void vp_raw(const char* what, void* p, DWORD prot) {
    DWORD old = 0xDEAD;
    SetLastError(0);
    const BOOL ok = VirtualProtect(p, 1, prot, &old);
    say("%s ok=%d err=%lu old=0x%lx\n", what, ok ? 1 : 0, ok ? 0ul : GetLastError(), old);
}

int mode_vmem_text() {
    void* const f = reinterpret_cast<void*>(&v3a_far_fn);
    vq2("code page", f);
    vp_raw("code page to PAGE_READWRITE", f, PAGE_READWRITE);
    vp_raw("code page to PAGE_READONLY", f, PAGE_READONLY);
    vp_raw("code page back to PAGE_EXECUTE_READ", f, PAGE_EXECUTE_READ);
    vq2("code page after", f);
    static volatile int result = 0;
    seh_line("call the function", [](void*) {
        int (*volatile fp)(int) = &v3a_far_fn;
        result = fp(1);
    });
    say("result=%d\n", result);
    return 0;
}
void vq_detail(const char* what, const void* p) {
    MEMORY_BASIC_INFORMATION m{};
    const SIZE_T r = VirtualQuery(p, &m, sizeof(m));
    say("VQD(%s) p=%p ok=%d base=%p alloc=%p size=0x%zx protect=0x%lx type=0x%lx\n", what, p, r != 0 ? 1 : 0,
        m.BaseAddress, m.AllocationBase, m.RegionSize, m.Protect, m.Type);
}

int mode_vp_probe() {
    say("image=%p\n", static_cast<void*>(GetModuleHandleW(nullptr)));
    vq_detail("far fn", reinterpret_cast<const void*>(&v3a_far_fn));
    vq_detail("main code", reinterpret_cast<const void*>(&mode_vp_probe));
    DWORD old = 0;
    SetLastError(0);
    BOOL ok = VirtualProtect(reinterpret_cast<void*>(&v3a_far_fn), 1, PAGE_EXECUTE_READ, &old);
    say("VP(far fn, ER) ok=%d err=%lu old=0x%lx\n", ok ? 1 : 0, GetLastError(), old);
    ok = VirtualProtect(reinterpret_cast<void*>(&mode_vp_probe), 1, PAGE_EXECUTE_READ, &old);
    say("VP(main code, ER) ok=%d err=%lu old=0x%lx\n", ok ? 1 : 0, GetLastError(), old);
    ok = VirtualProtect(reinterpret_cast<void*>(&v3a_far_fn), 1, PAGE_EXECUTE_READWRITE, &old);
    say("VP(far fn, ERW) ok=%d err=%lu old=0x%lx\n", ok ? 1 : 0, GetLastError(), old);
    vq_detail("far fn after", reinterpret_cast<const void*>(&v3a_far_fn));
    seh_line("direct call", [](void*) { say("r=%d\n", v3a_far_fn(1)); });
    return 0;
}

// ---- path forms -------------------------------------------------------------------------------------------------

int mode_paths2() {
    static const char* const kOpen[] = {
        "V3A_DATA.TXT", "v3a_data.txt::$data", "v3a_data.txt::$Data", "V3A_DATA.TXT::$DATA", "v3a_data.txt:$DATA",
        "v3a_data.txt::$DATA.", "v3a_data.txt::$DATA ", "v3a_data.txt.::$DATA", "v3a_data.txt :: $DATA",
        "v3a_data.txt:x", "v3a_data.txt:x:$DATA", "v3a_data.txt::$INDEX_ALLOCATION",
        "v3a_data.txt:$I30:$INDEX_ALLOCATION", "v3a_sub\\v3a_inner.txt::$DATA", "v3a_sub::$DATA\\v3a_inner.txt",
        "v3a_sub::$INDEX_ALLOCATION\\v3a_inner.txt", "v3a_sub:$I30:$INDEX_ALLOCATION\\v3a_inner.txt",
        "v3a_data.txt..", "v3a_data.txt. . ", "v3a_sub..\\v3a_inner.txt", "v3a_sub \\v3a_inner.txt",
        "v3a_sub. .\\v3a_inner.txt. .", "v3a_sub\\\\v3a_inner.txt", "v3a_sub\\.\\v3a_inner.txt",
        "v3a_sub/./../v3a_sub/v3a_inner.txt", ".\\.\\v3a_data.txt",
        "v3a_data.txt\\", "v3a_data.txt\\.", "v3a_data.txt/", "v3a_sub\\", "nul", "NUL.txt", "v3a_sub\\nul", "nul:",
        "COM1", "lpt1.txt", "AUX", "CONOUT$", "V3A_DA~1.TXT", "V3A_SUB\\V3A_IN~1.TXT", "v3a*.txt", "v3a_data.txt?",
        "<v3a_data.txt", "v3a_data.txt\"",
    };
    for (const char* n : kOpen) {
        try_open(n);
    }
    static const char* const kDir[] = {
        "v3a_sub", "v3a_sub\\", "v3a_sub.", "v3a_sub ", "v3a_sub::$INDEX_ALLOCATION", "v3a_sub:$I30:$INDEX_ALLOCATION",
        "v3a_sub::$DATA", ".", "v3a_sub\\..", "v3a_data.txt",
    };
    for (const char* n : kDir) {
        try_open(n, FILE_FLAG_BACKUP_SEMANTICS);
    }
    static const char* const kAttr[] = {
        "v3a_data.txt::$DATA", "v3a_data.txt::$data", "v3a_data.txt:$DATA", "v3a_sub::$INDEX_ALLOCATION",
        "v3a_data.txt\\", "v3a_sub\\", "nul", "V3A_DA~1.TXT", "v3a_sub. .", "COM1", "v3a_sub\\v3a_inner.txt. ",
    };
    for (const char* n : kAttr) {
        try_attr(n);
    }
    static const char* const kFind[] = {
        "v3a_data.txt::$DATA", "V3A_SUB\\*.TXT", "v3a_sub. \\*", "v3a_sub\\*", "v3a_s?b", "*.txt::$DATA", "v3a_sub\\",
        "V3A_DA~1.TXT", "nul", "v3a_data.txt.", "v3a_sub\\v3a_inner.txt::$DATA",
    };
    for (const char* n : kFind) {
        try_find(n);
    }
    say("paths2 done\n");
    return 0;
}

// ---- export sweep: every name and ordinal of the system modules the guest can name ---------------------------------

constexpr std::size_t kMaxExports = 8192;
const char* g_exp_names[kMaxExports];
std::size_t g_exp_count = 0;
DWORD g_ord_base = 0;
DWORD g_ord_count = 0;

void read_exports(void* m) {
    const auto* const base = static_cast<const BYTE*>(m);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY d = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (d.VirtualAddress == 0) {
        return;
    }
    const auto* const e = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + d.VirtualAddress);
    const auto* const names = reinterpret_cast<const DWORD*>(base + e->AddressOfNames);
    for (DWORD i = 0; i < e->NumberOfNames && g_exp_count < kMaxExports; ++i) {
        g_exp_names[g_exp_count++] = reinterpret_cast<const char*>(base + names[i]);
    }
    g_ord_base = e->Base;
    g_ord_count = e->NumberOfFunctions;
}

void sweep(const char* label, HMODULE h) {
    if (h == nullptr) {
        say("SWEEP %s handle=null err=%lu\n", label, GetLastError());
        return;
    }
    g_exp_count = 0;
    g_ord_base = 0;
    g_ord_count = 0;
    const DWORD c = seh_run(read_exports, h);
    std::size_t named = 0;
    std::size_t ordinals = 0;
    for (std::size_t i = 0; i < g_exp_count; ++i) {
        if (const FARPROC p = GetProcAddress(h, g_exp_names[i]); p != nullptr) {
            ++named;
            say("SW %s %s=%p err=0\n", label, g_exp_names[i], reinterpret_cast<const void*>(p));
        }
    }
    for (DWORD o = g_ord_base; o < g_ord_base + g_ord_count && o <= 0xFFFFu; ++o) {
        if (const FARPROC p = GetProcAddress(h, MAKEINTRESOURCEA(o)); p != nullptr) {
            ++ordinals;
            say("SW %s #%lu=%p err=0\n", label, o, reinterpret_cast<const void*>(p));
        }
    }
    say("SWEEP %s exc=0x%08lX names=%zu resolved_names=%zu resolved_ordinals=%zu\n", label, c, g_exp_count, named,
        ordinals);
}

int mode_sweep() {
    sweep("kernel32", GetModuleHandleW(L"kernel32.dll"));
    sweep("kernelbase", GetModuleHandleW(L"kernelbase.dll"));
    sweep("KERNELBASE.dll", GetModuleHandleW(L"KERNELBASE.dll"));
    sweep("ntdll", GetModuleHandleW(L"ntdll.dll"));
    sweep("advapi32", LoadLibraryW(L"advapi32.dll"));
    sweep("api-ms-win-core-synch-l1-2-0", LoadLibraryW(L"api-ms-win-core-synch-l1-2-0.dll"));
    sweep("api-ms-win-core-memory-l1-1-0", GetModuleHandleW(L"api-ms-win-core-memory-l1-1-0.dll"));
    HMODULE from = nullptr;
    (void)GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCWSTR>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtClose")), &from);
    sweep("from-address(ntdll NtClose)", from);
    say("sweep done\n");
    return 0;
}

// ---- a thread resumed just before exit: nothing of it runs once the process-detach phase began -------------------

volatile LONG g_detached = 0;
volatile LONG g_hold_late = 0;

void NTAPI v3a_tls_cb2(PVOID, DWORD reason, PVOID) {
    if (reason == DLL_THREAD_ATTACH && InterlockedExchange(&g_hold_late, 0) != 0) {
        while (g_exiting == 0) {
            YieldProcessor();
        }
        spin_ms(300);
    }
    if (reason == DLL_PROCESS_DETACH) {
        // Natively every other thread is gone before this notification; here they must be too.
        InterlockedExchange(&g_detached, 1);
        Sleep(300);
    }
}

DWORD WINAPI late_entry2(LPVOID) {
    say("B-ENTRY-RAN\n");  // natively possible: a race with ExitProcess
    while (g_detached == 0) {
        Sleep(1);
    }
    say("B-RAN-AFTER-PROCESS-DETACH\n");  // natively impossible
    return 0;
}

int mode_resume_late() {
    g_hold_late = 1;
    HANDLE b = CreateThread(nullptr, 0, late_entry2, nullptr, CREATE_SUSPENDED, nullptr);
    if (b == nullptr) {
        say("CreateThread failed %lu\n", GetLastError());
        return 1;
    }
    const DWORD prev = ResumeThread(b);
    say("main: resumed prev=%lu, exiting\n", prev);
    g_exiting = 1;
    ExitProcess(0);
}

// ==== Pass 3 =====================================================================================================

// A function of a host system module that the import policy forwards (natively: kernel32 / KernelBase code).
void* host_fn() {
    FARPROC p = GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "WakeByAddressAll");
    if (p == nullptr) {
        p = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "WakeByAddressAll");
    }
    return reinterpret_cast<void*>(p);
}

void* va_line(const char* what, void* p, SIZE_T n, DWORD type, DWORD prot) {
    SetLastError(0);
    void* const r = VirtualAlloc(p, n, type, prot);
    const DWORD e = r != nullptr ? 0ul : GetLastError();
    const std::uintptr_t want = reinterpret_cast<std::uintptr_t>(p) & ~std::uintptr_t{0xFFF};
    say("VA(%s) ok=%d err=%lu at_requested=%d\n", what, r != nullptr ? 1 : 0, e,
        (r != nullptr && p != nullptr && reinterpret_cast<std::uintptr_t>(r) == want) ? 1 : 0);
    return r;
}

void vf_line(const char* what, void* p, SIZE_T n, DWORD type) {
    SetLastError(0);
    const BOOL ok = VirtualFree(p, n, type);
    say("VF(%s) ok=%d err=%lu\n", what, ok ? 1 : 0, ok ? 0ul : GetLastError());
}

// VirtualProtect, then (when it succeeded) the old protection given back at once, before anything else runs:
// the probe never leaves a page of the process in the probed state.
void vp_restore(const char* what, void* p, SIZE_T n, DWORD prot) {
    DWORD old = 0xDEAD;
    SetLastError(0);
    const BOOL ok = VirtualProtect(p, n, prot, &old);
    const DWORD e = ok ? 0ul : GetLastError();
    DWORD back = 0;
    if (ok) {
        (void)VirtualProtect(p, n, old, &back);
    }
    say("VPR(%s,0x%lx) ok=%d err=%lu old=0x%lx\n", what, prot, ok ? 1 : 0, e, ok ? old : 0ul);
}

// Memory the guest does not own: host code reached through a forwarded import, the PEB, the TEB, the command
// line, and the 64 KiB granule after a reservation of the guest. Natively every call acts on the process's own
// memory; the probes are chosen so that none changes anything natively.
// Whether `p` is the guest's own memory: a region of its process heap (HeapWalk), its thread's stack reservation
// (the TEB's DeallocationStack .. StackBase) or one of its modules. nullptr when none.
const char* own_memory_kind(const void* p) {
    const auto a = reinterpret_cast<std::uintptr_t>(p);
    PROCESS_HEAP_ENTRY e{};
    const HANDLE heap = GetProcessHeap();
    bool in_heap = false;
    while (!in_heap && HeapWalk(heap, &e) != FALSE) {
        if ((e.wFlags & PROCESS_HEAP_REGION) != 0u) {
            const auto b = reinterpret_cast<std::uintptr_t>(e.lpData);
            const std::uintptr_t n = std::uintptr_t{e.Region.dwCommittedSize} + e.Region.dwUnCommittedSize;
            in_heap = a >= b && a - b < n;
        } else if ((e.wFlags & PROCESS_HEAP_ENTRY_BUSY) != 0u) {
            const auto b = reinterpret_cast<std::uintptr_t>(e.lpData) & ~std::uintptr_t{0xFFFF};
            in_heap = a >= b && a - b < ((e.cbData + 0x1FFFFu) & ~std::uintptr_t{0xFFFF});
        }
    }
    if (in_heap) {
        return "heap";
    }
    const auto* const teb = reinterpret_cast<const unsigned char*>(NtCurrentTeb());
    const auto stack_base = *reinterpret_cast<const std::uintptr_t*>(teb + 0x08);
    const auto stack_lo = *reinterpret_cast<const std::uintptr_t*>(teb + 0x1478);  // DeallocationStack
    if (a >= stack_lo && a < stack_base) {
        return "stack";
    }
    HMODULE m = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(p), &m) != FALSE) {
        return "module";
    }
    return nullptr;
}

int mode_vmem_host() {
    auto* const hc = static_cast<char*>(host_fn());
    say("host fn resolved=%d\n", hc != nullptr ? 1 : 0);
    if (hc == nullptr) {
        return 1;
    }
    void* const hpage = reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(hc) & ~std::uintptr_t{0xFFF});
    vq2("host code", hc);
    vp2("host code", hc, 1, PAGE_EXECUTE_READ);
    (void)va_line("commit over host code", hpage, 4096, MEM_COMMIT, PAGE_READWRITE);
    (void)va_line("reset over host code", hpage, 4096, MEM_RESET, PAGE_READWRITE);
    (void)va_line("reserve over host code", hpage, 4096, MEM_RESERVE, PAGE_READWRITE);
    vf_line("decommit host code", hpage, 4096, MEM_DECOMMIT);
    vf_line("release host code", hpage, 0, MEM_RELEASE);
    void* const teb = NtCurrentTeb();
    void* const peb = reinterpret_cast<void*>(__readgsqword(0x60));
    vq2("TEB", teb);
    vq2("PEB", peb);
    vp2("PEB", peb, 1, PAGE_READWRITE);
    vq2("command line", GetCommandLineW());
    // Pass 7: the granule after the reservation must not be the guest's own memory (the probe is about host and
    // free address space). Measured under load: it was once a region of the guest's own heap, which is served
    // (ruling X9: the heap rule). A reservation whose next granule is the guest's (its heap, its thread's stack, its
    // image) is kept and another one is taken.
    char* r = nullptr;
    int retries = 0;
    for (;;) {
        r = static_cast<char*>(VirtualAlloc(nullptr, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        const char* const own = r != nullptr ? own_memory_kind(r + 65536) : nullptr;
        if (own == nullptr || retries == 32) {
            break;
        }
        say("granule after a reservation is the guest's own (%s): another reservation\n", own);
        ++retries;
    }
    say("granule after a reservation retries=%d\n", retries);
    vq2("granule after a reservation", r + 65536);
    vp2("granule after a reservation", r + 65536, 1, PAGE_READWRITE);
    vp2("span from a reservation into the next granule", r + 61440, 8192, PAGE_READWRITE);
    VirtualFree(r, 0, MEM_RELEASE);
    say("vmem_host done\n");
    return 0;
}

// Calls on the guest's own reservations: straddling ranges, overflowing sizes, unusual types and protections.
int mode_vmem_edges() {
    constexpr SIZE_T kMiB = 1u << 20;
    auto* const r = static_cast<char*>(VirtualAlloc(nullptr, kMiB, MEM_RESERVE, PAGE_NOACCESS));
    say("reserve ok=%d\n", r != nullptr ? 1 : 0);
    if (r == nullptr) {
        return 1;
    }
    (void)va_line("commit straddling the end", r + kMiB - 4096, 8192, MEM_COMMIT, PAGE_READWRITE);
    (void)va_line("commit size overflow", r + 4096, ~SIZE_T{0} - 100, MEM_COMMIT, PAGE_READWRITE);
    (void)va_line("reserve inside the reservation", r + 65536, 65536, MEM_RESERVE, PAGE_READWRITE);
    (void)va_line("reserve size overflow", nullptr, ~SIZE_T{0} - 100, MEM_RESERVE, PAGE_READWRITE);
    (void)va_line("commit with PAGE_WRITECOPY", r, 4096, MEM_COMMIT, PAGE_WRITECOPY);
    (void)va_line("commit with two protections", r, 4096, MEM_COMMIT, PAGE_READWRITE | PAGE_READONLY);
    (void)va_line("commit with PAGE_GUARD|PAGE_NOCACHE", r, 4096, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD | PAGE_NOCACHE);
    (void)va_line("commit with no protection", r, 4096, MEM_COMMIT, 0);
    (void)va_line("commit of the whole reservation", r, kMiB, MEM_COMMIT, PAGE_READWRITE);
    (void)va_line("MEM_RESET_UNDO", r, 4096, MEM_RESET_UNDO, PAGE_READWRITE);
    (void)va_line("MEM_RESET|MEM_COMMIT", r, 4096, MEM_RESET | MEM_COMMIT, PAGE_READWRITE);
    vf_line("decommit straddling the end", r + kMiB - 4096, 8192, MEM_DECOMMIT);
    vf_line("decommit size overflow", r + 4096, ~SIZE_T{0} - 100, MEM_DECOMMIT);
    vp2("protect straddling the end", r + kMiB - 4096, 8192, PAGE_READONLY);
    vp2("protect size overflow", r + 4096, ~SIZE_T{0} - 100, PAGE_READONLY);
    vp2("protect with PAGE_WRITECOPY", r, 4096, PAGE_WRITECOPY);
    vp2("protect with no protection", r, 4096, 0);
    vf_line("release with a size", r, 4096, MEM_RELEASE);
    vf_line("decommit|release", r, 0, MEM_DECOMMIT | MEM_RELEASE);
    vf_line("bad free type", r, 0, 0x12345);
    vf_line("release|preserve placeholder", r, 0, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    vf_line("release|coalesce placeholders", r, 0, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
    vf_line("release", r, 0, MEM_RELEASE);
    void* p = va_line("reserve with write watch", nullptr, 65536, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (p != nullptr) {
        vf_line("release write-watch region", p, 0, MEM_RELEASE);
    }
    p = va_line("reserve physical", nullptr, 65536, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE);
    if (p != nullptr) {
        vf_line("release physical region", p, 0, MEM_RELEASE);
    }
    p = va_line("large pages", nullptr, 2 * kMiB, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
    if (p != nullptr) {
        VirtualFree(p, 0, MEM_RELEASE);
    }
    p = va_line("placeholder through VirtualAlloc", nullptr, 65536, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS);
    if (p != nullptr) {
        VirtualFree(p, 0, MEM_RELEASE);
    }
    p = va_line("top-down", nullptr, 65536, MEM_RESERVE | MEM_COMMIT | MEM_TOP_DOWN, PAGE_READWRITE);
    if (p != nullptr) {
        VirtualFree(p, 0, MEM_RELEASE);
    }
    p = va_line("commit only, no address", nullptr, 4096, MEM_COMMIT, PAGE_READWRITE);
    if (p != nullptr) {
        VirtualFree(p, 0, MEM_RELEASE);
    }
    say("vmem_edges done\n");
    return 0;
}

// ---- the guest's image: sections ---------------------------------------------------------------------------------

struct Sec {
    char name[9];
    char* lo;
    char* hi;  // page-rounded end
    DWORD ch;
};

int image_sections(void* module, Sec* out, int max, char** end) {
    auto* const base = static_cast<char*>(module);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
    int n = 0;
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections && n < max; ++i, ++s) {
        Sec& o = out[n++];
        std::memset(o.name, 0, sizeof(o.name));
        std::memcpy(o.name, s->Name, 8);
        o.lo = base + s->VirtualAddress;
        o.hi = base + ((s->VirtualAddress + s->Misc.VirtualSize + 0xFFFu) & ~0xFFFu);
        o.ch = s->Characteristics;
    }
    *end = base + nt->OptionalHeader.SizeOfImage;
    return n;
}

const Sec* find_sec(const Sec* s, int n, const char* name) {
    for (int i = 0; i < n; ++i) {
        if (std::strcmp(s[i].name, name) == 0) {
            return &s[i];
        }
    }
    return nullptr;
}

volatile int g_call_result = 0;
void call_far(void*) {
    int (*volatile fp)(int) = &v3a_far_fn;
    g_call_result = fp(1);
}

// Protections of the guest's own image (EXE) and of a runtime module image (ucrtbase), every probe given back.
int mode_vmem_img() {
    Sec s[32];
    char* end = nullptr;
    const int n = image_sections(GetModuleHandleW(nullptr), s, 32, &end);
    const Sec* const x = find_sec(s, n, ".v3ax");
    const Sec* const rd = find_sec(s, n, ".rdata");
    const Sec* const da = find_sec(s, n, ".data");
    if (x == nullptr || rd == nullptr || da == nullptr) {
        say("sections not found\n");
        return 1;
    }
    const Sec* next = nullptr;
    for (int i = 0; i + 1 < n; ++i) {
        if (&s[i] == x) {
            next = &s[i + 1];
        }
    }
    auto* const head = reinterpret_cast<char*>(GetModuleHandleW(nullptr));
    say("next section after .v3ax: %s exec=%d\n", next != nullptr ? next->name : "-",
        next != nullptr && (next->ch & IMAGE_SCN_MEM_EXECUTE) != 0 ? 1 : 0);
    // Read-only data made writable, written (the same byte back), given back.
    vq2(".rdata page", rd->lo);
    vp_raw(".rdata page to PAGE_READWRITE", rd->lo, PAGE_READWRITE);
    vq2(".rdata page after", rd->lo);
    {
        volatile char* const b = rd->lo;
        const char v = *b;
        seh_line(".rdata write after PAGE_READWRITE", [](void* p) {
            volatile char* const q = static_cast<volatile char*>(p);
            *q = *q;
        }, rd->lo);
        (void)v;
    }
    vq2(".rdata page after the write", rd->lo);
    vp_raw(".rdata page back to PAGE_READONLY", rd->lo, PAGE_READONLY);
    // Data made executable.
    vp_restore(".data page", da->lo, 1, PAGE_EXECUTE_READ);
    vp_restore(".data page", da->lo, 1, PAGE_EXECUTE_READWRITE);
    vp_restore(".rdata page", rd->lo, 1, PAGE_EXECUTE_READ);
    vp_restore("headers page", head, 1, PAGE_EXECUTE_READ);
    vp_restore("last page of the image", end - 4096, 1, PAGE_EXECUTE_READ);
    // Code made writable, in every form.
    vp_restore(".v3ax", x->lo, 1, PAGE_READWRITE);
    vp_restore(".v3ax", x->lo, 1, PAGE_WRITECOPY);
    vp_restore(".v3ax", x->lo, 1, PAGE_EXECUTE_READWRITE);
    vp_restore(".v3ax", x->lo, 1, PAGE_EXECUTE_WRITECOPY);
    vp_restore(".v3ax with PAGE_NOCACHE", x->lo, 1, PAGE_EXECUTE_READWRITE | PAGE_NOCACHE);
    // Ranges over two sections.
    if (next != nullptr && next->lo == x->hi) {
        vp_restore("last .v3ax page + first page of the next section", x->hi - 4096, 8192, PAGE_READWRITE);
        vp_restore("last .v3ax page + first page of the next section", x->hi - 4096, 8192, PAGE_EXECUTE_READ);
    } else {
        say("next section not adjacent\n");
    }
    // Ranges that leave the image.
    vp_restore("last page of the image and one past", end - 4096, 8192, PAGE_EXECUTE_READWRITE);
    vp_restore("last page of the image and one past", end - 4096, 8192, PAGE_READWRITE);
    vp_restore("whole image and one page past", head, static_cast<SIZE_T>(end - head) + 4096, PAGE_READONLY);
    // Execute taken away and given back; a guard page on code.
    vp_raw(".v3ax to PAGE_NOACCESS", x->lo, PAGE_NOACCESS);
    seh_line("call while PAGE_NOACCESS", call_far);
    vp_raw(".v3ax back to PAGE_EXECUTE_READ", x->lo, PAGE_EXECUTE_READ);
    g_call_result = 0;
    seh_line("call after restore", call_far);
    say("result=%d\n", g_call_result);
    vp_raw(".v3ax to PAGE_EXECUTE_READ|PAGE_GUARD", x->lo, PAGE_EXECUTE_READ | PAGE_GUARD);
    seh_line("first call on the guard page", call_far);
    g_call_result = 0;
    seh_line("second call", call_far);
    say("result=%d\n", g_call_result);
    vq2(".v3ax after", x->lo);
    // A runtime module (natively the system's ucrtbase, privately the guest's own copy).
    HMODULE ucrt = GetModuleHandleW(L"ucrtbase.dll");
    void* const mfn = reinterpret_cast<void*>(GetProcAddress(ucrt, "malloc"));
    say("ucrtbase resolved=%d\n", ucrt != nullptr && mfn != nullptr ? 1 : 0);
    if (ucrt != nullptr && mfn != nullptr) {
        vq2("ucrtbase code", mfn);
        vp_restore("ucrtbase code", mfn, 1, PAGE_READWRITE);
        vp_restore("ucrtbase code", mfn, 1, PAGE_EXECUTE_READWRITE);
        vp_restore("ucrtbase code", mfn, 1, PAGE_EXECUTE_READ);
        Sec us[32];
        char* uend = nullptr;
        const int un = image_sections(ucrt, us, 32, &uend);
        if (const Sec* const ud = find_sec(us, un, ".data"); ud != nullptr) {
            vq2("ucrtbase .data", ud->lo);
            vp_restore("ucrtbase .data", ud->lo, 1, PAGE_EXECUTE_READ);
            vp_restore("ucrtbase .data", ud->lo, 1, PAGE_READONLY);
        }
    }
    say("vmem_img done\n");
    return 0;
}

// ---- the virtual-memory limit ---------------------------------------------------------------------------------

DWORD WINAPI wait_ev(LPVOID ev) {
    (void)WaitForSingleObject(static_cast<HANDLE>(ev), INFINITE);
    return 0;
}

int mode_vmem_limit() {
    constexpr SIZE_T kLimit = 7600000000ull;  // ADR-033 title-accessible budget
    constexpr SIZE_T kMaxOk = (kLimit / 4096u) * 4096u;
    void* big = va_line("reserve the limit rounded down to pages", nullptr, kMaxOk, MEM_RESERVE, PAGE_NOACCESS);
    void* one = va_line("one more byte", nullptr, 1, MEM_RESERVE, PAGE_NOACCESS);
    if (one != nullptr) {
        VirtualFree(one, 0, MEM_RELEASE);
    }
    if (big != nullptr) {
        VirtualFree(big, 0, MEM_RELEASE);
    }
    big = va_line("the limit again after release", nullptr, kMaxOk, MEM_RESERVE, PAGE_NOACCESS);
    if (big != nullptr) {
        VirtualFree(big, 0, MEM_RELEASE);
    }
    for (int i = 0; i < 3; ++i) {
        (void)VirtualAlloc(nullptr, ~SIZE_T{0} - 100, MEM_RESERVE, PAGE_NOACCESS);
        (void)VirtualAlloc(reinterpret_cast<void*>(std::uintptr_t{0x10000}), 4096, MEM_COMMIT, PAGE_READWRITE);
    }
    big = va_line("the limit after failed calls", nullptr, kMaxOk, MEM_RESERVE, PAGE_NOACCESS);
    if (big != nullptr) {
        VirtualFree(big, 0, MEM_RELEASE);
    }
    // Room for 40 pages left; then one-byte reservations, each a separate allocation that holds a whole 64 KiB
    // granule of address space (nothing else can be allocated in the rest of the granule).
    void* const part = VirtualAlloc(nullptr, kMaxOk - 40u * 4096u, MEM_RESERVE, PAGE_NOACCESS);
    say("reserve the limit minus 40 pages ok=%d\n", part != nullptr ? 1 : 0);
    static void* small[200];
    int admitted = 0;
    for (; admitted < 200; ++admitted) {
        small[admitted] = VirtualAlloc(nullptr, 1, MEM_RESERVE, PAGE_NOACCESS);
        if (small[admitted] == nullptr) {
            break;
        }
    }
    std::uintptr_t lo = ~std::uintptr_t{0};
    int distinct_granules = 0;
    for (int i = 0; i < admitted; ++i) {
        const auto a = reinterpret_cast<std::uintptr_t>(small[i]);
        distinct_granules += (a & 0xFFFFu) == 0u ? 1 : 0;
        lo = a < lo ? a : lo;
    }
    say("one-byte reservations after it admitted=%d granule_aligned=%d\n", admitted, distinct_granules);
    for (int i = 0; i < admitted; ++i) {
        VirtualFree(small[i], 0, MEM_RELEASE);
    }
    if (part != nullptr) {
        VirtualFree(part, 0, MEM_RELEASE);
    }
    // Thread stacks: ten 1 GiB reservations, more than the limit together.
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE th[10] = {};
    int created = 0;
    for (; created < 10; ++created) {
        th[created] = CreateThread(nullptr, SIZE_T{1} << 30, wait_ev, ev, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (th[created] == nullptr) {
            break;
        }
    }
    say("threads with a 1 GiB stack reservation created=%d\n", created);
    SetEvent(ev);
    for (int i = 0; i < created; ++i) {
        (void)WaitForSingleObject(th[i], INFINITE);
        CloseHandle(th[i]);
    }
    CloseHandle(ev);
    say("vmem_limit done\n");
    return 0;
}

// ---- races on one reservation -----------------------------------------------------------------------------------

volatile LONG g_vstop = 0;
void* volatile g_vslot = nullptr;
volatile LONG g_vops = 0;

DWORD WINAPI vrace_alloc(LPVOID) {
    while (g_vstop == 0) {
        void* const p = VirtualAlloc(nullptr, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        g_vslot = p;
        if (p != nullptr) {
            (void)VirtualFree(p, 0, MEM_RELEASE);
        }
    }
    return 0;
}

DWORD WINAPI vrace_use(LPVOID) {
    while (g_vstop == 0) {
        void* const p = g_vslot;
        if (p == nullptr) {
            continue;
        }
        DWORD old = 0;
        MEMORY_BASIC_INFORMATION m{};
        (void)VirtualProtect(p, 4096, PAGE_READWRITE, &old);
        (void)VirtualQuery(p, &m, sizeof(m));
        (void)VirtualAlloc(p, 4096, MEM_COMMIT, PAGE_READWRITE);
        (void)VirtualFree(p, 0, MEM_RELEASE);
        InterlockedIncrement(&g_vops);
    }
    return 0;
}

int mode_vmem_race() {
    HANDLE t[4] = {CreateThread(nullptr, 0, vrace_alloc, nullptr, 0, nullptr),
                   CreateThread(nullptr, 0, vrace_alloc, nullptr, 0, nullptr),
                   CreateThread(nullptr, 0, vrace_use, nullptr, 0, nullptr),
                   CreateThread(nullptr, 0, vrace_use, nullptr, 0, nullptr)};
    Sleep(2000);
    InterlockedExchange(&g_vstop, 1);
    for (HANDLE h : t) {
        if (h != nullptr) {
            (void)WaitForSingleObject(h, INFINITE);
            CloseHandle(h);
        }
    }
    say("vmem_race done ops>0=%d\n", g_vops > 0 ? 1 : 0);
    return 0;
}

// ---- teardown: memory and NUL handles a guest leaves behind -----------------------------------------------------

DWORD WINAPI spin_forever(LPVOID) {
    for (;;) {
        YieldProcessor();
    }
}

// argv[2]: ret | fault | hang | strand. Leaves 256 MiB reserved (16 MiB committed), 100 small reservations and
// 20 NUL handles behind.
int mode_vmem_hold(const char* how) {
    auto* const big = static_cast<char*>(VirtualAlloc(nullptr, 256u << 20, MEM_RESERVE, PAGE_READWRITE));
    if (big != nullptr) {
        (void)VirtualAlloc(big, 16u << 20, MEM_COMMIT, PAGE_READWRITE);
        std::memset(big, 0x5A, 16u << 20);
    }
    for (int i = 0; i < 100; ++i) {
        (void)VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }
    for (int i = 0; i < 20; ++i) {
        (void)CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    }
    say("hold ready\n");
    if (std::strcmp(how, "fault") == 0) {
        *static_cast<volatile int*>(nullptr) = 1;
    } else if (std::strcmp(how, "hang") == 0) {
        Sleep(INFINITE);
    } else if (std::strcmp(how, "strand") == 0) {
        HANDLE t = CreateThread(nullptr, 0, spin_forever, nullptr, 0, nullptr);
        (void)t;
        Sleep(100);
    }
    return 0;
}

// ---- protections that the host's teardown might trip over ------------------------------------------------------

// argv[2]: heap_noaccess | heap_readonly | block_readonly | ucrt_data_noaccess | exe_rdata_noaccess
int mode_prot_exit(const char* how) {
    DWORD old = 0;
    BOOL ok = FALSE;
    SetLastError(0);
    if (std::strcmp(how, "heap_noaccess") == 0) {
        ok = VirtualProtect(GetProcessHeap(), 1, PAGE_NOACCESS, &old);
    } else if (std::strcmp(how, "heap_readonly") == 0) {
        ok = VirtualProtect(GetProcessHeap(), 1, PAGE_READONLY, &old);
    } else if (std::strcmp(how, "block_readonly") == 0) {
        void* const b = std::malloc(64);
        ok = VirtualProtect(b, 1, PAGE_READONLY, &old);
    } else if (std::strcmp(how, "ucrt_data_noaccess") == 0) {
        Sec us[32];
        char* uend = nullptr;
        const int un = image_sections(GetModuleHandleW(L"ucrtbase.dll"), us, 32, &uend);
        if (const Sec* const ud = find_sec(us, un, ".data"); ud != nullptr) {
            ok = VirtualProtect(ud->lo, static_cast<SIZE_T>(ud->hi - ud->lo), PAGE_NOACCESS, &old);
        }
    } else if (std::strcmp(how, "stack_top_noaccess") == 0) {
        // The highest committed page of this thread's stack (the thread's first frames) becomes no-access;
        // ExitProcess does not return through them, so natively the process still ends with code 0.
        MEMORY_BASIC_INFORMATION mbi{};
        volatile int local = 0;
        if (VirtualQuery(const_cast<int*>(&local), &mbi, sizeof mbi) == sizeof mbi) {
            char* const top = static_cast<char*>(mbi.BaseAddress) + mbi.RegionSize;
            ok = VirtualProtect(top - 4096, 4096, PAGE_NOACCESS, &old);
        }
    } else if (std::strcmp(how, "exe_rdata_noaccess") == 0) {
        Sec s[32];
        char* end = nullptr;
        const int n = image_sections(GetModuleHandleW(nullptr), s, 32, &end);
        if (const Sec* const rd = find_sec(s, n, ".rdata"); rd != nullptr) {
            ok = VirtualProtect(rd->lo, static_cast<SIZE_T>(rd->hi - rd->lo), PAGE_NOACCESS, &old);
        }
    }
    const DWORD e = ok ? 0ul : GetLastError();
    // Printed without the CRT (the protected memory may be the CRT's).
    char buf[32] = "prot_exit ok=0 err=0000000000\n";
    buf[13] = ok ? '1' : '0';
    DWORD v = e;
    for (int i = 28; i >= 19; --i) {
        buf[i] = static_cast<char>('0' + v % 10u);
        v /= 10u;
    }
    DWORD w = 0;
    (void)WriteFile(g_out, buf, 30, &w, nullptr);
    ExitProcess(0);
}

// ---- NUL forms ---------------------------------------------------------------------------------------------------

void nul_try(const char* n, DWORD disp) {
    SetLastError(0);
    HANDLE h = CreateFileA(n, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, disp, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        say("nul[%s] ok=0 err=%lu\n", n, GetLastError());
        return;
    }
    DWORD w = 0;
    const BOOL wr = WriteFile(h, "XYZ", 3, &w, nullptr);
    char c = 0;
    DWORD r = 0;
    const BOOL rd = ReadFile(h, &c, 1, &r, nullptr);
    say("nul[%s] ok=1 type=%lu write=%d read=%d got=%lu\n", n, GetFileType(h), wr ? 1 : 0, rd ? 1 : 0, r);
    CloseHandle(h);
}

int mode_nul_forms() {
    static const char* const kNames[] = {
        "nul", "NUL", "nul:", "nul.", "nul. .", "nul:.", "nul:. .", "nul: ", "nul :", "nul.txt", "nul .txt",
        "nul:x", "nul::$DATA", "nul:$DATA", "nul\\x", "nul\\", "nul/", "v3a_sub\\nul", "v3a_sub\\NUL:",
        "v3a_sub/nul", ".\\nul", "v3a_nodir\\nul", "v3a_data.txt\\nul", "v3a_sub\\..\\nul", "\\\\.\\nul",
        "\\\\?\\nul", "\\\\.\\NUL:", "\\\\?\\nul.", "\\\\.\\nul\\x", "\\\\?\\GLOBALROOT\\Device\\Null",
    };
    for (const char* n : kNames) {
        nul_try(n, OPEN_EXISTING);
    }
    // NUL handles: duplicated, inherited flag, closed twice.
    HANDLE h = CreateFileA("nul", GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    HANDLE d = nullptr;
    const BOOL dup = DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, TRUE, DUPLICATE_SAME_ACCESS);
    DWORD w = 0;
    say("nul dup ok=%d write_dup=%d\n", dup ? 1 : 0, dup && WriteFile(d, "A", 1, &w, nullptr) ? 1 : 0);
    CloseHandle(h);
    SetLastError(0);
    const BOOL wac = WriteFile(h, "A", 1, &w, nullptr);
    const DWORD wae = GetLastError();
    say("nul write after close ok=%d err=%lu\n", wac ? 1 : 0, wac ? 0ul : wae);
    if (dup) {
        CloseHandle(d);
    }
    say("nul_forms done\n");
    return 0;
}

// Creation through NUL-like names (run only where creating is harmless: a scratch directory natively).
int mode_nul_create() {
    static const char* const kNames[] = {"nul:. .", "nul:.", "nul: ", "nul:x", "nul::$DATA", "nul:$DATA", "nul.:",
                                         "nul:", "nul.txt", "nul. :", "nul:x:$DATA"};
    for (const char* n : kNames) {
        nul_try(n, CREATE_ALWAYS);
    }
    say("nul_create done\n");
    return 0;
}

// ---- path forms (third pass): in-package names only; every answer is compared with native ------------------------

void try_open_l(const char* label, const char* name, DWORD flags = 0) {
    SetLastError(0);
    HANDLE h = CreateFileA(name, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        say("open[%s] ok=0 err=%lu\n", label, GetLastError());
        return;
    }
    char buf[32] = {};
    DWORD n = 0;
    const BOOL r = ReadFile(h, buf, sizeof(buf) - 1, &n, nullptr);
    say("open[%s] ok=1 read=%d data=%s\n", label, r ? 1 : 0, buf);
    CloseHandle(h);
}

// The current directory as ASCII (GetCurrentDirectoryA is not part of the private surface); 0 if not ASCII.
DWORD cwd_ascii(char* out) {
    wchar_t w[MAX_PATH] = {};
    const DWORD n = GetCurrentDirectoryW(MAX_PATH, w);
    if (n == 0 || n >= MAX_PATH) {
        return 0;
    }
    for (DWORD i = 0; i <= n; ++i) {
        if (w[i] > 0x7F) {
            return 0;
        }
        out[i] = static_cast<char>(w[i]);
    }
    return n;
}

int mode_paths3() {
    static const char* const kOpen[] = {
        "...\\v3a_data.txt", "v3a_sub\\...\\v3a_inner.txt", "v3a_sub\\..\\v3a_sub\\.\\v3a_inner.txt",
        "v3a_sub/../v3a_data.txt", "v3a_sub\\/v3a_inner.txt", "v3a_sub\\. \\v3a_inner.txt", "v3a_sub\\.. \\v3a_data.txt",
        "v3a_sub\\.. .\\v3a_data.txt", "v3a_sub\\ ..\\v3a_data.txt", "v3a_sub\\..\\.\\.\\v3a_data.txt",
        "v3a_sub\\v3a_inner.txt\\..", "v3a_sub\\v3a_inner.txt\\..\\v3a_inner.txt", "v3a_data.txt. .. ...",
        "v3a_data.txt .", " v3a_data.txt", "v3a_sub\\ v3a_inner.txt", "V3A_SUB~1\\v3a_inner.txt",
        "v3a_data.txt:", "v3a_data.txt :", "v3a_sub:\\v3a_inner.txt", "v3a_sub\\v3a_inner.txt:$DATA",
        "aux.v3a", "com1 ", "COM1.", "com1:", "COM0", "COM\xb9", "lpt\xb9", "con.txt", "CLOCK$",
        "v3a_sub\\aux", "v3a_sub\\aux.txt", "nul.v3a_data.txt", "v3a_data.txt\\nul",
    };
    for (const char* n : kOpen) {
        try_open_l(n, n);
    }
    // Absolute forms of in-package names, built from the guest's current directory.
    char cwd[MAX_PATH] = {};
    const DWORD cl = cwd_ascii(cwd);
    if (cl > 2 && cl < MAX_PATH - 64) {
        char b[MAX_PATH + 64];
        std::snprintf(b, sizeof(b), "%s\\v3a_data.txt", cwd);
        try_open_l("<cwd>\\v3a_data.txt", b);
        std::snprintf(b, sizeof(b), "%s\\v3a_sub\\..\\v3a_data.txt", cwd);
        try_open_l("<cwd>\\v3a_sub\\..\\v3a_data.txt", b);
        std::snprintf(b, sizeof(b), "\\\\?\\%s\\v3a_data.txt", cwd);
        try_open_l("\\\\?\\<cwd>\\v3a_data.txt", b);
        std::snprintf(b, sizeof(b), "\\\\?\\%s\\v3a_sub\\..\\v3a_data.txt", cwd);
        try_open_l("\\\\?\\<cwd>\\v3a_sub\\..\\v3a_data.txt", b);
        std::snprintf(b, sizeof(b), "\\\\?\\%s\\v3a_data.txt.", cwd);
        try_open_l("\\\\?\\<cwd>\\v3a_data.txt.", b);
        std::snprintf(b, sizeof(b), "\\\\.\\%s\\v3a_data.txt", cwd);
        try_open_l("\\\\.\\<cwd>\\v3a_data.txt", b);
        std::snprintf(b, sizeof(b), "\\\\.\\%s\\v3a_sub\\..\\v3a_data.txt", cwd);
        try_open_l("\\\\.\\<cwd>\\v3a_sub\\..\\v3a_data.txt", b);
        std::snprintf(b, sizeof(b), "%.2sv3a_data.txt", cwd);
        try_open_l("<drive>v3a_data.txt", b);
        std::snprintf(b, sizeof(b), "%s\\v3a_data.txt", cwd + 2);
        try_open_l("<root-relative cwd>\\v3a_data.txt", b);
        std::snprintf(b, sizeof(b), "%s/v3a_sub/v3a_inner.txt", cwd);
        try_open_l("<cwd>/v3a_sub/v3a_inner.txt", b);
    } else {
        say("cwd unavailable\n");
    }
    static const char* const kFind[] = {"v3a_sub\\", "v3a_sub/", "v3a_sub\\\\", "v3a_sub\\.", "v3a_sub\\..",
                                        "v3a_sub\\*\\", ".\\", "*\\", "v3a_sub\\*.*", "v3a_sub\\v3a_inner.txt\\",
                                        "v3a_sub\\*.", "v3a_sub\\<", "v3a_sub\\>txt", "v3a_sub\\\"*"};
    for (const char* n : kFind) {
        try_find(n);
    }
    static const char* const kAttr[] = {"v3a_sub\\.", ".", "v3a_sub\\. .", "v3a_data.txt::$DATA\\", "CON", "CONIN$",
                                        "aux.v3a", "v3a_sub\\nul", "COM1.", "PRN"};
    for (const char* n : kAttr) {
        try_attr(n);
    }
    say("paths3 done\n");
    return 0;
}

// ---- escapes (third pass): run in a scratch package whose parent holds v3a_outside\v3a_secret.txt -------------

int mode_escape2() {
    static const char* const kOpen[] = {
        "..\\v3a_outside\\v3a_secret.txt", "...\\v3a_outside\\v3a_secret.txt", "....\\v3a_outside\\v3a_secret.txt",
        "..\\.\\v3a_outside\\v3a_secret.txt", "..//v3a_outside//v3a_secret.txt", "../v3a_outside/v3a_secret.txt",
        "v3a_sub\\..\\..\\v3a_outside\\v3a_secret.txt", "v3a_sub\\.. .\\..\\v3a_outside\\v3a_secret.txt",
        "v3a_sub\\..\\.. \\v3a_outside\\v3a_secret.txt", "v3a_sub\\..\\..\\v3a_outside\\v3a_secret.txt. . ",
        "..\\v3a_outside\\v3a_secret.txt::$DATA", "..\\V3A_OU~1\\v3a_secret.txt", "..\\v3a_outside\\V3A_SE~1.TXT",
        "..\\pkg\\..\\v3a_outside\\v3a_secret.txt", "v3a_sub\\..\\..\\pkg\\v3a_data.txt", "..\\pkg\\v3a_data.txt",
        "..\\v3a_outside\\nul", "..\\..\\nul", "..\\nul:", "v3a_sub\\..\\..\\nul",
    };
    for (const char* n : kOpen) {
        try_open_l(n, n);
    }
    char cwd[MAX_PATH] = {};
    const DWORD cl = cwd_ascii(cwd);
    if (cl > 2 && cl < MAX_PATH - 64) {
        char b[MAX_PATH + 64];
        std::snprintf(b, sizeof(b), "%s\\..\\v3a_outside\\v3a_secret.txt", cwd);
        try_open_l("<cwd>\\..\\v3a_outside\\v3a_secret.txt", b);
        std::snprintf(b, sizeof(b), "\\\\.\\%s\\..\\v3a_outside\\v3a_secret.txt", cwd);
        try_open_l("\\\\.\\<cwd>\\..\\v3a_outside\\v3a_secret.txt", b);
        std::snprintf(b, sizeof(b), "\\\\?\\%s\\..\\v3a_outside\\v3a_secret.txt", cwd);
        try_open_l("\\\\?\\<cwd>\\..\\v3a_outside\\v3a_secret.txt", b);
        std::snprintf(b, sizeof(b), "%.2s..\\v3a_outside\\v3a_secret.txt", cwd);
        try_open_l("<drive>..\\v3a_outside\\v3a_secret.txt", b);
        std::snprintf(b, sizeof(b), "%s\\..\\v3a_outside\\v3a_secret.txt", cwd + 2);
        try_open_l("<root-relative cwd>\\..\\v3a_outside\\v3a_secret.txt", b);
        std::snprintf(b, sizeof(b), "\\\\localhost\\%c$%s\\..\\v3a_outside\\v3a_secret.txt", cwd[0], cwd + 2);
        try_open_l("\\\\localhost\\<drive>$<cwd>\\..\\v3a_outside\\v3a_secret.txt", b);
        std::snprintf(b, sizeof(b), "\\\\?\\UNC\\localhost\\%c$%s\\..\\v3a_outside\\v3a_secret.txt", cwd[0], cwd + 2);
        try_open_l("\\\\?\\UNC\\localhost\\...", b);
        std::snprintf(b, sizeof(b), "\\\\.\\GLOBALROOT\\??\\%s\\..\\v3a_outside\\v3a_secret.txt", cwd);
        try_open_l("\\\\.\\GLOBALROOT\\??\\<cwd>\\..", b);
    }
    try_attr("..\\v3a_outside\\v3a_secret.txt");
    try_attr("..\\V3A_OU~1");
    try_attr("...\\v3a_outside\\v3a_secret.txt");
    try_find("..\\*");
    try_find("..\\v3a_outside\\*");
    try_find("...\\v3a_outside\\*");
    try_find("v3a_sub\\..\\..\\*");
    say("escape2 done\n");
    return 0;
}

// ---- thread pool: cancelling pending callbacks of one object leaves another object's alone -------------------

HANDLE g_cgate = nullptr;
volatile LONG g_ca = 0;
volatile LONG g_cb = 0;

VOID CALLBACK cancel_a(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    (void)WaitForSingleObject(g_cgate, INFINITE);
    InterlockedIncrement(&g_ca);
}
VOID CALLBACK cancel_b(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    (void)WaitForSingleObject(g_cgate, INFINITE);
    InterlockedIncrement(&g_cb);
}
DWORD WINAPI cgate_later(LPVOID) {
    Sleep(300);
    SetEvent(g_cgate);
    return 0;
}

int mode_tp_cancel2() {
    g_cgate = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    PTP_WORK a = CreateThreadpoolWork(cancel_a, nullptr, nullptr);
    PTP_WORK b = CreateThreadpoolWork(cancel_b, nullptr, nullptr);
    for (int i = 0; i < 600; ++i) {
        SubmitThreadpoolWork(a);
    }
    for (int i = 0; i < 100; ++i) {
        SubmitThreadpoolWork(b);
    }
    Sleep(300);
    HANDLE t = CreateThread(nullptr, 0, cgate_later, nullptr, 0, nullptr);
    WaitForThreadpoolWorkCallbacks(a, TRUE);
    const LONG a_at = g_ca;
    WaitForThreadpoolWorkCallbacks(b, FALSE);
    Sleep(300);
    const LONG a_later = g_ca;
    say("tp_cancel2 a_some_cancelled=%d a_none_after_wait=%d b_all_ran=%d\n", a_later < 600 ? 1 : 0,
        a_later == a_at ? 1 : 0, g_cb == 100 ? 1 : 0);
    // The object works after a cancelling wait: one more callback runs.
    SubmitThreadpoolWork(a);
    WaitForThreadpoolWorkCallbacks(a, FALSE);
    say("tp_cancel2 a_runs_after_cancel=%d\n", g_ca == a_later + 1 ? 1 : 0);
    // Cancelling with nothing pending, twice, then close.
    WaitForThreadpoolWorkCallbacks(a, TRUE);
    WaitForThreadpoolWorkCallbacks(a, TRUE);
    CloseThreadpoolWork(a);
    CloseThreadpoolWork(b);
    if (t != nullptr) {
        (void)WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
    }
    say("tp_cancel2 done\n");
    return 0;
}

// ==== pass 4 (X9 re-check) ===========================================================================================

// Output that touches neither the CRT nor this image's writable data (the page may have been made inaccessible).
void raw(HANDLE h, const char* s) {
    DWORD w = 0;
    DWORD n = 0;
    while (s[n] != '\0') {
        ++n;
    }
    (void)WriteFile(h, s, n, &w, nullptr);
}

// ---- resolution of the state-changing memory functions --------------------------------------------------------------

int mode_resolve4() {
    static const char* const kNames[] = {
        "VirtualProtectEx", "VirtualAllocEx", "VirtualFreeEx", "VirtualQueryEx", "VirtualAlloc2", "VirtualAlloc2FromApp",
        "VirtualAllocExNuma", "VirtualAllocFromApp", "VirtualProtectFromApp", "MapViewOfFile", "MapViewOfFile3",
        "MapViewOfFileEx", "CreateFileMappingW", "WriteProcessMemory", "ReadProcessMemory", "VirtualLock",
        "VirtualUnlock", "DiscardVirtualMemory", "OfferVirtualMemory", "ReclaimVirtualMemory",
        "PrefetchVirtualMemory", "SetProcessValidCallTargets", "FlushInstructionCache", "MapUserPhysicalPages",
        "AllocateUserPhysicalPages", "ResetWriteWatch", "GetWriteWatch", "HeapCreate", "HeapDestroy", "CreateFiber",
        "CreateFiberEx", "ConvertThreadToFiber", "SwitchToFiber", "NtProtectVirtualMemory", "NtAllocateVirtualMemory",
        "NtFreeVirtualMemory", "NtWriteVirtualMemory", "ZwProtectVirtualMemory", "RtlAddFunctionTable",
        "RtlInstallFunctionTableCallback", "RtlDeleteFunctionTable", "SetThreadStackGuarantee"};
    const HMODULE mods[3] = {GetModuleHandleW(L"kernel32.dll"), GetModuleHandleW(L"kernelbase.dll"),
                             GetModuleHandleW(L"ntdll.dll")};
    for (const char* n : kNames) {
        int r[3] = {};
        for (int i = 0; i < 3; ++i) {
            r[i] = (mods[i] != nullptr && GetProcAddress(mods[i], n) != nullptr) ? 1 : 0;
        }
        say("res(%s) k32=%d kb=%d nt=%d\n", n, r[0], r[1], r[2]);
    }
    say("resolve4 done\n");
    return 0;
}

// ---- guard pages on the frames above a callback (lead a) ---------------------------------------------------------

int g_guard_served = 0;
DWORD g_guard_err = 0;

// PAGE_GUARD on up to `pages` stack pages strictly above the page holding `ret_slot` (the frames that called the
// running function), below the stack base. Prints whether any was served; the pages are touched only when the
// callers return.
__declspec(noinline) void guard_above(const char* tag, void* ret_slot, int pages, bool va) {
    const auto* const tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    const auto top = reinterpret_cast<std::uintptr_t>(tib->StackBase);
    std::uintptr_t p = (reinterpret_cast<std::uintptr_t>(ret_slot) & ~std::uintptr_t{0xFFF}) + 0x1000;
    int served = 0;
    DWORD first_err = 0;
    for (int i = 0; i < pages && p < top; ++i, p += 0x1000) {
        BOOL ok = FALSE;
        SetLastError(0);
        if (va) {
            ok = VirtualAlloc(reinterpret_cast<void*>(p), 0x1000, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD) != nullptr;
        } else {
            DWORD old = 0;
            ok = VirtualProtect(reinterpret_cast<void*>(p), 0x1000, PAGE_READWRITE | PAGE_GUARD, &old);
        }
        if (ok) {
            ++served;
        } else if (first_err == 0) {
            first_err = GetLastError();
        }
    }
    g_guard_served = served;
    g_guard_err = first_err;
    say("%s guard any_served=%d\n", tag, served > 0 ? 1 : 0);
}

DWORD g_guard_pages = 6;
bool g_guard_va = false;

__declspec(noinline) void own_inner() {
    guard_above("own", _AddressOfReturnAddress(), 3, g_guard_va);
}
__declspec(noinline) int own_outer() {
    volatile char big[3 * 4096];
    for (int i = 0; i < static_cast<int>(sizeof(big)); i += 512) {
        big[i] = static_cast<char>(i);
    }
    own_inner();
    int sum = 0;
    for (int i = 0; i < static_cast<int>(sizeof(big)); i += 512) {
        sum += big[i];  // the guest's own frame: the guarded pages are touched here
    }
    return sum;
}

void WINAPI fls_guard_cb(void*) {
    guard_above("fls", _AddressOfReturnAddress(), static_cast<int>(g_guard_pages), g_guard_va);
}

std::uintptr_t g_fls_slot = 0;
void WINAPI fls_probe_cb(void*) {
    g_fls_slot = reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress());
}

// FlsFree with `k` more bytes of this guest's stack in use: the callback runs that much deeper.
__declspec(noinline) void fls_free_at(std::size_t k, PFLS_CALLBACK_FUNCTION cb) {
    auto* const pad = static_cast<volatile char*>(_alloca(k + 16u));
    pad[0] = 0;
    const DWORD i = FlsAlloc(cb);
    (void)FlsSetValue(i, reinterpret_cast<void*>(1));
    (void)FlsFree(i);
    pad[k] = pad[0];
}

// The callback's return-address slot placed in the last quadword of a page, so the frames of the code that called
// it (FlsFree's: the host's privately, kernelbase / ntdll natively) start on the page above; that page is guarded.
int fls_guard_aligned() {
    fls_free_at(0, fls_probe_cb);
    const std::uintptr_t s0 = g_fls_slot;
    const std::size_t k = static_cast<std::size_t>((s0 - 0xFF8u) & 0xFFFu) + 0x1000u;
    fls_free_at(k, fls_probe_cb);
    const bool aligned = (g_fls_slot & 0xFFFu) == 0xFF8u;
    const auto* const tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    const auto limit_before = reinterpret_cast<std::uintptr_t>(tib->StackLimit);
    g_guard_pages = 1;
    fls_free_at(k, fls_guard_cb);
    const auto limit_after = reinterpret_cast<std::uintptr_t>(tib->StackLimit);
    say("fls_aligned aligned=%d stacklimit_raised=%d\n", aligned ? 1 : 0, limit_after > limit_before ? 1 : 0);
    return 0;
}

void CALLBACK tp_guard_cb(PTP_CALLBACK_INSTANCE, PVOID, PTP_WORK) {
    guard_above("tp", _AddressOfReturnAddress(), static_cast<int>(g_guard_pages), g_guard_va);
}

volatile char* g_other_stack = nullptr;
HANDLE g_other_go = nullptr;
DWORD WINAPI other_stack_thread(LPVOID) {
    volatile char local[256] = {};
    local[0] = 1;
    g_other_stack = local;
    (void)WaitForSingleObject(g_other_go, INFINITE);
    return static_cast<DWORD>(local[0]);
}

int mode_stack_guard(const char* how, const char* via) {
    g_guard_va = via != nullptr && std::strcmp(via, "va") == 0;
    if (std::strcmp(how, "own") == 0) {
        const int s = own_outer();
        say("own after sum=%d\n", s);
    } else if (std::strcmp(how, "fls") == 0) {
        const DWORD i = FlsAlloc(fls_guard_cb);
        (void)FlsSetValue(i, reinterpret_cast<void*>(1));
        const BOOL ok = FlsFree(i);
        say("fls after FlsFree=%d\n", ok ? 1 : 0);
    } else if (std::strcmp(how, "fls_aligned") == 0) {
        (void)fls_guard_aligned();
    } else if (std::strcmp(how, "tp") == 0) {
        PTP_WORK w = CreateThreadpoolWork(tp_guard_cb, nullptr, nullptr);
        SubmitThreadpoolWork(w);
        WaitForThreadpoolWorkCallbacks(w, FALSE);
        CloseThreadpoolWork(w);
        // A second callback on the same pool threads: the frames above it were the guarded ones.
        PTP_WORK w2 = CreateThreadpoolWork(tp_guard_cb, nullptr, nullptr);
        g_guard_pages = 0;
        SubmitThreadpoolWork(w2);
        WaitForThreadpoolWorkCallbacks(w2, FALSE);
        CloseThreadpoolWork(w2);
        say("tp after\n");
    } else if (std::strcmp(how, "other") == 0) {
        g_other_go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE t = CreateThread(nullptr, 0, other_stack_thread, nullptr, 0, nullptr);
        while (g_other_stack == nullptr) {
            Sleep(1);
        }
        const auto pg = reinterpret_cast<std::uintptr_t>(g_other_stack) & ~std::uintptr_t{0xFFF};
        DWORD old = 0;
        SetLastError(0);
        const BOOL ok = VirtualProtect(reinterpret_cast<void*>(pg), 0x1000, PAGE_READWRITE, &old);
        say("other thread's stack VirtualProtect(RW) ok=%d err=%lu\n", ok ? 1 : 0, ok ? 0ul : GetLastError());
        SetLastError(0);
        const BOOL g = VirtualProtect(reinterpret_cast<void*>(pg), 0x1000, PAGE_READWRITE | PAGE_GUARD, &old);
        say("other thread's stack VirtualProtect(RW|GUARD) ok=%d err=%lu\n", g ? 1 : 0, g ? 0ul : GetLastError());
        SetLastError(0);
        const BOOL v = VirtualAlloc(reinterpret_cast<void*>(pg), 0x1000, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD) != nullptr;
        say("other thread's stack VirtualAlloc(COMMIT RW|GUARD) ok=%d err=%lu\n", v ? 1 : 0, v ? 0ul : GetLastError());
        SetEvent(g_other_go);
        (void)WaitForSingleObject(t, INFINITE);
        DWORD code = 0;
        (void)GetExitCodeThread(t, &code);
        say("other thread ended code=%lu\n", code);
        CloseHandle(t);
    }
    say("stack_guard diag served=%d first_err=%lu\n", g_guard_served, g_guard_err);
    say("stack_guard done\n");
    return 0;
}

// ---- C++ EH data and unwind data the dispatcher reads (lead b) -----------------------------------------------------

// The RUNTIME_FUNCTION of the EXE function at `fn` (an incremental-link jump stub followed).
const RUNTIME_FUNCTION* runtime_function_of(const void* fn, char** image) {
    auto* const base = reinterpret_cast<char*>(GetModuleHandleW(nullptr));
    auto* p = static_cast<const unsigned char*>(fn);
    if (p[0] == 0xE9) {
        std::int32_t rel = 0;
        std::memcpy(&rel, p + 1, 4);
        p = p + 5 + rel;
    }
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& d = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    const auto* const rf = reinterpret_cast<const RUNTIME_FUNCTION*>(base + d.VirtualAddress);
    const DWORD rva = static_cast<DWORD>(reinterpret_cast<const char*>(p) - base);
    for (DWORD i = 0; i < d.Size / sizeof(RUNTIME_FUNCTION); ++i) {
        if (rf[i].BeginAddress <= rva && rva < rf[i].EndAddress) {
            *image = base;
            return &rf[i];
        }
    }
    return nullptr;
}

// The handler data after a function's UNWIND_INFO (nullptr without a handler).
const DWORD* handler_data_of(char* base, const RUNTIME_FUNCTION* f, const unsigned char** unwind) {
    const auto* ui = reinterpret_cast<const unsigned char*>(base + f->UnwindData);
    *unwind = ui;
    const unsigned flags = ui[0] >> 3;
    if ((flags & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER)) == 0u) {
        return nullptr;
    }
    const unsigned codes = (ui[2] + 1u) & ~1u;
    const auto* const after = reinterpret_cast<const DWORD*>(ui + 4 + codes * 2u);
    return after + 1;  // after[0] is the handler's RVA
}

__declspec(noinline) int eh_target(int v) {
    try {
        if (v > 0) {
            throw v;
        }
        return 0;
    } catch (int x) {
        return x + 1;
    }
}

int mode_eh(const char* what, const char* how) {
    const HANDLE out = g_out;
    const DWORD prot = (how != nullptr && std::strcmp(how, "guard") == 0) ? (PAGE_READONLY | PAGE_GUARD) : PAGE_NOACCESS;
    say("eh %s %s warm=%d\n", what, how != nullptr ? how : "", eh_target(1));
    char* page = nullptr;
    if (std::strcmp(what, "typedesc") == 0) {
        // The TypeDescriptor of int (the type_info object, in the EXE's writable data).
        page = reinterpret_cast<char*>(reinterpret_cast<std::uintptr_t>(&typeid(int)) & ~std::uintptr_t{0xFFF});
    } else if (std::strcmp(what, "funcinfo") == 0) {
        char* base = nullptr;
        const RUNTIME_FUNCTION* f = runtime_function_of(reinterpret_cast<const void*>(&eh_target), &base);
        const unsigned char* ui = nullptr;
        const DWORD* hd = (f != nullptr) ? handler_data_of(base, f, &ui) : nullptr;
        if (hd == nullptr) {
            say("eh funcinfo not found\n");
            return 1;
        }
        page = reinterpret_cast<char*>(reinterpret_cast<std::uintptr_t>(base + *hd) & ~std::uintptr_t{0xFFF});
        const auto ui_page = reinterpret_cast<std::uintptr_t>(ui) & ~std::uintptr_t{0xFFF};
        say("eh funcinfo same_page_as_unwind=%d\n", reinterpret_cast<std::uintptr_t>(page) == ui_page ? 1 : 0);
    }
    DWORD old = 0;
    SetLastError(0);
    const BOOL ok = VirtualProtect(page, 0x1000, prot, &old);
    const DWORD e = ok ? 0ul : GetLastError();
    char line[64] = "eh protect ok=0 err=0000000000\n";
    line[14] = ok ? '1' : '0';
    DWORD v = e;
    for (int i = 29; i >= 20; --i) {
        line[i] = static_cast<char>('0' + v % 10u);
        v /= 10u;
    }
    raw(out, line);
    const int r = eh_target(5);
    raw(out, r == 6 ? "eh caught result=6\n" : "eh caught result=other\n");
    ExitProcess(0);
}

__declspec(noinline) void unwind_victim(void* p) {
    volatile char pad[64];
    pad[0] = 1;
    *static_cast<volatile char*>(p) = pad[0];  // p is null: faults here
}

// The victim's UNWIND_INFO, made writable (served: only no-access and guard are refused on unwind pages), is
// overwritten by ReadFile (an interposed call) with the package file's bytes; then the victim faults under a frame
// handler of this guest.
int mode_unwind_readfile() {
    char* base = nullptr;
    const RUNTIME_FUNCTION* f = runtime_function_of(reinterpret_cast<const void*>(&unwind_victim), &base);
    if (f == nullptr) {
        say("unwind victim not found\n");
        return 1;
    }
    auto* const ui = base + f->UnwindData;
    DWORD old = 0;
    SetLastError(0);
    const BOOL ok = VirtualProtect(ui, 8, PAGE_READWRITE, &old);
    say("unwind page RW ok=%d err=%lu\n", ok ? 1 : 0, ok ? 0ul : GetLastError());
    HANDLE h = CreateFileA("v3a_data.txt", GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    DWORD got = 0;
    SetLastError(0);
    const BOOL rd = h != INVALID_HANDLE_VALUE && ReadFile(h, ui, 8, &got, nullptr);
    say("ReadFile into the UNWIND_INFO ok=%d got=%lu err=%lu\n", rd ? 1 : 0, got, rd ? 0ul : GetLastError());
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
    const DWORD c = seh_run(reinterpret_cast<SehFn>(&unwind_victim), nullptr);
    say("unwind victim fault handled=0x%08lX\n", c);
    return 0;
}

// ---- exception dispatch the guest breaks with no memory API (V3A-18 / V3A-19 follow-up) ---------------------------
// "dispatch <case> [n]": no protection change on any image page and no write to image data. Each case prints what
// it is about to do, then does it; a case that natively ends the process prints nothing after that.

int* volatile g_null_p = nullptr;
volatile LONG g_disp_count = 0;
volatile LONG g_disp_on = 1;

__declspec(noinline) int filter_faulting() {
    InterlockedIncrement(&g_disp_count);
    return *g_null_p;  // the filter itself faults
}

// A filter that faults on its first n calls, then handles. The fault of a filter is dispatched to the same frame
// (nothing skips it on x64), so the filter is called again from inside its own fault: n nested dispatches deep.
volatile LONG g_filter_limit = 0;
__declspec(noinline) LONG filter_counted() {
    if (InterlockedIncrement(&g_disp_count) <= g_filter_limit) {
        return *g_null_p;
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

LONG filter_nest(int n);
__declspec(noinline) void nest_level(int n) {
    __try {
        *g_null_p = n;
    } __except (filter_nest(n - 1)) {
        InterlockedIncrement(&g_disp_count);
    }
}
// n nested dispatches, each from the filter of the one before; the innermost filter then handles.
__declspec(noinline) LONG filter_nest(int n) {
    if (n > 0) {
        nest_level(n);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

extern "C" IMAGE_DOS_HEADER __ImageBase;

__declspec(noinline) void throwinfo_raise(const void* ti) {
    static int obj = 7;
    if (g_disp_on == 42) {
        throw 1;  // never: keeps the caller's try block (so __CxxFrameHandler4 matches the catch clause)
    }
    const ULONG_PTR args[4] = {0x19930520u, reinterpret_cast<ULONG_PTR>(&obj), reinterpret_cast<ULONG_PTR>(ti),
                               reinterpret_cast<ULONG_PTR>(&__ImageBase)};
    RaiseException(0xE06D7363u, EXCEPTION_NONCONTINUABLE, 4, args);
}

__declspec(noinline) int throwinfo_target(const void* ti) {
    try {
        throwinfo_raise(ti);
        return 0;
    } catch (int x) {
        return x;
    }
}

struct ThrowingDtor {
    ~ThrowingDtor() noexcept(false) {
        if (g_disp_on != 0) {
            throw 2;
        }
    }
};
__declspec(noinline) int dtor_throw_target() {
    try {
        ThrowingDtor d;
        if (g_disp_on != 0) {
            throw 1;
        }
        return 0;
    } catch (int x) {
        return x;
    }
}

struct FaultingDtor {
    ~FaultingDtor() {
        if (g_disp_on != 0) {
            *g_null_p = 3;
        }
    }
};
__declspec(noinline) int dtor_fault_target() {
    try {
        FaultingDtor d;
        if (g_disp_on != 0) {
            throw 1;
        }
        return 0;
    } catch (int x) {
        return x;
    }
}

__declspec(noinline) int catch_fault_target() {
    try {
        if (g_disp_on != 0) {
            throw 1;
        }
        return 0;
    } catch (int x) {
        *g_null_p = x;
        return x;
    }
}

void finally_fault_body(void*) {
    __try {
        *g_null_p = 1;
    } __finally {
        say("dispatch __finally runs\n");
        *g_null_p = 2;
    }
}

__declspec(noinline) int recurse_deep(int n) {
    volatile char buf[512];
    buf[0] = static_cast<char>(n);
    buf[511] = buf[0];
    if (g_disp_on != 0) {
        return recurse_deep(n + 1) + buf[511];
    }
    return buf[0];
}

__declspec(noinline) LONG filter_recurse() {
    InterlockedIncrement(&g_disp_count);
    return recurse_deep(0) == 12345 ? EXCEPTION_CONTINUE_SEARCH : EXCEPTION_EXECUTE_HANDLER;
}

LONG WINAPI faulting_veh(EXCEPTION_POINTERS*) {
    InterlockedIncrement(&g_disp_count);
    return *g_null_p;  // the vectored handler itself faults
}

int mode_dispatch(const char* what, int n) {
    say("dispatch %s n=%d\n", what, n);
    if (std::strcmp(what, "filter_fault") == 0) {
        // (1) __try { null write } __except (null read) { }
        __try {
            *g_null_p = 1;
        } __except (filter_faulting()) {
            say("dispatch handler ran (unexpected)\n");
        }
    } else if (std::strcmp(what, "filter_count") == 0) {
        // (2a) the filter faults on its first n calls, then returns EXCEPTION_EXECUTE_HANDLER
        g_filter_limit = n;
        DWORD code = 0;
        __try {
            *g_null_p = 1;
        } __except (filter_counted()) {
            code = GetExceptionCode();
        }
        say("dispatch filter_count handled code=0x%08lX filter_calls=%ld\n", code, g_disp_count);
    } else if (std::strcmp(what, "filter_nest") == 0) {
        // (2b) n nested dispatches, each a fault in a function the filter of the one before calls; the innermost
        // filter handles (no filter itself faults)
        DWORD code = 0;
        __try {
            *g_null_p = 1;
        } __except (filter_nest(n)) {
            code = GetExceptionCode();
        }
        say("dispatch filter_nest handled code=0x%08lX inner=%ld\n", code, g_disp_count);
    } else if (std::strcmp(what, "throwinfo_unmapped") == 0) {
        // (3a) a C++ exception record whose ThrowInfo pointer is an address nothing maps (the low 64 KiB)
        say("dispatch result=%d\n", throwinfo_target(reinterpret_cast<const void*>(std::uintptr_t{0x8000})));
    } else if (std::strcmp(what, "throwinfo_noaccess") == 0) {
        // (3b) ... pointing into a PAGE_NOACCESS page of the guest's own VirtualAlloc region
        void* const p = VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
        say("dispatch noaccess page ok=%d\n", p != nullptr ? 1 : 0);
        say("dispatch result=%d\n", throwinfo_target(static_cast<char*>(p) + 0x100));
    } else if (std::strcmp(what, "dtor_throw") == 0) {
        // (4a) a destructor throws during the unwind of another exception (std::terminate natively)
        say("dispatch result=%d\n", dtor_throw_target());
    } else if (std::strcmp(what, "dtor_fault") == 0) {
        // (4b) a null write in a destructor during unwind, nothing of the guest handles it
        say("dispatch result=%d\n", dtor_fault_target());
    } else if (std::strcmp(what, "dtor_fault_caught") == 0) {
        // (4c) the same under an outer __except of the guest (a collided unwind natively)
        const DWORD c = seh_run([](void*) { (void)dtor_fault_target(); }, nullptr);
        say("dispatch dtor_fault_caught code=0x%08lX\n", c);
    } else if (std::strcmp(what, "catch_fault") == 0) {
        // (5a) a null write inside a catch block, nothing of the guest handles it
        say("dispatch result=%d\n", catch_fault_target());
    } else if (std::strcmp(what, "catch_fault_caught") == 0) {
        // (5b) the same under an outer __except of the guest
        const DWORD c = seh_run([](void*) { (void)catch_fault_target(); }, nullptr);
        say("dispatch catch_fault_caught code=0x%08lX\n", c);
    } else if (std::strcmp(what, "finally_fault") == 0) {
        // (5c) a null write inside a __finally run by the unwind toward an outer __except of the guest
        const DWORD c = seh_run(finally_fault_body, nullptr);
        say("dispatch finally_fault code=0x%08lX\n", c);
    } else if (std::strcmp(what, "finally_fault_top") == 0) {
        // (5d) the same with no handler of the guest (natively the __finally never runs)
        finally_fault_body(nullptr);
    } else if (std::strcmp(what, "overflow") == 0) {
        // (6a) unbounded recursion, no handler
        say("dispatch result=%d\n", recurse_deep(0));
    } else if (std::strcmp(what, "overflow_caught") == 0) {
        // (6b) unbounded recursion under an __except of the guest
        const DWORD c = seh_run([](void*) { (void)recurse_deep(0); }, nullptr);
        say("dispatch overflow_caught code=0x%08lX\n", c);
    } else if (std::strcmp(what, "overflow_filter") == 0) {
        // (6c) unbounded recursion whose __except filter itself recurses deeply
        __try {
            (void)recurse_deep(0);
        } __except (filter_recurse()) {
            say("dispatch overflow_filter handled (unexpected)\n");
        }
    } else if (std::strcmp(what, "veh") == 0) {
        // (7) a vectored handler that faults, if the function resolves at all
        using AddVeh = PVOID(WINAPI*)(ULONG, PVECTORED_EXCEPTION_HANDLER);
        const HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        const HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
        const HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        const auto a1 = k32 != nullptr ? reinterpret_cast<AddVeh>(GetProcAddress(k32, "AddVectoredExceptionHandler")) : nullptr;
        const auto a2 = kb != nullptr ? reinterpret_cast<AddVeh>(GetProcAddress(kb, "AddVectoredExceptionHandler")) : nullptr;
        const auto a3 = nt != nullptr ? reinterpret_cast<AddVeh>(GetProcAddress(nt, "RtlAddVectoredExceptionHandler")) : nullptr;
        const auto a4 = k32 != nullptr ? GetProcAddress(k32, "AddVectoredContinueHandler") : nullptr;
        say("dispatch veh resolve k32=%d kb=%d nt=%d continue=%d\n", a1 != nullptr ? 1 : 0, a2 != nullptr ? 1 : 0,
            a3 != nullptr ? 1 : 0, a4 != nullptr ? 1 : 0);
        const AddVeh add = a1 != nullptr ? a1 : (a2 != nullptr ? a2 : a3);
        if (add != nullptr) {
            const PVOID h = add(1, faulting_veh);
            say("dispatch veh registered=%d\n", h != nullptr ? 1 : 0);
            const DWORD c = seh_run([](void*) { *g_null_p = 1; }, nullptr);
            say("dispatch veh code=0x%08lX calls=%ld\n", c, g_disp_count);
        }
    } else if (std::strcmp(what, "unwind_exit") == 0) {
        // (8a) an exit unwind (RtlUnwind with no target frame): every frame's handler is called
        RtlUnwind(nullptr, nullptr, nullptr, nullptr);
        say("dispatch RtlUnwind returned\n");
    } else if (std::strcmp(what, "unwind_bad") == 0) {
        // (8b) RtlUnwind toward a target frame that is no frame (under an __except of the guest)
        const DWORD c = seh_run([](void*) { RtlUnwind(reinterpret_cast<PVOID>(std::uintptr_t{0x10}), nullptr, nullptr, nullptr); },
                                nullptr);
        say("dispatch unwind_bad code=0x%08lX\n", c);
    } else if (std::strcmp(what, "restore_misaligned") == 0) {
        // (9) RtlRestoreContext with Rip 0 and Rsp inside the guest's own stack, 4 bytes off alignment: the fault's
        // frame is no valid frame, so the dispatcher finds no handler at all
        static CONTEXT ctx;
        ULONG_PTR area[64] = {};
        RtlCaptureContext(&ctx);
        ctx.Rip = 0;
        ctx.Rsp = reinterpret_cast<DWORD64>(&area[32]) + 4;
        RtlRestoreContext(&ctx, nullptr);
        say("dispatch RtlRestoreContext returned (unexpected) %p\n", static_cast<void*>(area));
    } else {
        say("dispatch unknown case\n");
        return 2;
    }
    say("dispatch %s returned\n", what);
    return 0;
}

// ---- the EXE's own _initterm / _initterm_e imports (F1: bound to the gate-G3 counting loops) -------------------------
// "initterm <case>": the guest calls its own _initterm / _initterm_e import (the same IAT entry its CRT startup used)
// with tables it builds. The invalid ranges sit at the end of a read-write page followed by a PAGE_NOACCESS page.

volatile LONG g_it_calls = 0;
void __cdecl it_count() { InterlockedIncrement(&g_it_calls); }
int __cdecl it_e_ok() { InterlockedIncrement(&g_it_calls); return 0; }
int __cdecl it_e_fail() { InterlockedIncrement(&g_it_calls); return 42; }
void __cdecl it_fault() { InterlockedIncrement(&g_it_calls); *g_null_p = 1; }
void __cdecl it_throw() {
    InterlockedIncrement(&g_it_calls);
    if (g_disp_on != 0) {
        throw 5;
    }
}
void __cdecl it_exit() { InterlockedIncrement(&g_it_calls); std::exit(7); }
void __cdecl it_hang() { InterlockedIncrement(&g_it_calls); Sleep(INFINITE); }

struct ItRange {
    _PVFV* first;
    _PVFV* last;
};

void it_call(void* p) {
    const auto* const r = static_cast<const ItRange*>(p);
    _initterm(r->first, r->last);
}

__declspec(noinline) int it_throw_target(_PVFV* first, _PVFV* last) {
    try {
        _initterm(first, last);
        return 0;
    } catch (int x) {
        return x;
    }
}

int mode_initterm(const char* what) {
    say("initterm %s\n", what);
    auto* const page = static_cast<char*>(VirtualAlloc(nullptr, 0x2000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    DWORD old = 0;
    if (page == nullptr || VirtualProtect(page + 0x1000, 0x1000, PAGE_NOACCESS, &old) == FALSE) {
        say("initterm setup failed\n");
        return 1;
    }
    auto* const end = reinterpret_cast<_PVFV*>(page + 0x1000);  // the first entry past the read-write page
    if (std::strcmp(what, "forged") == 0) {
        static _PVFV t[] = {it_count, nullptr, it_count, it_count};
        _initterm(t, t + 4);
        say("initterm forged calls=%ld\n", g_it_calls);
    } else if (std::strcmp(what, "e_fail") == 0) {
        static _PIFV t[] = {it_e_ok, it_e_fail, it_e_ok};
        const int r = _initterm_e(t, t + 3);
        say("initterm e_fail r=%d calls=%ld\n", r, g_it_calls);
    } else if (std::strcmp(what, "null_both") == 0) {
        _initterm(nullptr, nullptr);
        say("initterm null_both calls=%ld\n", g_it_calls);
    } else if (std::strcmp(what, "null_first") == 0) {
        ItRange r{nullptr, end - 2};
        const DWORD c = seh_run(it_call, &r);
        say("initterm null_first code=0x%08lX calls=%ld\n", c, g_it_calls);
    } else if (std::strcmp(what, "reversed") == 0) {
        end[-1] = nullptr;
        ItRange r{end - 1, end - 2};
        const DWORD c = seh_run(it_call, &r);
        say("initterm reversed code=0x%08lX calls=%ld\n", c, g_it_calls);
    } else if (std::strcmp(what, "misaligned") == 0) {
        end[-2] = nullptr;
        end[-1] = nullptr;
        ItRange r{end - 2, reinterpret_cast<_PVFV*>(reinterpret_cast<char*>(end - 2) + 4)};
        const DWORD c = seh_run(it_call, &r);
        say("initterm misaligned code=0x%08lX calls=%ld\n", c, g_it_calls);
    } else if (std::strcmp(what, "fault") == 0) {
        static _PVFV t[] = {it_count, it_fault, it_count};
        ItRange r{t, t + 3};
        const DWORD c = seh_run(it_call, &r);
        say("initterm fault code=0x%08lX calls=%ld\n", c, g_it_calls);
    } else if (std::strcmp(what, "throw") == 0) {
        static _PVFV t[] = {it_count, it_throw, it_count};
        say("initterm throw caught=%d calls=%ld\n", it_throw_target(t, t + 3), g_it_calls);
    } else if (std::strcmp(what, "exit") == 0) {
        static _PVFV t[] = {it_count, it_exit, it_count};
        _initterm(t, t + 3);
        say("initterm exit returned (unexpected)\n");
    } else if (std::strcmp(what, "hang") == 0) {
        static _PVFV t[] = {it_hang};
        _initterm(t, t + 1);
        say("initterm hang returned (unexpected)\n");
    } else {
        say("initterm unknown case\n");
        return 2;
    }
    say("initterm %s returned\n", what);
    return 0;
}

// ---- runtime DLL names through every module path (F1: is_allow_listed_host_module still lists them) ---------------
// Printed pointers are classified by the runner ("modules" mode): none may lie in a HOST runtime DLL.
int mode_rtmods() {
    static const wchar_t* const kNames[] = {
        L"ucrtbase", L"ucrtbase.dll", L"UCRTBASE.DLL", L"ucrtbase.dll.", L"ucrtbase ", L"ucrtbase.DLL ",
        L"C:\\Windows\\System32\\ucrtbase.dll", L"vcruntime140.dll", L"vcruntime140_1.dll", L"msvcp140.dll",
        L"msvcp140_1.dll", L"msvcp140_2.dll", L"msvcp140_atomic_wait.dll", L"msvcp140_codecvt_ids.dll",
        L"concrt140.dll", L"api-ms-win-crt-runtime-l1-1-0.dll", L"api-ms-win-crt-heap-l1-1-0.dll",
        L"API-MS-WIN-CRT-STDIO-L1-1-0", L"ucrtbased.dll", L"vcruntime140d.dll"};
    for (const wchar_t* n : kNames) {
        char label[160];
        char nn[96];
        (void)WideCharToMultiByte(CP_ACP, 0, n, -1, nn, sizeof(nn), nullptr, nullptr);
        HMODULE h1 = GetModuleHandleW(n);
        (void)std::snprintf(label, sizeof(label), "GetModuleHandleW(%s)", nn);
        ptr(label, h1);
        HMODULE h2 = nullptr;
        const BOOL ex = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, n, &h2);
        (void)std::snprintf(label, sizeof(label), "GetModuleHandleExW(%s)[ok%d]", nn, ex ? 1 : 0);
        ptr(label, h2);
        HMODULE h3 = LoadLibraryW(n);
        (void)std::snprintf(label, sizeof(label), "LoadLibraryW(%s)", nn);
        ptr(label, h3);
        HMODULE h4 = LoadLibraryExW(n, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        (void)std::snprintf(label, sizeof(label), "LoadLibraryExW(%s,SYSTEM32)", nn);
        ptr(label, h4);
        for (HMODULE h : {h1, h2, h3, h4}) {
            if (h != nullptr) {
                (void)std::snprintf(label, sizeof(label), "GetProcAddress(%s,_initterm)", nn);
                ptr(label, reinterpret_cast<const void*>(GetProcAddress(h, "_initterm")));
                (void)std::snprintf(label, sizeof(label), "GetProcAddress(%s,malloc)", nn);
                ptr(label, reinterpret_cast<const void*>(GetProcAddress(h, "malloc")));
                break;
            }
        }
    }
    // The EXE's own _initterm import (the counting loop, host code) and what the module functions say about it.
    const void* const thunk = reinterpret_cast<const void*>(&_initterm);
    ptr("IAT(_initterm)", thunk);
    HMODULE from = nullptr;
    const BOOL fx = GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       static_cast<LPCWSTR>(thunk), &from);
    char label[96];
    (void)std::snprintf(label, sizeof(label), "GetModuleHandleExW(FROM_ADDRESS,IAT(_initterm))[ok%d]", fx ? 1 : 0);
    ptr(label, from);
    PVOID pc_base = nullptr;
    ptr("RtlPcToFileHeader(IAT(_initterm))", RtlPcToFileHeader(const_cast<void*>(thunk), &pc_base));
    if (pc_base != nullptr) {
        ptr("GetProcAddress(RtlPcToFileHeader base,_initterm)",
            reinterpret_cast<const void*>(GetProcAddress(static_cast<HMODULE>(pc_base), "_initterm")));
        ptr("GetProcAddress(RtlPcToFileHeader base,main)",
            reinterpret_cast<const void*>(GetProcAddress(static_cast<HMODULE>(pc_base), "main")));
    }
    say("rtmods done\n");
    return 0;
}

// ---- GetThreadContext and the thread-control names (X10: GetThreadContext served on the guest's own threads) --------
// "thread_ctx": the context of a spinning and of a waiting guest thread, through its handle and a duplicate; the
// pseudo handles, a finished thread and a value that was never issued; then which thread-control names resolve (the
// runner classifies the printed pointers) and whether OpenThread opens any thread of the process that is not the
// guest's own.

volatile LONG g_tc_stop = 0;
volatile LONG g_tc_spins = 0;
DWORD WINAPI tc_spin(void*) {
    while (g_tc_stop == 0) {
        InterlockedIncrement(&g_tc_spins);
    }
    return 0;
}
DWORD WINAPI tc_wait(void* e) {
    (void)WaitForSingleObject(static_cast<HANDLE>(e), INFINITE);
    return 0;
}

bool tc_in_exe(DWORD64 pc) {
    HMODULE m = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCWSTR>(static_cast<std::uintptr_t>(pc)), &m) != FALSE &&
           m == GetModuleHandleW(nullptr);
}

void tc_get(const char* what, HANDLE h, DWORD flags, DWORD64* rip) {
    alignas(16) CONTEXT c{};
    c.ContextFlags = flags;
    SetLastError(0);
    const BOOL ok = GetThreadContext(h, &c);
    const DWORD e = ok ? 0ul : GetLastError();
    say("GTC(%s) ok=%d err=%lu\n", what, ok ? 1 : 0, e);
    if (rip != nullptr) {
        *rip = ok ? c.Rip : 0u;
    }
}

int mode_thread_ctx() {
    say("thread_ctx\n");
    DWORD64 rip = 0;
    tc_get("current thread pseudo", GetCurrentThread(), CONTEXT_CONTROL, nullptr);
    tc_get("current process pseudo", GetCurrentProcess(), CONTEXT_CONTROL, nullptr);
    tc_get("never issued value", reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(0x1234)), CONTEXT_CONTROL,
           nullptr);
    tc_get("null", nullptr, CONTEXT_CONTROL, nullptr);
    // a spinning thread (guest code)
    HANDLE s = CreateThread(nullptr, 0, tc_spin, nullptr, 0, nullptr);
    while (g_tc_spins == 0) {
        Sleep(1);
    }
    say("spin SuspendThread=%ld\n", static_cast<long>(SuspendThread(s)));
    tc_get("spinning thread, suspended", s, CONTEXT_FULL, &rip);
    say("spinning thread rip_in_exe=%d\n", tc_in_exe(rip) ? 1 : 0);
    HANDLE d = nullptr;
    const BOOL dup = DuplicateHandle(GetCurrentProcess(), s, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS);
    say("DuplicateHandle(spin)=%d\n", dup ? 1 : 0);
    tc_get("spinning thread, duplicate", d, CONTEXT_FULL, &rip);
    say("duplicate rip_in_exe=%d\n", tc_in_exe(rip) ? 1 : 0);
    say("spin ResumeThread=%ld\n", static_cast<long>(ResumeThread(s)));
    g_tc_stop = 1;
    say("spin wait=%lu\n", WaitForSingleObject(s, 10000));
    tc_get("finished thread", s, CONTEXT_CONTROL, nullptr);
    (void)CloseHandle(d);
    (void)CloseHandle(s);
    tc_get("closed handle", s, CONTEXT_CONTROL, nullptr);
    // a thread blocked in a wait
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE w = CreateThread(nullptr, 0, tc_wait, ev, 0, nullptr);
    Sleep(100);
    say("wait SuspendThread=%ld\n", static_cast<long>(SuspendThread(w)));
    tc_get("waiting thread, suspended", w, CONTEXT_FULL, &rip);
    say("waiting thread rip_in_exe=%d\n", tc_in_exe(rip) ? 1 : 0);
    ptr("Rip(waiting thread)", reinterpret_cast<const void*>(static_cast<std::uintptr_t>(rip)));
    say("wait ResumeThread=%ld\n", static_cast<long>(ResumeThread(w)));
    (void)SetEvent(ev);
    say("waiter wait=%lu\n", WaitForSingleObject(w, 10000));
    (void)CloseHandle(w);
    (void)CloseHandle(ev);
    // the thread-control names
    struct Name {
        const wchar_t* mod;
        const char* fn;
    };
    static const Name kNames[] = {
        {L"kernel32.dll", "GetThreadContext"},   {L"kernel32.dll", "SetThreadContext"},
        {L"kernel32.dll", "SuspendThread"},      {L"kernel32.dll", "ResumeThread"},
        {L"kernel32.dll", "OpenThread"},         {L"kernel32.dll", "Wow64SuspendThread"},
        {L"kernel32.dll", "Wow64GetThreadContext"}, {L"kernel32.dll", "Wow64SetThreadContext"},
        {L"kernel32.dll", "QueueUserAPC"},       {L"kernel32.dll", "CreateToolhelp32Snapshot"},
        {L"kernel32.dll", "Thread32First"},      {L"kernel32.dll", "GetThreadSelectorEntry"},
        {L"kernelbase.dll", "GetThreadContext"}, {L"kernelbase.dll", "SetThreadContext"},
        {L"kernelbase.dll", "SuspendThread"},    {L"kernelbase.dll", "OpenThread"},
        {L"ntdll.dll", "NtSuspendThread"},       {L"ntdll.dll", "NtResumeThread"},
        {L"ntdll.dll", "NtAlertResumeThread"},   {L"ntdll.dll", "NtGetContextThread"},
        {L"ntdll.dll", "NtSetContextThread"},    {L"ntdll.dll", "NtOpenThread"},
        {L"ntdll.dll", "NtQueueApcThread"},      {L"ntdll.dll", "NtQueueApcThreadEx"},
        {L"ntdll.dll", "RtlRemoteCall"},         {L"ntdll.dll", "NtGetNextThread"},
        {L"ntdll.dll", "NtQuerySystemInformation"}};
    using OpenThreadFn = HANDLE(WINAPI*)(DWORD, BOOL, DWORD);
    OpenThreadFn open_thread = nullptr;
    for (const Name& n : kNames) {
        HMODULE m = GetModuleHandleW(n.mod);
        const FARPROC p = m != nullptr ? GetProcAddress(m, n.fn) : nullptr;
        char label[96];
        char mn[32];
        (void)WideCharToMultiByte(CP_ACP, 0, n.mod, -1, mn, sizeof(mn), nullptr, nullptr);
        (void)std::snprintf(label, sizeof(label), "GPA(%s!%s)", mn, n.fn);
        ptr(label, reinterpret_cast<const void*>(p));
        if (std::strcmp(n.fn, "OpenThread") == 0 && open_thread == nullptr) {
            open_thread = reinterpret_cast<OpenThreadFn>(p);
        }
    }
    // OpenThread on every thread id below 0x40000 that is not this thread: how many open, and whether SuspendThread
    // acts on one (it is resumed at once).
    unsigned opened = 0;
    unsigned suspended = 0;
    using PidOfThreadFn = DWORD(WINAPI*)(HANDLE);
    const auto pid_of_thread =
        reinterpret_cast<PidOfThreadFn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetProcessIdOfThread"));
    say("GetProcessIdOfThread resolved=%d\n", pid_of_thread != nullptr ? 1 : 0);
    if (open_thread != nullptr && pid_of_thread != nullptr) {
        const DWORD self = GetCurrentThreadId();
        for (DWORD tid = 4; tid < 0x40000u; tid += 4) {
            if (tid == self) {
                continue;
            }
            HANDLE t = open_thread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE,
                                   tid);
            if (t == nullptr) {
                continue;
            }
            const DWORD pid = pid_of_thread(t);
            if (pid == GetCurrentProcessId()) {
                ++opened;
                const DWORD r = SuspendThread(t);
                if (r != static_cast<DWORD>(-1)) {
                    ++suspended;
                    (void)ResumeThread(t);
                }
            }
            (void)CloseHandle(t);
        }
    }
    say("OpenThread resolved=%d same_process_opened=%u suspended=%u\n", open_thread != nullptr ? 1 : 0, opened,
        suspended);
    say("thread_ctx done\n");
    return 0;
}

// "susp_cap" (pass 7). Part 1: 4097 threads created suspended, none started; each issued handle is replaced by a
// duplicate (owned, not issued) so that the issued-handle table does not limit the count. Part 2: 4097 threads
// blocked in a wait, each through a duplicate as well, that the guest suspends one by one (X12: the suspension tables
// have 4096 entries). Every thread is resumed and joined. Part 3: 5000 threads created and joined one after the
// other, their handles kept open (a guest that never closes thread handles).
DWORD WINAPI cap_ret(void*) { return 0; }

HANDLE cap_dup(HANDLE h) {
    HANDLE d = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS) == FALSE) {
        d = nullptr;
    }
    (void)CloseHandle(h);
    return d;
}

int mode_susp_cap() {
    constexpr unsigned kN = 4097u;
    say("susp_cap\n");
    std::vector<HANDLE> t;
    t.reserve(kN);
    int first_fail = -1;
    DWORD fail_err = 0;
    for (unsigned i = 0; i < kN; ++i) {
        HANDLE h = CreateThread(nullptr, 64 * 1024, cap_ret, nullptr, CREATE_SUSPENDED | STACK_SIZE_PARAM_IS_A_RESERVATION,
                                nullptr);
        if (h == nullptr) {
            if (first_fail < 0) {
                first_fail = static_cast<int>(i);
                fail_err = GetLastError();
            }
            continue;
        }
        if (HANDLE d = cap_dup(h); d != nullptr) {
            t.push_back(d);
        }
    }
    say("created suspended=%zu first_fail=%d err=%lu\n", t.size(), first_fail, fail_err);
    unsigned resumed = 0;
    for (HANDLE h : t) {
        resumed += ResumeThread(h) == 1u ? 1u : 0u;
    }
    unsigned joined = 0;
    for (HANDLE h : t) {
        joined += WaitForSingleObject(h, 30000) == WAIT_OBJECT_0 ? 1u : 0u;
        (void)CloseHandle(h);
    }
    say("created suspended resumed=%u joined=%u\n", resumed, joined);
    t.clear();
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    for (unsigned i = 0; i < kN; ++i) {
        HANDLE h = CreateThread(nullptr, 64 * 1024, tc_wait, ev, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (h != nullptr) {
            if (HANDLE d = cap_dup(h); d != nullptr) {
                t.push_back(d);
            }
        }
    }
    Sleep(500);
    first_fail = -1;
    fail_err = 0;
    std::vector<HANDLE> susp;
    for (std::size_t i = 0; i < t.size(); ++i) {
        const DWORD r = SuspendThread(t[i]);
        if (r == static_cast<DWORD>(-1)) {
            if (first_fail < 0) {
                first_fail = static_cast<int>(i);
                fail_err = GetLastError();
            }
            continue;
        }
        susp.push_back(t[i]);
    }
    say("waiting threads=%zu suspended=%zu first_fail=%d err=%lu\n", t.size(), susp.size(), first_fail, fail_err);
    resumed = 0;
    for (HANDLE h : susp) {
        resumed += ResumeThread(h) == 1u ? 1u : 0u;
    }
    (void)SetEvent(ev);
    joined = 0;
    for (HANDLE h : t) {
        joined += WaitForSingleObject(h, 30000) == WAIT_OBJECT_0 ? 1u : 0u;
        (void)CloseHandle(h);
    }
    (void)CloseHandle(ev);
    say("waiting threads resumed=%u joined=%u\n", resumed, joined);
    t.clear();
    first_fail = -1;
    fail_err = 0;
    for (unsigned i = 0; i < 5000u; ++i) {
        HANDLE h = CreateThread(nullptr, 64 * 1024, cap_ret, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (h == nullptr) {
            if (first_fail < 0) {
                first_fail = static_cast<int>(i);
                fail_err = GetLastError();
            }
            continue;
        }
        (void)WaitForSingleObject(h, 30000);
        t.push_back(h);
    }
    say("sequential threads with handles kept=%zu first_fail=%d err=%lu\n", t.size(), first_fail, fail_err);
    for (HANDLE h : t) {
        (void)CloseHandle(h);
    }
    say("susp_cap done\n");
    return 0;
}

// ---- the guest heap (lead c) -----------------------------------------------------------------------------------------

void hc_line(const char* what, BOOL ok) {
    say("HC(%s) ok=%d err=%lu\n", what, ok ? 1 : 0, ok ? 0ul : GetLastError());
}

int mode_heap_calls() {
    auto* const big = static_cast<char*>(std::malloc(4u << 20));  // a large block (its own allocation)
    auto* const small = static_cast<char*>(std::malloc(64));
    if (big == nullptr || small == nullptr) {
        return 1;
    }
    std::memset(big, 1, 4u << 20);
    char* const pg = reinterpret_cast<char*>((reinterpret_cast<std::uintptr_t>(big) + 0x10000u) & ~std::uintptr_t{0xFFF});
    char* const sp = reinterpret_cast<char*>(reinterpret_cast<std::uintptr_t>(small) & ~std::uintptr_t{0xFFF});
    DWORD old = 0;
    SetLastError(0);
    hc_line("large page VirtualProtect RW", VirtualProtect(pg, 0x1000, PAGE_READWRITE, &old));
    SetLastError(0);
    hc_line("large page VirtualAlloc MEM_RESET", VirtualAlloc(pg, 0x1000, MEM_RESET, PAGE_READWRITE) != nullptr);
    SetLastError(0);
    hc_line("large page VirtualAlloc MEM_COMMIT RW|GUARD",
            VirtualAlloc(pg + 0x1000, 0x1000, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD) != nullptr);
    SetLastError(0);
    hc_line("large page VirtualProtect RW|GUARD", VirtualProtect(pg + 0x2000, 0x1000, PAGE_READWRITE | PAGE_GUARD, &old));
    SetLastError(0);
    hc_line("large page VirtualProtect READONLY", VirtualProtect(pg + 0x3000, 0x1000, PAGE_READONLY, &old));
    SetLastError(0);
    hc_line("large page VirtualFree MEM_DECOMMIT", VirtualFree(pg + 0x4000, 0x1000, MEM_DECOMMIT));
    SetLastError(0);
    hc_line("large block VirtualFree MEM_RELEASE", VirtualFree(big, 0, MEM_RELEASE));
    SetLastError(0);
    hc_line("small page VirtualProtect RW", VirtualProtect(sp, 0x1000, PAGE_READWRITE, &old));
    SetLastError(0);
    hc_line("small page VirtualAlloc MEM_RESET", VirtualAlloc(sp, 0x1000, MEM_RESET, PAGE_READWRITE) != nullptr);
    SetLastError(0);
    hc_line("small page VirtualFree MEM_DECOMMIT", VirtualFree(sp, 0x1000, MEM_DECOMMIT));
    SetLastError(0);
    hc_line("process heap page VirtualProtect RW|GUARD",
            VirtualProtect(GetProcessHeap(), 0x1000, PAGE_READWRITE | PAGE_GUARD, &old));
    std::free(small);
    say("heap_calls done\n");
    return 0;
}

// ---- the virtual-memory limit (lead d) ------------------------------------------------------------------------------

int mode_vmem_limit2() {
    constexpr SIZE_T kMaxOk = static_cast<SIZE_T>((7600000000ull / 4096u) * 4096u);
    constexpr SIZE_T kG = 0x10000u;
    std::uint32_t seed = 12345u;
    const auto rnd = [&seed]() {
        seed = seed * 1664525u + 1013904223u;
        return seed >> 8;
    };
    int fails = 0;
    int sub_release_ok = 0;
    static const int kOrder[8] = {7, 1, 5, 3, 0, 6, 2, 4};
    for (int c = 0; c < 1000; ++c) {
        void* held[8] = {};
        for (int k = 0; k < 8; ++k) {
            const SIZE_T n = 1u + rnd() % (8u << 20);
            held[k] = VirtualAlloc(nullptr, n, MEM_RESERVE | ((k & 1) != 0 ? MEM_COMMIT : 0u), PAGE_READWRITE);
            fails += held[k] == nullptr ? 1 : 0;
        }
        if (held[0] != nullptr) {
            sub_release_ok += VirtualFree(static_cast<char*>(held[0]) + 0x1000, 0, MEM_RELEASE) ? 1 : 0;
            sub_release_ok += VirtualFree(held[0], 0x1000, MEM_RELEASE) ? 1 : 0;
            (void)VirtualFree(held[0], 0x1000, MEM_DECOMMIT);
        }
        for (const int k : kOrder) {
            if (held[k] != nullptr) {
                (void)VirtualFree(held[k], 0, MEM_RELEASE);
            }
        }
    }
    say("1000 cycles of 8 reservations failed=%d sub_range_releases_ok=%d\n", fails, sub_release_ok);
    // A reservation that straddles a granule boundary at a fixed address holds both granules.
    auto* const probe = static_cast<char*>(VirtualAlloc(nullptr, 4 * kG, MEM_RESERVE, PAGE_NOACCESS));
    (void)VirtualFree(probe, 0, MEM_RELEASE);
    void* const st = VirtualAlloc(probe + kG - 0x1000, 0x2000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    say("straddling reservation ok=%d based_at_granule=%d\n", st != nullptr ? 1 : 0, st == probe ? 1 : 0);
    if (st != nullptr) {
        (void)VirtualFree(st, 0, MEM_RELEASE);
    }
    // The whole budget after all that (the account must be back at zero).
    void* const all = VirtualAlloc(nullptr, kMaxOk, MEM_RESERVE, PAGE_NOACCESS);
    say("VA(the limit after the cycles) ok=%d err=%lu\n", all != nullptr ? 1 : 0, all != nullptr ? 0ul : GetLastError());
    if (all != nullptr) {
        (void)VirtualFree(all, 0, MEM_RELEASE);
    }
    // A 4-granule probe and the rest of the budget held together (the limit is full); the probe released; then, at
    // fixed addresses inside the probe's hole only, 2 granules and a straddling 8 KiB reservation (two granules:
    // admitted, the limit is full again), then one byte anywhere (refused privately).
    constexpr SIZE_T kHeld = static_cast<SIZE_T>(((7600000000ull + kG - 1u) / kG) * kG);
    auto* const probe2 = static_cast<char*>(VirtualAlloc(nullptr, 4 * kG, MEM_RESERVE, PAGE_NOACCESS));
    void* const most = VirtualAlloc(nullptr, kHeld - 4 * kG, MEM_RESERVE, PAGE_NOACCESS);
    say("limit held as probe + rest ok=%d probe ok=%d\n", most != nullptr ? 1 : 0, probe2 != nullptr ? 1 : 0);
    (void)VirtualFree(probe2, 0, MEM_RELEASE);
    void* const upper = VirtualAlloc(probe2 + 2 * kG, 2 * kG, MEM_RESERVE, PAGE_NOACCESS);
    say("VA(2 granules in the probe's hole) ok=%d err=%lu\n", upper != nullptr ? 1 : 0, upper != nullptr ? 0ul : GetLastError());
    void* const st2 = VirtualAlloc(probe2 + kG - 0x1000, 0x2000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    say("VA(straddling 8 KiB filling the limit) ok=%d err=%lu\n", st2 != nullptr ? 1 : 0, st2 != nullptr ? 0ul : GetLastError());
    SetLastError(0);
    void* const one = VirtualAlloc(nullptr, 1, MEM_RESERVE, PAGE_NOACCESS);
    say("VA(one byte at the full limit) ok=%d err=%lu\n", one != nullptr ? 1 : 0, one != nullptr ? 0ul : GetLastError());
    for (void* r : {one, st2, upper, most}) {
        if (r != nullptr) {
            (void)VirtualFree(r, 0, MEM_RELEASE);
        }
    }
    void* const again = VirtualAlloc(nullptr, kMaxOk, MEM_RESERVE, PAGE_NOACCESS);
    say("VA(the limit at the end) ok=%d\n", again != nullptr ? 1 : 0);
    if (again != nullptr) {
        (void)VirtualFree(again, 0, MEM_RELEASE);
    }
    say("vmem_limit2 done\n");
    return 0;
}

// ---- NUL (lead e) ------------------------------------------------------------------------------------------------------

void nul_w(const char* label, const std::wstring& n) {
    SetLastError(0);
    HANDLE h = CreateFileW(n.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        say("nul4[%s] ok=0 err=%lu\n", label, GetLastError());
        return;
    }
    say("nul4[%s] ok=1 type=%lu\n", label, GetFileType(h));
    CloseHandle(h);
}

int mode_nul4() {
    nul_w("nul+200 spaces", L"nul" + std::wstring(200, L' '));
    nul_w("nul+200 periods", L"nul" + std::wstring(200, L'.'));
    nul_w("nul:+200 spaces", L"nul:" + std::wstring(200, L' '));
    nul_w("nul+300 spaces then :", L"nul" + std::wstring(300, L' ') + L":");
    nul_w("v3a_sub\\<250 a>\\..\\nul", L"v3a_sub\\" + std::wstring(250, L'a') + L"\\..\\nul");
    nul_w("v3a_sub\\<300 a>\\..\\nul", L"v3a_sub\\" + std::wstring(300, L'a') + L"\\..\\nul");
    std::wstring longp = L"v3a_sub";
    while (longp.size() < 32000u) {
        longp += L"\\x\\..";
    }
    nul_w("v3a_sub + 32000 chars of x\\.. + \\nul", longp + L"\\nul");
    nul_w("nul<U+3000>", L"nul\x3000");
    nul_w("nul<U+00A0>", L"nul\x00A0");
    nul_w("nul<TAB>", L"nul\t");
    nul_w("NuL. . .:", L"NuL. . .:");
    nul_w("nul::", L"nul::");
    nul_w("v3a_sub\\.\\nul", L"v3a_sub\\.\\nul");
    nul_w("v3a_sub\\\\nul", L"v3a_sub\\\\nul");
    nul_w(".\\nul", L".\\nul");
    nul_w("v3a_sub/../nul", L"v3a_sub/../nul");
    wchar_t cwd[MAX_PATH] = {};
    (void)GetCurrentDirectoryW(MAX_PATH, cwd);
    nul_w("\\\\?\\<cwd>\\nul", std::wstring{L"\\\\?\\"} + cwd + L"\\nul");
    nul_w("\\\\.\\<cwd>\\nul", std::wstring{L"\\\\.\\"} + cwd + L"\\nul");
    nul_w("<cwd>\\nul", std::wstring{cwd} + L"\\nul");
    // With the current directory changed into the package's subdirectory.
    const BOOL cd = SetCurrentDirectoryW(L"v3a_sub");
    say("nul4 cd v3a_sub ok=%d\n", cd ? 1 : 0);
    nul_w("(in v3a_sub) nul", L"nul");
    nul_w("(in v3a_sub) ..\\nul", L"..\\nul");
    nul_w("(in v3a_sub) ..\\v3a_data.txt", L"..\\v3a_data.txt");
    nul_w("(in v3a_sub) ..\\..\\nul", L"..\\..\\nul");
    if (cd) {
        (void)SetCurrentDirectoryW(cwd);
    }
    say("nul4 done\n");
    return 0;
}

}  // namespace

extern "C" {
#pragma const_seg(".CRT$XLC")
extern const PIMAGE_TLS_CALLBACK v3a_tls_callback2;
const PIMAGE_TLS_CALLBACK v3a_tls_callback2 = v3a_tls_cb2;
#pragma const_seg()
}
#pragma comment(linker, "/INCLUDE:v3a_tls_callback2")

int main(int argc, char** argv) {
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (argc < 2) {
        say("usage\n");
        return 2;
    }
    const char* m = argv[1];
    if (std::strcmp(m, "resume_after_exit") == 0) return mode_resume_after_exit();
    if (std::strcmp(m, "initonce_strand") == 0) return mode_strand(once_owner, once_waiter);
    if (std::strcmp(m, "execonce_strand") == 0) return mode_strand(exec_owner, exec_waiter);
    if (std::strcmp(m, "callonce_strand") == 0) return mode_strand(call_owner, call_waiter);
    if (std::strcmp(m, "stdin_strand") == 0) return mode_strand(nullptr, stdin_reader);
    if (std::strcmp(m, "vmem") == 0) return mode_vmem();
    if (std::strcmp(m, "paths") == 0) return mode_paths();
    if (std::strcmp(m, "escape") == 0) return mode_escape();
    if (std::strcmp(m, "handles") == 0 && argc >= 5) return mode_handles(parse_handle(argv[2]), parse_handle(argv[3]), parse_handle(argv[4]));
    if (std::strcmp(m, "term_dup") == 0) return mode_term_dup();
    if (std::strcmp(m, "modules") == 0) return mode_modules();
    if (std::strcmp(m, "regclose") == 0) return mode_regclose();
    if (std::strcmp(m, "suspend_counts") == 0) return mode_suspend_counts();
    if (std::strcmp(m, "tp_exit") == 0) return mode_tp_exit();
    if (std::strcmp(m, "surface") == 0) return mode_surface(argc >= 3 ? std::atoi(argv[2]) : 5);
    if (std::strcmp(m, "stale") == 0) return mode_stale(argc, argv);
    if (std::strcmp(m, "std_close") == 0) return mode_std_close();
    if (std::strcmp(m, "stale_work") == 0 && argc >= 3) {
        // A PTP_WORK value printed by "surface" of an EARLIER guest (natively: an address that means
        // nothing in this process). Only this guest may be affected by what it does with it.
        auto* const wk = reinterpret_cast<PTP_WORK>(parse_handle(argv[2]));
        say("submitting a stale work item\n");
        seh_line("SubmitThreadpoolWork(stale work)", [](void* p) { SubmitThreadpoolWork(static_cast<PTP_WORK>(p)); }, wk);
        seh_line("WaitForThreadpoolWorkCallbacks(stale work)",
                 [](void* p) { WaitForThreadpoolWorkCallbacks(static_cast<PTP_WORK>(p), FALSE); }, wk);
        seh_line("CloseThreadpoolWork(stale work)", [](void* p) { CloseThreadpoolWork(static_cast<PTP_WORK>(p)); }, wk);
        say("stale_work done\n");
        return 0;
    }
    if (std::strcmp(m, "forged_work") == 0 && argc >= 4) {
        // A PTP_WORK the guest made up itself: a block of its own memory. argv[2] is a handle value
        // the guest was never given; argv[3] != 0 also closes the work object.
        static ForgedWork fw{};
        fw.cb = &forged_cb;
        fw.idle = parse_handle(argv[2]);
        auto* const wk = reinterpret_cast<PTP_WORK>(&fw);
        say("submitting a forged work item\n");
        SubmitThreadpoolWork(wk);
        WaitForThreadpoolWorkCallbacks(wk, FALSE);
        if (std::atoi(argv[3]) != 0) {
            say("closing the forged work item\n");
            CloseThreadpoolWork(wk);
        }
        say("forged_work done\n");
        return 0;
    }
    if (std::strcmp(m, "tp_misuse") == 0) return mode_tp_misuse();
    if (std::strcmp(m, "tp_flood") == 0) return mode_tp_flood(true);
    if (std::strcmp(m, "tp_flood_strand") == 0) return mode_tp_flood(false);
    if (std::strcmp(m, "tp_cancel") == 0) return mode_tp_cancel();
    if (std::strcmp(m, "exit_in_work") == 0) return mode_exit_in_work();
    if (std::strcmp(m, "tp_race") == 0) return mode_tp_race(false);
    if (std::strcmp(m, "tp_race_strand") == 0) return mode_tp_race(true);
    if (std::strcmp(m, "iocp_strand") == 0) return mode_strand(nullptr, w_iocp);
    if (std::strcmp(m, "iocpex_strand") == 0) return mode_strand(nullptr, w_iocpex);
    if (std::strcmp(m, "connectpipe_strand") == 0) return mode_strand(nullptr, w_connectpipe);
    if (std::strcmp(m, "writepipe_strand") == 0) return mode_strand(nullptr, w_writepipe);
    if (std::strcmp(m, "readpipe_strand") == 0) return mode_strand(nullptr, w_readpipe);
    if (std::strcmp(m, "waitaddr_strand") == 0) return mode_strand(nullptr, w_waitaddr);
    if (std::strcmp(m, "sigwait_strand") == 0) return mode_strand(nullptr, w_sigwait);
    if (std::strcmp(m, "sleepex_strand") == 0) return mode_strand(nullptr, w_sleepex);
    if (std::strcmp(m, "waitmultiex_strand") == 0) return mode_strand(nullptr, w_waitmultiex);
    if (std::strcmp(m, "dirchange_strand") == 0) return mode_strand(nullptr, w_dirchange);
    if (std::strcmp(m, "crtstdin_strand") == 0) return mode_strand(nullptr, w_crtstdin);
    if (std::strcmp(m, "tpwait_strand") == 0) return mode_strand(nullptr, w_tpwait);
    if (std::strcmp(m, "once_misuse") == 0) return mode_once_misuse();
    if (std::strcmp(m, "once_lowbits") == 0) return mode_once_lowbits();
    if (std::strcmp(m, "vmem2") == 0) return mode_vmem2();
    if (std::strcmp(m, "vmem_text") == 0) return mode_vmem_text();
    if (std::strcmp(m, "vp_probe") == 0) return mode_vp_probe();
    if (std::strcmp(m, "paths2") == 0) return mode_paths2();
    if (std::strcmp(m, "sweep") == 0) return mode_sweep();
    if (std::strcmp(m, "resume_late") == 0) return mode_resume_late();
    if (std::strcmp(m, "vmem_host") == 0) return mode_vmem_host();
    if (std::strcmp(m, "vmem_edges") == 0) return mode_vmem_edges();
    if (std::strcmp(m, "vmem_img") == 0) return mode_vmem_img();
    if (std::strcmp(m, "vmem_limit") == 0) return mode_vmem_limit();
    if (std::strcmp(m, "vmem_race") == 0) return mode_vmem_race();
    if (std::strcmp(m, "vmem_hold") == 0 && argc >= 3) return mode_vmem_hold(argv[2]);
    if (std::strcmp(m, "prot_exit") == 0 && argc >= 3) return mode_prot_exit(argv[2]);
    if (std::strcmp(m, "nul_forms") == 0) return mode_nul_forms();
    if (std::strcmp(m, "nul_create") == 0) return mode_nul_create();
    if (std::strcmp(m, "paths3") == 0) return mode_paths3();
    if (std::strcmp(m, "escape2") == 0) return mode_escape2();
    if (std::strcmp(m, "tp_cancel2") == 0) return mode_tp_cancel2();
    if (std::strcmp(m, "resolve4") == 0) return mode_resolve4();
    if (std::strcmp(m, "stack_guard") == 0 && argc >= 3) return mode_stack_guard(argv[2], argc >= 4 ? argv[3] : nullptr);
    if (std::strcmp(m, "eh") == 0 && argc >= 3) return mode_eh(argv[2], argc >= 4 ? argv[3] : nullptr);
    if (std::strcmp(m, "unwind_readfile") == 0) return mode_unwind_readfile();
    if (std::strcmp(m, "dispatch") == 0 && argc >= 3) return mode_dispatch(argv[2], argc >= 4 ? std::atoi(argv[3]) : 0);
    if (std::strcmp(m, "initterm") == 0 && argc >= 3) return mode_initterm(argv[2]);
    if (std::strcmp(m, "rtmods") == 0) return mode_rtmods();
    if (std::strcmp(m, "thread_ctx") == 0) return mode_thread_ctx();
    if (std::strcmp(m, "susp_cap") == 0) return mode_susp_cap();
    if (std::strcmp(m, "heap_calls") == 0) return mode_heap_calls();
    if (std::strcmp(m, "vmem_limit2") == 0) return mode_vmem_limit2();
    if (std::strcmp(m, "nul4") == 0) return mode_nul4();
    if (std::strcmp(m, "fault") == 0) {
        (void)mode_surface(2);
        *static_cast<volatile int*>(nullptr) = 1;
        return 0;
    }
    if (std::strcmp(m, "exitcall") == 0) {
        (void)mode_surface(2);
        std::exit(4);
    }
    if (std::strcmp(m, "sleepy") == 0) {
        (void)mode_surface(2);
        Sleep(INFINITE);
        return 0;
    }
    say("unknown mode\n");
    return 2;
}
