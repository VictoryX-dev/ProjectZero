// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>
#include "pz_payload_common.h"

int _fltused = 1;

__declspec(dllexport) uint64_t pz_b_many_int_args(
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
    uint64_t a8, uint64_t a9) {
    return a0 * 1ULL + a1 * 2ULL + a2 * 3ULL + a3 * 4ULL +
           a4 * 5ULL + a5 * 6ULL + a6 * 7ULL + a7 * 8ULL +
           a8 * 9ULL + a9 * 10ULL;
}

__declspec(dllexport) double pz_b_simd_mix_f64(
    double d0, double d1, double d2, double d3,
    double d4, double d5, double d6, double d7) {
    /* Force nonvolatile XMM6-XMM15 usage via chained dependent values */
    volatile double acc = d0 * 1.1 + d1 * 2.2 + d2 * 3.3 + d3 * 4.4;
    double v0 = d4 * 0.5 + d5 * 0.25;
    double v1 = d6 * 0.125 + d7 * 0.0625;
    return acc + v0 + v1;
}

__declspec(dllexport) uint64_t pz_b_structs(
    PzSmallStruct1 s1,
    PzSmallStruct2 s2,
    PzSmallStruct4 s4,
    PzSmallStruct8 s8,
    PzLargeStruct24 s24) {
    return (uint64_t)s1.a + (uint64_t)s2.a +
           ((uint64_t)s4.a << 8) + (uint64_t)s4.b +
           ((uint64_t)s8.a ^ (uint64_t)s8.b) +
           (s24.x + s24.y * 3ULL + s24.z * 7ULL);
}
