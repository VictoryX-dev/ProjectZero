// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

__declspec(noinline) static uint64_t nested_fault_frame(uint32_t depth, volatile uint64_t* target) {
    volatile uint64_t frame_tag = 1ULL;
    if (depth > 0u) {
        return nested_fault_frame(depth - 1u, target) + frame_tag;
    }
    if (target == (volatile uint64_t*)0) {
        return *target + frame_tag;  /* Controlled AV fault for SEH unwind test */
    }
    return *target + 42ULL;
}

__declspec(dllexport) uint64_t pz_h_unwind_or_fault(uint32_t depth, uint64_t safe_or_zero) {
    volatile uint64_t local_val = safe_or_zero;
    if (safe_or_zero == 0ULL) {
        return nested_fault_frame(depth, (volatile uint64_t*)0);
    }
    return nested_fault_frame(depth, &local_val);
}
