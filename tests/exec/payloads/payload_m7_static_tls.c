// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

int _fltused = 1;

#pragma section(".tls", read, write)
#pragma section(".tls$ZZZ", read, write)
#pragma section(".tls$ZZZZ", read, write)
#pragma section(".rdata$T", read)

typedef void(__stdcall* PIMAGE_TLS_CALLBACK_FN)(void* dll_handle, uint32_t reason, void* reserved);

typedef struct PzImageTlsDirectory64 {
    uint64_t StartAddressOfRawData;
    uint64_t EndAddressOfRawData;
    uint64_t AddressOfIndex;
    uint64_t AddressOfCallBacks;
    uint32_t SizeOfZeroFill;
    uint32_t Characteristics;
} PzImageTlsDirectory64;

__declspec(allocate(".tls")) uint64_t _tls_start = 0ULL;
__declspec(allocate(".tls$ZZZZ")) uint64_t _tls_end = 0ULL;

uint32_t _tls_index = 0u;

static volatile long g_proc_attach_count = 0;
static volatile long g_thread_attach_count = 0;
static volatile long g_thread_detach_count = 0;
static volatile long g_proc_detach_count = 0;
static volatile uintptr_t g_last_callback_base = 0;

static void __stdcall tls_callback_primary(void* dll_handle, uint32_t reason, void* reserved) {
    (void)reserved;
    g_last_callback_base = (uintptr_t)dll_handle;
    if (reason == 1u) {        // DLL_PROCESS_ATTACH
        _InterlockedIncrement(&g_proc_attach_count);
    } else if (reason == 2u) { // DLL_THREAD_ATTACH
        _InterlockedIncrement(&g_thread_attach_count);
    } else if (reason == 3u) { // DLL_THREAD_DETACH
        _InterlockedIncrement(&g_thread_detach_count);
    } else if (reason == 0u) { // DLL_PROCESS_DETACH
        _InterlockedIncrement(&g_proc_detach_count);
    }
}

__declspec(allocate(".rdata$T"))
static const PIMAGE_TLS_CALLBACK_FN g_tls_callbacks[2] = {
    tls_callback_primary,
    (PIMAGE_TLS_CALLBACK_FN)0
};

__declspec(allocate(".rdata$T"))
const PzImageTlsDirectory64 _tls_used = {
    (uint64_t)(uintptr_t)&_tls_start,
    (uint64_t)(uintptr_t)&_tls_end,
    (uint64_t)(uintptr_t)&_tls_index,
    (uint64_t)(uintptr_t)&g_tls_callbacks[0],
    0u,
    0u
};

// Static-TLS variables: initialized scalar, 64-byte aligned SIMD block, and zero-init tail.
__declspec(thread) uint64_t g_tls_scalar = 0x1122334455667788ULL;
__declspec(thread) __declspec(align(64)) uint64_t g_tls_simd64[8] = {
    1ULL, 2ULL, 3ULL, 4ULL, 5ULL, 6ULL, 7ULL, 8ULL
};
__declspec(thread) uint64_t g_tls_zero_tail[16];

typedef struct PzM7TlsExerciseResult {
    uint64_t initial_scalar;
    uint64_t mutated_scalar;
    uint64_t simd_addr_mod64;
    uint64_t simd_xor_sum;
    uint64_t zero_tail_nonzero_count;
    uint32_t tls_index_value;
    uint32_t proc_attach_count;
    uint32_t thread_attach_count;
    uint32_t thread_detach_count;
    uint32_t proc_detach_count;
    uint32_t reserved;
    uint64_t last_callback_base;
} PzM7TlsExerciseResult;

__declspec(dllexport) uint64_t pz_m7_tls_exercise(uint64_t thread_seed, uint64_t out_ptr) {
    // Keep _tls_used referenced so /OPT:REF never strips the TLS directory.
    volatile const PzImageTlsDirectory64* keep_tls = &_tls_used;
    (void)keep_tls;

    PzM7TlsExerciseResult* out = (PzM7TlsExerciseResult*)(uintptr_t)out_ptr;
    if (out == (PzM7TlsExerciseResult*)0) {
        return 1ULL;
    }

    out->initial_scalar = g_tls_scalar;
    g_tls_scalar ^= (thread_seed * 0x9E3779B97F4A7C15ULL);
    out->mutated_scalar = g_tls_scalar;

    const uintptr_t simd_addr = (uintptr_t)&g_tls_simd64[0];
    out->simd_addr_mod64 = (uint64_t)(simd_addr & 63ULL);

    uint64_t xor_sum = 0ULL;
    for (uint32_t i = 0; i < 8u; ++i) {
        g_tls_simd64[i] += (thread_seed + (uint64_t)i);
        xor_sum ^= g_tls_simd64[i];
    }
    out->simd_xor_sum = xor_sum;

    uint64_t nz = 0ULL;
    for (uint32_t i = 0; i < 16u; ++i) {
        if (g_tls_zero_tail[i] != 0ULL) {
            ++nz;
        }
        g_tls_zero_tail[i] = thread_seed + (uint64_t)i;
    }
    out->zero_tail_nonzero_count = nz;
    out->tls_index_value = _tls_index;
    out->proc_attach_count = (uint32_t)g_proc_attach_count;
    out->thread_attach_count = (uint32_t)g_thread_attach_count;
    out->thread_detach_count = (uint32_t)g_thread_detach_count;
    out->proc_detach_count = (uint32_t)g_proc_detach_count;
    out->last_callback_base = (uint64_t)g_last_callback_base;
    return 0ULL;
}

__declspec(dllexport) uint64_t pz_m7_tls_get_callback_counts(uint64_t out_counts_ptr) {
    uint32_t* counts = (uint32_t*)(uintptr_t)out_counts_ptr;
    if (counts == (uint32_t*)0) {
        return 1ULL;
    }
    counts[0] = (uint32_t)g_proc_attach_count;
    counts[1] = (uint32_t)g_thread_attach_count;
    counts[2] = (uint32_t)g_thread_detach_count;
    counts[3] = (uint32_t)g_proc_detach_count;
    return 0ULL;
}
