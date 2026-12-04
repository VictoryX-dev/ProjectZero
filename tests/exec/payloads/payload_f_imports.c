// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

int _fltused = 1;

__declspec(dllimport) int64_t pz_host_add_i64(int64_t a, int64_t b);
__declspec(dllimport) double pz_host_mix_f64(double a, double b);
__declspec(dllimport) uint64_t pz_host_reenter_guest(uint64_t depth, uint64_t val);
__declspec(dllimport) void pz_host_record_step(uint32_t step);

__declspec(dllexport) int64_t pz_f_call_imports(int64_t a, int64_t b) {
    pz_host_record_step(1u);
    const int64_t sum = pz_host_add_i64(a, b);
    pz_host_record_step(2u);
    return sum * 2;
}

__declspec(dllexport) double pz_f_mix_imports(double a, double b) {
    return pz_host_mix_f64(a, b);
}

__declspec(dllexport) uint64_t pz_f_reentrant(uint64_t depth, uint64_t val) {
    pz_host_record_step((uint32_t)(100u + depth));
    if (depth == 0ULL) {
        return val + 7ULL;
    }
    return pz_host_reenter_guest(depth - 1ULL, val + 10ULL);
}
