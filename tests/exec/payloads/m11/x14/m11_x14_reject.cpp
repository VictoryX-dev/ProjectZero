// SPDX-License-Identifier: GPL-3.0-or-later
// Fix package X14 guest whose load fails after the private runtime was prepared: an ordinary MSVC /MD console
// program (its CRT start-up imports _initterm / _initterm_e, so the initializer loops are placed while the private
// runtime is prepared) that also imports KERNEL32!GetComputerNameW, which the guest-process import policy does not
// serve - GuestProcess::load fails on it after the loops were placed. pz_m11_x14_tests checks that teardown of
// such a guest leaves no loop page and no registered function table behind.

#include <Windows.h>

#include <cstdio>

int main() {
    wchar_t name[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
    std::printf("named=%d\n", GetComputerNameW(name, &n) != FALSE ? 1 : 0);
    return 0;
}
