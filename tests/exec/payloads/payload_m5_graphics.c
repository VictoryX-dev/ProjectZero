// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

__declspec(dllimport) uint64_t pz_k_async_read_and_wait(
    uint64_t file_handle,
    uint64_t offset,
    uint64_t byte_count,
    void* dest_buf);
__declspec(dllimport) void* pz_k_get_shared_buffer(uint32_t worker_idx);
__declspec(dllimport) uint64_t pz_g_run_compute_and_render(
    const void* input_data,
    uint32_t byte_count,
    uint32_t seed);
__declspec(dllimport) void* pz_g_get_readback_buffer(void);
__declspec(dllimport) void pz_k_report_checksum(uint32_t worker_idx, uint64_t fnv1a, uint64_t crc64);

typedef struct PzM5GuestArgs {
    uint64_t file_handle;
    uint32_t byte_count;
    uint32_t seed;
} PzM5GuestArgs;

static uint64_t fnv1a_64(const uint8_t* data, uint32_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (uint32_t i = 0; i < len; ++i) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

__declspec(dllexport) uint64_t pz_m5_graphics_entry(uint64_t args_ptr, uint64_t unused) {
    (void)unused;
    const PzM5GuestArgs* args = (const PzM5GuestArgs*)(uintptr_t)args_ptr;
    if (args == (const PzM5GuestArgs*)0) {
        return 1ULL;
    }

    void* guest_buf = pz_k_get_shared_buffer(0u);
    if (guest_buf == (void*)0) {
        return 2ULL;
    }

    const uint64_t read_bytes = pz_k_async_read_and_wait(
        args->file_handle, 0ULL, (uint64_t)args->byte_count, guest_buf);
    if (read_bytes != (uint64_t)args->byte_count) {
        return 3ULL;
    }

    const uint64_t out_bytes = pz_g_run_compute_and_render(
        guest_buf, args->byte_count, args->seed);
    if (out_bytes == 0ULL) {
        return 4ULL;
    }

    const void* rb_buf = pz_g_get_readback_buffer();
    if (rb_buf == (const void*)0) {
        return 5ULL;
    }

    const uint64_t hash = fnv1a_64((const uint8_t*)rb_buf, (uint32_t)out_bytes);
    pz_k_report_checksum(0u, hash, out_bytes);
    return 0ULL;
}
