// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

__declspec(dllimport) uint64_t pz_k_async_read_and_wait(
    uint64_t file_handle,
    uint64_t offset,
    uint64_t byte_count,
    void* dest_buf);
__declspec(dllimport) void* pz_k_get_shared_buffer(uint32_t worker_idx);
__declspec(dllimport) void pz_k_report_checksum(uint32_t worker_idx, uint64_t fnv1a, uint64_t crc64);
__declspec(dllimport) uint64_t pz_g_m6_submit_scene_frame(
    const void* guest_cmd_stream,
    uint32_t stream_bytes,
    uint32_t frame_index);
__declspec(dllimport) uint64_t pz_g_m6_pump_and_present(
    uint64_t frame_index,
    uint64_t asset_handle);

typedef struct PzM6SceneArgs {
    uint64_t file_handle;
    uint64_t asset_handle;
    uint64_t cmd_stream_ptr;
    uint32_t cmd_stream_bytes;
    uint32_t file_bytes;
    uint32_t frame_index;
    uint32_t reserved;
} PzM6SceneArgs;

static uint64_t fnv1a_64(const uint8_t* data, uint32_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (uint32_t i = 0; i < len; ++i) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

__declspec(dllexport) uint64_t pz_m6_scene_entry(uint64_t args_ptr, uint64_t unused) {
    (void)unused;
    const PzM6SceneArgs* args = (const PzM6SceneArgs*)(uintptr_t)args_ptr;
    if (args == (const PzM6SceneArgs*)0) {
        return 1ULL;
    }

    if (args->file_handle != 0ULL && args->file_bytes > 0u) {
        void* shared = pz_k_get_shared_buffer(0u);
        if (shared == (void*)0) {
            return 2ULL;
        }
        const uint64_t read_bytes = pz_k_async_read_and_wait(
            args->file_handle, 0ULL, (uint64_t)args->file_bytes, shared);
        if (read_bytes != (uint64_t)args->file_bytes) {
            return 3ULL;
        }
        const uint64_t hash = fnv1a_64((const uint8_t*)shared, args->file_bytes);
        pz_k_report_checksum(0u, hash, read_bytes);
    }

    const void* stream_ptr = (const void*)(uintptr_t)args->cmd_stream_ptr;
    if (stream_ptr != (const void*)0 && args->cmd_stream_bytes > 0u) {
        const uint64_t rc_submit = pz_g_m6_submit_scene_frame(
            stream_ptr, args->cmd_stream_bytes, args->frame_index);
        if (rc_submit != 0ULL) {
            return 100ULL + rc_submit;
        }
    }

    const uint64_t rc_present = pz_g_m6_pump_and_present(
        (uint64_t)args->frame_index, args->asset_handle);
    if (rc_present != 0ULL) {
        return 200ULL + rc_present;
    }

    return 0ULL;
}
