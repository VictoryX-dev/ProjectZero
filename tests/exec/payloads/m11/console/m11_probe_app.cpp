// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A probe guest: an ordinary MSVC /MD console program (no Project Zero headers).
//
// It imports KERNEL32!GetComputerNameW, which the M11-A guest-process import policy does not
// list: loaded with the default providers it must be refused at load time with a structured error
// naming that module and symbol. Tests that attach a provider binding GetComputerNameW use it to
// check that the guest observes one last-error value per thread, whichever layer set it:
//   (a) a Win32ShimContext function (SetEvent on an invalid handle),
//   (b) a host-forwarded KERNEL32 function (MultiByteToWideChar with invalid flags),
//   (c) another provider that reports failure with ::SetLastError (GetComputerNameW).

#include <Windows.h>

#include <cstdio>

int main() {
    SetLastError(0);
    const BOOL a = SetEvent(reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(0x7FFF0F00u)));
    const DWORD ea = GetLastError();

    SetLastError(0);
    const int b = MultiByteToWideChar(CP_UTF8, 0x1000u, "x", 1, nullptr, 0);
    const DWORD eb = GetLastError();

    SetLastError(0);
    wchar_t name[64] = {};
    DWORD n = 64;
    const BOOL c = GetComputerNameW(name, &n);
    const DWORD ec = GetLastError();

    std::printf("last-error a=%d:%lu b=%d:%lu c=%d:%lu\n", a, ea, b, eb, c, ec);
    std::fflush(stdout);
    // Exit code: bit 0 = (a) observed ERROR_INVALID_HANDLE, bit 1 = (b) observed
    // ERROR_INVALID_FLAGS, bit 2 = (c) observed the provider's 0xBEEF.
    int mask = 0;
    mask |= (a == FALSE && ea == ERROR_INVALID_HANDLE) ? 1 : 0;
    mask |= (b == 0 && eb == ERROR_INVALID_FLAGS) ? 2 : 0;
    mask |= (c == FALSE && ec == 0xBEEFu) ? 4 : 0;
    return mask;
}
