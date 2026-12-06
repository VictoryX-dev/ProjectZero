// SPDX-License-Identifier: GPL-3.0-or-later
/* M11-A WP-T (ADR-060 item 2) freestanding static-TLS payload that fills its own per-thread block
   with a non-zero pattern. A later module leased the same donor slot must never observe these bytes.

   Layout: an explicit IMAGE_TLS_DIRECTORY64 (no CRT) whose template is
     offset 0:      _tls_start (8 bytes, non-zero)
     offset 8/16+:  g_fill[0x3000] (__declspec(thread), first byte non-zero)
   so the block covers offset 0x100 that payload_tls_static_rejected.dll addresses. */

#include <intrin.h>
#include <stdint.h>

#pragma section(".tls", read, write)
#pragma section(".tls$ZZZZ", read, write)
#pragma section(".rdata$T", read)

typedef struct PzImageTlsDirectory64 {
    uint64_t StartAddressOfRawData;
    uint64_t EndAddressOfRawData;
    uint64_t AddressOfIndex;
    uint64_t AddressOfCallBacks;
    uint32_t SizeOfZeroFill;
    uint32_t Characteristics;
} PzImageTlsDirectory64;

__declspec(allocate(".tls")) uint64_t _tls_start = 0x5A5A5A5A5A5A5A5AULL;
__declspec(allocate(".tls$ZZZZ")) uint64_t _tls_end = 0ULL;

uint32_t _tls_index = 0u;

__declspec(allocate(".rdata$T"))
const PzImageTlsDirectory64 _tls_used = {
    (uint64_t)(uintptr_t)&_tls_start,
    (uint64_t)(uintptr_t)&_tls_end,
    (uint64_t)(uintptr_t)&_tls_index,
    0ULL,
    0u,
    0u
};

#define PZ_POLLUTER_FILL_BYTES 0x3000u

__declspec(thread) unsigned char g_fill[PZ_POLLUTER_FILL_BYTES] = {0xC7u};

/* Fills this thread's g_fill with the low byte of `pattern`; returns the per-thread address of
   g_fill[0] (inside the host donor block). */
__declspec(dllexport) uint64_t pz_m11_tls_pollute(uint64_t pattern) {
    volatile const PzImageTlsDirectory64* keep_tls = &_tls_used;
    (void)keep_tls;
    __stosb(g_fill, (unsigned char)(pattern & 0xFFu), PZ_POLLUTER_FILL_BYTES);
    return (uint64_t)(uintptr_t)&g_fill[0];
}

/* Returns this thread's g_fill[index] (index < 0x3000), or 0xFFFF for an out-of-range index. */
__declspec(dllexport) uint64_t pz_m11_tls_read_fill(uint64_t index) {
    volatile const PzImageTlsDirectory64* keep_tls = &_tls_used;
    (void)keep_tls;
    if (index >= PZ_POLLUTER_FILL_BYTES) {
        return 0xFFFFULL;
    }
    return (uint64_t)g_fill[index];
}

/* Returns the per-thread address of g_fill[0] without modifying anything. */
__declspec(dllexport) uint64_t pz_m11_tls_fill_address(uint64_t unused) {
    (void)unused;
    return (uint64_t)(uintptr_t)&g_fill[0];
}
