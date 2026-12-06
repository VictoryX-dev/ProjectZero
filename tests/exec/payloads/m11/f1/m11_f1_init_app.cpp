// SPDX-License-Identifier: GPL-3.0-or-later
// F1 (gate G3 evidence in the guest-private runtime): a stock /MD console program whose static
// initializers end the process in the ways the CRT startup's initializer tables can end. argv[1]
// picks the behaviour; the initializers read it through the runtime's __argc / __argv, which the
// CRT startup configures in its own .CRT$XI initializer before the ones below run.
//
//   tables      main prints the number of non-null entries of the EXE's C (.CRT$XI) and C++
//               (.CRT$XC) initializer tables - the entries its CRT startup runs through
//               _initterm_e and _initterm - and returns 0
//   ok          main prints "ok" and returns 0
//   fault       a C++ dynamic initializer writes through a null pointer
//   throw       a C++ dynamic initializer throws an exception that nothing catches
//   exit7       a C++ dynamic initializer calls exit(7)
//   initterm_e  a C initializer (.CRT$XIU, run by _initterm_e) returns non-zero
//
// Every initializer that ends the process first prints one line and flushes it.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

extern "C" {
using PIFV = int(__cdecl*)();
using PVFV = void(__cdecl*)();
// The bounds of the EXE's initializer tables (defined by the CRT startup objects linked into it).
extern PIFV __xi_a[];
extern PIFV __xi_z[];
extern PVFV __xc_a[];
extern PVFV __xc_z[];
}

namespace {

bool mode_is(const char* m) {
    return __argc > 1 && std::strcmp(__argv[1], m) == 0;
}

void say(const char* s) {
    std::fputs(s, stdout);
    std::fflush(stdout);
}

int __cdecl c_init() {
    if (mode_is("initterm_e")) {
        say("c initializer returns 1\n");
        return 1;
    }
    return 0;
}

struct CppInit {
    CppInit() {
        if (mode_is("fault")) {
            say("c++ initializer faults\n");
            *static_cast<volatile int*>(nullptr) = 1;
        }
        if (mode_is("throw")) {
            say("c++ initializer throws\n");
            throw std::runtime_error{"from a static initializer"};
        }
        if (mode_is("exit7")) {
            say("c++ initializer calls exit(7)\n");
            std::exit(7);
        }
    }
};

CppInit g_init;

}  // namespace

#pragma section(".CRT$XIU", long, read)
extern "C" __declspec(allocate(".CRT$XIU")) const PIFV f1_c_init = c_init;

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "tables") == 0) {
        unsigned xi = 0;
        unsigned xc = 0;
        for (PIFV* p = __xi_a; p < __xi_z; ++p) {
            xi += (*p != nullptr) ? 1u : 0u;
        }
        for (PVFV* p = __xc_a; p < __xc_z; ++p) {
            xc += (*p != nullptr) ? 1u : 0u;
        }
        std::printf("xi=%u xc=%u\n", xi, xc);
        return 0;
    }
    std::printf("%s\n", argc > 1 ? argv[1] : "no mode");
    return 0;
}
