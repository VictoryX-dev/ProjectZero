// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef PZ_TESTS_EXEC_PAYLOADS_COMMON_H
#define PZ_TESTS_EXEC_PAYLOADS_COMMON_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PzSmallStruct1 {
    uint8_t a;
} PzSmallStruct1;

typedef struct PzSmallStruct2 {
    uint16_t a;
} PzSmallStruct2;

typedef struct PzSmallStruct4 {
    uint16_t a;
    uint16_t b;
} PzSmallStruct4;

typedef struct PzSmallStruct8 {
    uint32_t a;
    uint32_t b;
} PzSmallStruct8;

typedef struct PzLargeStruct24 {
    uint64_t x;
    uint64_t y;
    uint64_t z;
} PzLargeStruct24;

/* Reference functions in pz_payload_reference */
uint64_t pz_ref_a_add_u64(uint64_t a, uint64_t b);
int64_t pz_ref_a_mul_add_i64(int64_t a, int64_t b, int64_t c);

uint64_t pz_ref_b_many_int_args(
    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
    uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
    uint64_t a8, uint64_t a9);

double pz_ref_b_simd_mix_f64(
    double d0, double d1, double d2, double d3,
    double d4, double d5, double d6, double d7);

uint64_t pz_ref_b_structs(
    PzSmallStruct1 s1,
    PzSmallStruct2 s2,
    PzSmallStruct4 s4,
    PzSmallStruct8 s8,
    PzLargeStruct24 s24);

uint64_t pz_ref_c_read_rdata(uint32_t idx);
uint64_t pz_ref_c_accumulate_bss(uint32_t idx, uint64_t val);

uint64_t pz_ref_d_reloc_eval(uint64_t x);
uint64_t pz_ref_e_nested_fib(uint32_t n);

#ifdef __cplusplus
}
#endif

#endif /* PZ_TESTS_EXEC_PAYLOADS_COMMON_H */
