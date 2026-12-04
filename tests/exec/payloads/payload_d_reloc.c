// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

typedef uint64_t (*RelocOpFn)(uint64_t);

__declspec(noinline) static uint64_t op_add13(uint64_t x) {
    return x + 13ULL;
}

__declspec(noinline) static uint64_t op_mul5(uint64_t x) {
    return x * 5ULL;
}

static const uint64_t g_reloc_const = 0x1020304050607080ULL;

/* Volatile global function & data pointers force IMAGE_REL_BASED_DIR64 entries in .reloc under /O2 */
static RelocOpFn volatile g_fn_table[2] = { &op_add13, &op_mul5 };
static const uint64_t* volatile g_const_ptr = &g_reloc_const;

__declspec(dllexport) uint64_t pz_d_reloc_eval(uint64_t x) {
    const uint64_t a = g_fn_table[0](x);
    const uint64_t b = g_fn_table[1](a);
    return b ^ *g_const_ptr;
}
