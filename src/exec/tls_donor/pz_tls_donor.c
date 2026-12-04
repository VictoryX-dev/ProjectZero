// SPDX-License-Identifier: GPL-3.0-or-later
// Project Zero — OS-Sanctioned Host Static-TLS Donor DLL (ADR-032)
// Minimal host support DLL providing a >= 64 KiB, 64-byte-aligned .tls slot managed
// exclusively by Windows ntdll.dll (via MSVC's standard tlssup.obj IMAGE_TLS_DIRECTORY64).
// Zero undocumented TEB / gs:[58h] intrinsics and zero .text patching!

#include <stddef.h>
#include <stdint.h>

extern unsigned long _tls_index;
extern char _tls_start;
extern char _tls_end;

// Compiler-emitted __declspec(thread) storage lands in .tls$ (64-byte aligned) at an
// exact offset `g_pz_tls_storage_secrel` from `_tls_start` (offset 0 of the .tls template).
// 65536 bytes of storage guarantees total per-thread donor TLS capacity >= 64 KiB from offset 0.
__declspec(thread) __declspec(align(64))
unsigned char g_pz_tls_slot_storage[65536] = {
    0xC3u, 0x3Cu, 0x50u, 0x5Au, 0x54u, 0x4Cu, 0x53u, 0x44u,
    0x4Fu, 0x4Eu, 0x4Fu, 0x52u, 0x01u, 0x02u, 0x03u, 0x04u
};

static size_t g_pz_tls_storage_secrel = 0;
static int g_pz_tls_secrel_valid = 0;

__declspec(dllexport) uint32_t pz_donor_get_tls_index(void) {
    return (uint32_t)_tls_index;
}

__declspec(dllexport) uint32_t pz_donor_get_storage_offset(void) {
    return (uint32_t)g_pz_tls_storage_secrel;
}

__declspec(dllexport) void* pz_donor_get_thread_block(void) {
    if (!g_pz_tls_secrel_valid) {
        return (void*)0;
    }
    return (void*)(g_pz_tls_slot_storage - g_pz_tls_storage_secrel);
}

int __stdcall DllMain(void* hinst, uint32_t reason, void* reserved) {
    (void)hinst;
    (void)reserved;
    if (reason == 1u) {  // DLL_PROCESS_ATTACH
        static const unsigned char kSentinel[16] = {
            0xC3u, 0x3Cu, 0x50u, 0x5Au, 0x54u, 0x4Cu, 0x53u, 0x44u,
            0x4Fu, 0x4Eu, 0x4Fu, 0x52u, 0x01u, 0x02u, 0x03u, 0x04u
        };
        const unsigned char* const tls_base = (const unsigned char*)&_tls_start;
        const unsigned char* const tls_end = (const unsigned char*)&_tls_end;
        if (tls_end <= tls_base) {
            return 0;
        }
        const size_t total_len = (size_t)(tls_end - tls_base);
        // Scan 64-byte aligned offsets in [_tls_start, _tls_end) for g_pz_tls_slot_storage.
        for (size_t off = 0u; off + 65536u <= total_len; off += 64u) {
            int match = 1;
            for (size_t j = 0u; j < 16u; ++j) {
                if (tls_base[off + j] != kSentinel[j]) {
                    match = 0;
                    break;
                }
            }
            if (match) {
                g_pz_tls_storage_secrel = off;
                g_pz_tls_secrel_valid = 1;
                return 1;
            }
        }
        return 0;
    }
    return 1;
}
