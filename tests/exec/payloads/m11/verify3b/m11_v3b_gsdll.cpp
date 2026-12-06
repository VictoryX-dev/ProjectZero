// SPDX-License-Identifier: GPL-3.0-or-later
// Verifier V3-B, pass 3: a guest DLL whose own image carries the /GS check (X4 false-negative probe). Loaded by
// m11_v3b_app.exe x_gs_dll; v3b_gs_overrun copies past a 16-byte stack buffer, so the DLL's statically linked
// __report_gsfailure ends the process (natively a fast fail, STATUS_STACK_BUFFER_OVERRUN).
#include <windows.h>

#include <cstddef>
#include <cstring>

extern "C" __declspec(dllexport) __declspec(noinline) void v3b_gs_overrun(const char* src, std::size_t n) {
    char buf[16];
    std::memcpy(buf, src, n);
    volatile char sink = buf[0];
    (void)sink;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
