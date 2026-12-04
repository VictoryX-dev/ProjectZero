// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz_payload_common.h"

uint64_t pz_ref_a_add_u64(uint64_t a, uint64_t b) {
    return a + b;
}

int64_t pz_ref_a_mul_add_i64(int64_t a, int64_t b, int64_t c) {
    return a * b + c;
}

uint64_t pz_ref_b_many_int_args(
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
    uint64_t a8, uint64_t a9) {
    return a0 * 1ULL + a1 * 2ULL + a2 * 3ULL + a3 * 4ULL +
           a4 * 5ULL + a5 * 6ULL + a6 * 7ULL + a7 * 8ULL +
           a8 * 9ULL + a9 * 10ULL;
}

double pz_ref_b_simd_mix_f64(
    double d0, double d1, double d2, double d3,
    double d4, double d5, double d6, double d7) {
    double acc = d0 * 1.1 + d1 * 2.2 + d2 * 3.3 + d3 * 4.4;
    double v0 = d4 * 0.5 + d5 * 0.25;
    double v1 = d6 * 0.125 + d7 * 0.0625;
    return acc + v0 + v1;
}

uint64_t pz_ref_b_structs(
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

uint64_t pz_ref_c_read_rdata(uint32_t idx) {
    static const uint64_t table[8] = {
        0x1111111111111111ULL,
        0x2222222222222222ULL,
        0x3333333333333333ULL,
        0x4444444444444444ULL,
        0x5555555555555555ULL,
        0x6666666666666666ULL,
        0x7777777777777777ULL,
        0x8888888888888888ULL,
    };
    return table[idx & 7u] ^ 0x00000000CAFEBABEULL;
}

uint64_t pz_ref_c_accumulate_bss(uint32_t idx, uint64_t val) {
    static uint64_t buckets[512] = {0};
    const uint32_t slot = idx & 511u;
    buckets[slot] += val;
    return buckets[slot];
}

uint64_t pz_ref_d_reloc_eval(uint64_t x) {
    const uint64_t a = x + 13ULL;
    const uint64_t b = a * 5ULL;
    return b ^ 0x1020304050607080ULL;
}

static uint64_t ref_fib_inner(uint32_t n, uint64_t salt) {
    if (n <= 1u) {
        return (uint64_t)n + salt;
    }
    return ref_fib_inner(n - 1u, salt + 1u) + ref_fib_inner(n - 2u, 0u);
}

uint64_t pz_ref_e_nested_fib(uint32_t n) {
    return ref_fib_inner(n, 0ULL);
}
