// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

static uint64_t fib_inner(uint32_t n, uint64_t salt) {
    if (n <= 1u) {
        return (uint64_t)n + salt;
    }
    return fib_inner(n - 1u, salt + 1u) + fib_inner(n - 2u, 0u);
}

__declspec(dllexport) uint64_t pz_e_nested_fib(uint32_t n) {
    return fib_inner(n, 0ULL);
}
