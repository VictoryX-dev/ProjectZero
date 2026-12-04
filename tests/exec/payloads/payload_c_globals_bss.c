// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

static const uint64_t g_rdata_table[8] = {
    0x1111111111111111ULL,
    0x2222222222222222ULL,
    0x3333333333333333ULL,
    0x4444444444444444ULL,
    0x5555555555555555ULL,
    0x6666666666666666ULL,
    0x7777777777777777ULL,
    0x8888888888888888ULL,
};

static uint64_t g_data_seed = 0x00000000CAFEBABEULL;
static uint64_t g_bss_buckets[512];  /* Zero-initialized .bss (VirtualSize > SizeOfRawData) */

__declspec(dllexport) uint64_t pz_c_read_rdata(uint32_t idx) {
    return g_rdata_table[idx & 7u] ^ g_data_seed;
}

__declspec(dllexport) uint64_t pz_c_accumulate_bss(uint32_t idx, uint64_t val) {
    const uint32_t slot = idx & 511u;
    g_bss_buckets[slot] += val;
    return g_bss_buckets[slot];
}

__declspec(dllexport) uint64_t pz_c_read_bss(uint32_t idx) {
    return g_bss_buckets[idx & 511u];
}
