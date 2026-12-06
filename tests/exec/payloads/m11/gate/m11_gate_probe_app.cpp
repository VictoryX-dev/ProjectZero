// SPDX-License-Identifier: GPL-3.0-or-later
// M11-A WP-G2 gate conformance guests: small ordinary /MD programs, no Project Zero headers.
//
//   PZ_GATE_MARKER    prints the marker line and returns 0 (shipped WITHOUT a manifest: G1 fails).
//   PZ_GATE_UNLISTED  prints the marker line and calls GetComputerNameW, an import no provider
//                     lists (G2 fails; the marker must never appear).
//   PZ_GATE_FAULT     registers a window class, creates a (never shown) window, then writes
//                     through a null pointer (an unhandled EXCEPTION_ACCESS_VIOLATION).
//   PZ_GATE_DYNLOOKUP looks up a KERNEL32 export at run time (GetModuleHandleW + GetProcAddress):
//                     --present  GetComputerNameW, which kernel32.dll exports natively but no
//                                provider gives guests (a refusal: G4 fails naming it);
//                     --present-ntdll  ntdll!NtCreateThreadEx (same rule for an ntdll handle);
//                     --absent   PzGateNoSuchExport, which kernel32.dll does not export either (an
//                                optional-API probe: G4 passes, the miss is G4 evidence).
//                     Prints "lookup=null" / "lookup=found" and returns 0 either way.
//   PZ_GATE_STRAND    starts a thread that spins in pure user code (no system call, so cooperative
//                     cancellation cannot end it), waits until it runs, and returns 0 from main.
//
// The marker line "PZ_GATE_GUEST_RAN" is how tests prove a guest was (not) executed.

#include <Windows.h>

#include <cstdio>
#include <cstring>

#if defined(PZ_GATE_STRAND)
#include <intrin.h>
#endif

#if defined(PZ_GATE_FAULT)
namespace {
LRESULT CALLBACK FaultWindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    return DefWindowProcW(hwnd, message, wparam, lparam);
}
}  // namespace
#endif

#if defined(PZ_GATE_STRAND)
namespace {
volatile long g_spinner_running = 0;
volatile long g_stop_spinning = 0;  // never set: the thread only ends with the host process

DWORD WINAPI Spinner(LPVOID) {
    g_spinner_running = 1;
    while (g_stop_spinning == 0) {
        _mm_pause();
    }
    return 0;
}
}  // namespace
#endif

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    std::puts("PZ_GATE_GUEST_RAN");
    std::fflush(stdout);
#if defined(PZ_GATE_DYNLOOKUP)
    const bool ntdll = argc > 1 && std::strcmp(argv[1], "--present-ntdll") == 0;
    const char* name = ntdll ? "NtCreateThreadEx"
                             : ((argc > 1 && std::strcmp(argv[1], "--present") == 0) ? "GetComputerNameW"
                                                                                       : "PzGateNoSuchExport");
    HMODULE module = GetModuleHandleW(ntdll ? L"ntdll.dll" : L"kernel32.dll");
    if (module == nullptr) {
        std::puts("module handle unavailable");
        return 2;
    }
    FARPROC p = GetProcAddress(module, name);
    std::printf("lookup %s: %s\n", name, p == nullptr ? "lookup=null" : "lookup=found");
    std::fflush(stdout);
    return 0;
#elif defined(PZ_GATE_STRAND)
    HANDLE t = CreateThread(nullptr, 0, &Spinner, nullptr, 0, nullptr);
    if (t == nullptr) {
        return 2;
    }
    while (g_spinner_running == 0) {
        _mm_pause();
    }
    std::puts("spinner running; returning from main");
    std::fflush(stdout);
    return 0;
#elif defined(PZ_GATE_UNLISTED)
    wchar_t name[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD size = MAX_COMPUTERNAME_LENGTH + 1;
    return GetComputerNameW(name, &size) != FALSE ? 0 : 1;
#elif defined(PZ_GATE_FAULT)
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &FaultWindowProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"M11GateFaultWindow";
    if (RegisterClassExW(&wc) == 0) {
        return 2;
    }
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"M11 gate fault guest", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                CW_USEDEFAULT, 320, 240, nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd == nullptr) {
        return 3;
    }
    std::puts("window created; writing through a null pointer");
    std::fflush(stdout);
    volatile int* p = nullptr;
    *p = 42;
    return 4;
#else
    return 0;
#endif
}
