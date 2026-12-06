// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A WP-E2 / ADR-062 regression guest: an x64 /MD console program that imports
// _set_SSE2_enable from api-ms-win-crt-math-l1-1-0.dll. The UCRT declares that function for x86 only
// and the x64 ucrtbase.dll does not export it, so the x64 import library has no entry for it; this
// guest links against a one-entry import library generated from a .def file at build time
// (cmake/m11_abi.cmake). Natively the loader refuses to start the program (missing entry point);
// pz_m11_abi_tests checks that the guest-private runtime rejects the import and the load fails.

#include <cstdio>

extern "C" __declspec(dllimport) int __cdecl _set_SSE2_enable(int flag);

int main() {
    std::printf("sse2=%d\n", _set_SSE2_enable(1));
    return 0;
}
