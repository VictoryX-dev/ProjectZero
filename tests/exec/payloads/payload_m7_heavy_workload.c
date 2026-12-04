// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

int _fltused = 1;

__declspec(dllimport) uint64_t pz_guest_poll_gamepad(
    uint32_t port_index,
    void* out_snapshot);
__declspec(dllimport) uint64_t pz_guest_submit_audio_frames(
    uint32_t voice_id,
    const float* interleaved_stereo_f32,
    uint32_t frame_count,
    float gain);
__declspec(dllimport) void pz_k_report_checksum(
    uint32_t worker_idx,
    uint64_t fnv1a,
    uint64_t crc64);

#pragma section(".tls", read, write)
#pragma section(".tls$ZZZ", read, write)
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

__declspec(allocate(".tls")) uint64_t _tls_start = 0ULL;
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

__declspec(thread) __declspec(align(64)) float g_worker_audio_scratch[256 * 2];
__declspec(thread) uint64_t g_worker_tick_counter = 0ULL;

typedef struct PzM7HeavyWorkerArgs {
    uint32_t worker_index;
    uint32_t frame_index;
    uint32_t audio_frames;
    uint32_t submit_audio;
    uint64_t out_gamepad_ptr;
} PzM7HeavyWorkerArgs;

__declspec(dllexport) uint64_t pz_m7_heavy_worker_tick(uint64_t args_ptr, uint64_t unused) {
    (void)unused;
    volatile const PzImageTlsDirectory64* keep_tls = &_tls_used;
    (void)keep_tls;

    const PzM7HeavyWorkerArgs* args = (const PzM7HeavyWorkerArgs*)(uintptr_t)args_ptr;
    if (args == (const PzM7HeavyWorkerArgs*)0) {
        return 1ULL;
    }

    ++g_worker_tick_counter;

    if (args->out_gamepad_ptr != 0ULL) {
        (void)pz_guest_poll_gamepad(args->worker_index & 3u, (void*)(uintptr_t)args->out_gamepad_ptr);
    }

    if (args->submit_audio != 0u && args->audio_frames > 0u && args->audio_frames <= 256u) {
        const float base = 0.05f * (float)((args->frame_index + args->worker_index) & 7u);
        for (uint32_t i = 0; i < args->audio_frames; ++i) {
            const float s = (i & 16u) ? base : -base;
            g_worker_audio_scratch[i * 2u + 0u] = s;
            g_worker_audio_scratch[i * 2u + 1u] = s * 0.8f;
        }
        (void)pz_guest_submit_audio_frames(
            args->worker_index & 31u,
            &g_worker_audio_scratch[0],
            args->audio_frames,
            0.25f);
    }

    pz_k_report_checksum(args->worker_index, g_worker_tick_counter, (uint64_t)args->frame_index);
    return 0ULL;
}
