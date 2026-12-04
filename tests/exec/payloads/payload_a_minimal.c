// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

__declspec(dllexport) uint64_t pz_a_add_u64(uint64_t a, uint64_t b) {
    return a + b;
}

__declspec(dllexport) int64_t pz_a_mul_add_i64(int64_t a, int64_t b, int64_t c) {
    return a * b + c;
}
