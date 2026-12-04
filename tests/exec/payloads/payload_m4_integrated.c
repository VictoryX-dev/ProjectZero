// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

__declspec(dllimport) int32_t pz_k_event_set(uint64_t handle);
__declspec(dllimport) int32_t pz_k_event_wait(uint64_t handle, uint32_t timeout_ms);
__declspec(dllimport) int32_t pz_k_mutex_lock(uint64_t handle, uint32_t timeout_ms);
__declspec(dllimport) int32_t pz_k_mutex_unlock(uint64_t handle);
__declspec(dllimport) int32_t pz_k_sem_wait(uint64_t handle, uint32_t timeout_ms);
__declspec(dllimport) int32_t pz_k_sem_release(uint64_t handle, uint32_t count);
__declspec(dllimport) uint64_t pz_k_async_read_and_wait(
    uint64_t file_handle,
    uint64_t offset,
    uint64_t byte_count,
    void* dest_buf);
__declspec(dllimport) void* pz_k_get_shared_buffer(uint32_t worker_idx);
__declspec(dllimport) void pz_k_report_checksum(uint32_t worker_idx, uint64_t fnv1a, uint64_t crc64);

typedef struct PzM4WorkerArgs {
    uint32_t worker_idx;
    uint32_t chunk_size;
    uint64_t file_handle;
    uint64_t file_offset;
    uint64_t start_event;
    uint64_t done_event;
    uint64_t mutex_handle;
    uint64_t sem_handle;
} PzM4WorkerArgs;

static uint64_t compute_fnv1a(const uint8_t* data, uint32_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (uint32_t i = 0; i < len; ++i) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t compute_crc64(const uint8_t* data, uint32_t len) {
    uint64_t crc = 0xFFFFFFFFFFFFFFFFULL;
    for (uint32_t i = 0; i < len; ++i) {
        crc ^= (uint64_t)data[i];
        for (int b = 0; b < 8; ++b) {
            const uint64_t mask = (uint64_t)(-(int64_t)(crc & 1ULL));
            crc = (crc >> 1) ^ (0xC96C5795D7870F42ULL & mask);
        }
    }
    return crc ^ 0xFFFFFFFFFFFFFFFFULL;
}

__declspec(dllexport) uint64_t pz_m4_worker_entry(uint64_t args_ptr, uint64_t unused) {
    (void)unused;
    const PzM4WorkerArgs* args = (const PzM4WorkerArgs*)(uintptr_t)args_ptr;
    if (args == (const PzM4WorkerArgs*)0) {
        return 1ULL;
    }

    if (pz_k_event_wait(args->start_event, 5000u) != 0) {
        return 2ULL;
    }
    if (pz_k_sem_wait(args->sem_handle, 5000u) != 0) {
        return 3ULL;
    }

    void* buf = pz_k_get_shared_buffer(args->worker_idx);
    if (buf == (void*)0) {
        (void)pz_k_sem_release(args->sem_handle, 1u);
        return 4ULL;
    }

    const uint64_t bytes_read = pz_k_async_read_and_wait(
        args->file_handle,
        args->file_offset,
        (uint64_t)args->chunk_size,
        buf);
    if (bytes_read != (uint64_t)args->chunk_size) {
        (void)pz_k_sem_release(args->sem_handle, 1u);
        return 5ULL;
    }

    const uint64_t fnv = compute_fnv1a((const uint8_t*)buf, args->chunk_size);
    const uint64_t crc = compute_crc64((const uint8_t*)buf, args->chunk_size);

    if (pz_k_mutex_lock(args->mutex_handle, 5000u) != 0) {
        (void)pz_k_sem_release(args->sem_handle, 1u);
        return 6ULL;
    }
    pz_k_report_checksum(args->worker_idx, fnv, crc);
    (void)pz_k_mutex_unlock(args->mutex_handle);

    (void)pz_k_sem_release(args->sem_handle, 1u);
    (void)pz_k_event_set(args->done_event);
    return 0ULL;
}

__declspec(dllexport) uint64_t pz_m4_noncooperative_spin(uint64_t ready_event, uint64_t unused) {
    (void)unused;
    (void)pz_k_event_set(ready_event);
    volatile uint64_t spin = 1ULL;
    while (spin != 0ULL) {
        /* Intentionally non-cooperative infinite loop for StrandedOnShutdown test */
    }
    return 0ULL;
}
