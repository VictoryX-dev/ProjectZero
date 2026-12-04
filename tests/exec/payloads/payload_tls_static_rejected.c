// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

/* Minimal PE32+ static TLS layout for /NODEFAULTLIB so link.exe emits IMAGE_DIRECTORY_ENTRY_TLS.
   This module is NEVER executed; it verifies PeParser + ModuleLoader deterministic rejection. */
typedef struct PzImageTlsDirectory64 {
    uint64_t StartAddressOfRawData;
    uint64_t EndAddressOfRawData;
    uint64_t AddressOfIndex;
    uint64_t AddressOfCallBacks;
    uint32_t SizeOfZeroFill;
    uint32_t Characteristics;
} PzImageTlsDirectory64;

uint32_t _tls_index = 0;

#pragma section(".tls$", read, write)
__declspec(allocate(".tls$")) uint64_t g_tls_raw_start = 0x1122334455667788ULL;
__declspec(allocate(".tls$")) uint64_t g_tls_raw_end = 0ULL;

#pragma data_seg(".rdata$T")
const PzImageTlsDirectory64 _tls_used = {
    (uint64_t)&g_tls_raw_start,
    (uint64_t)&g_tls_raw_end,
    (uint64_t)&_tls_index,
    0ULL,
    16u,
    0u
};
#pragma data_seg()

__declspec(thread) uint64_t g_static_tls_var = 42ULL;

__declspec(dllexport) uint64_t pz_static_tls_entry(uint64_t x) {
    g_static_tls_var += x;
    return g_static_tls_var;
}
