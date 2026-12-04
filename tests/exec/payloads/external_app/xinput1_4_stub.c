// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

__declspec(dllexport) uint32_t __stdcall XInputGetState(uint32_t dwUserIndex, void* pState) {
    (void)dwUserIndex;
    (void)pState;
    return 0u;
}

__declspec(dllexport) uint32_t __stdcall XInputSetState(uint32_t dwUserIndex, void* pVibration) {
    (void)dwUserIndex;
    (void)pVibration;
    return 0u;
}
