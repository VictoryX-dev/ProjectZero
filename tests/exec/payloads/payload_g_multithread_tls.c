// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

__declspec(dllimport) uint64_t pz_host_tls_get(uint32_t slot);
__declspec(dllimport) void pz_host_tls_set(uint32_t slot, uint64_t value);

__declspec(dllexport) uint64_t pz_g_tls_roundtrip(uint32_t slot, uint64_t value) {
    pz_host_tls_set(slot, value);
    const uint64_t read_back = pz_host_tls_get(slot);
    return read_back ^ 0x55AA55AA55AA55AAULL;
}
