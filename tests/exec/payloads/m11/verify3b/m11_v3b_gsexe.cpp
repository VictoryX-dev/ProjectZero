// SPDX-License-Identifier: GPL-3.0-or-later
// Verifier V3-B, pass 3: an EXE that imports m11_v3b_gsdll.dll statically and makes the DLL's own /GS check fail
// (X4 false-negative probe; a guest cannot LoadLibrary an application DLL in private mode).
#include <windows.h>

#include <cstddef>
#include <cstring>

extern "C" __declspec(dllimport) void v3b_gs_overrun(const char* src, std::size_t n);

static void say(const char* s) {
    DWORD w = 0;
    const HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    WriteFile(h, s, static_cast<DWORD>(std::strlen(s)), &w, nullptr);
    WriteFile(h, "\n", 1, &w, nullptr);
}

static char g_src[128];

int main() {
    std::memset(g_src, 'A', sizeof g_src);
    say("stack buffer overrun in a DLL");
    v3b_gs_overrun(g_src, 64);
    say("returned (should not print)");
    return 89;
}
