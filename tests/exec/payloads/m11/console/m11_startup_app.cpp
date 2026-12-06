// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 11-A startup-flavour guest: an ordinary MSVC /MD program (no Project Zero headers),
// built four times with PZ_STARTUP_<flavour> selecting main / wmain / WinMain / wWinMain. It is
// started with the arguments `alpha "beta gamma"` and exits with 50 + flavour when the CRT
// startup handed it exactly those arguments (and, for WinMain, the right instance handle).

#include <Windows.h>

#include <cstdlib>
#include <cstring>
#include <cwchar>

namespace {

void atexit_probe() {}

}  // namespace

#if defined(PZ_STARTUP_MAIN)
int main(int argc, char** argv) {
    std::atexit(atexit_probe);
    const bool ok = argc == 3 && std::strcmp(argv[1], "alpha") == 0 && std::strcmp(argv[2], "beta gamma") == 0 &&
                    argv[3] == nullptr;
    return ok ? 51 : 1;
}
#elif defined(PZ_STARTUP_WMAIN)
int wmain(int argc, wchar_t** argv) {
    std::atexit(atexit_probe);
    const bool ok = argc == 3 && std::wcscmp(argv[1], L"alpha") == 0 && std::wcscmp(argv[2], L"beta gamma") == 0 &&
                    argv[3] == nullptr && __argc == 3 && __wargv != nullptr;
    return ok ? 52 : 1;
}
#elif defined(PZ_STARTUP_WINMAIN)
int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous, LPSTR cmdline, int show) {
    (void)show;
    std::atexit(atexit_probe);
    const bool ok = instance == GetModuleHandleW(nullptr) && previous == nullptr && cmdline != nullptr &&
                    std::strcmp(cmdline, "alpha \"beta gamma\"") == 0;
    return ok ? 53 : 1;
}
#elif defined(PZ_STARTUP_WWINMAIN)
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, LPWSTR cmdline, int show) {
    (void)show;
    std::atexit(atexit_probe);
    const bool ok = instance == GetModuleHandleW(nullptr) && previous == nullptr && cmdline != nullptr &&
                    std::wcscmp(cmdline, L"alpha \"beta gamma\"") == 0;
    return ok ? 54 : 1;
}
#else
#error "define one of PZ_STARTUP_MAIN / _WMAIN / _WINMAIN / _WWINMAIN"
#endif
