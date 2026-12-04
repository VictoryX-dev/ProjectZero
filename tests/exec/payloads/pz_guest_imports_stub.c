// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

int _fltused = 1;

__declspec(dllexport) int64_t pz_host_add_i64(int64_t a, int64_t b) {
    return a + b;
}

__declspec(dllexport) double pz_host_mix_f64(double a, double b) {
    return a * 1.5 + b;
}

__declspec(dllexport) uint64_t pz_host_reenter_guest(uint64_t depth, uint64_t val) {
    return depth + val;
}

__declspec(dllexport) uint64_t pz_host_tls_get(uint32_t slot) {
    (void)slot;
    return 0;
}

__declspec(dllexport) void pz_host_tls_set(uint32_t slot, uint64_t value) {
    (void)slot;
    (void)value;
}

__declspec(dllexport) void pz_host_record_step(uint32_t step) {
    (void)step;
}

__declspec(dllexport) int32_t pz_k_event_set(uint64_t handle) {
    (void)handle;
    return 0;
}

__declspec(dllexport) int32_t pz_k_event_wait(uint64_t handle, uint32_t timeout_ms) {
    (void)handle;
    (void)timeout_ms;
    return 0;
}

__declspec(dllexport) int32_t pz_k_mutex_lock(uint64_t handle, uint32_t timeout_ms) {
    (void)handle;
    (void)timeout_ms;
    return 0;
}

__declspec(dllexport) int32_t pz_k_mutex_unlock(uint64_t handle) {
    (void)handle;
    return 0;
}

__declspec(dllexport) int32_t pz_k_sem_wait(uint64_t handle, uint32_t timeout_ms) {
    (void)handle;
    (void)timeout_ms;
    return 0;
}

__declspec(dllexport) int32_t pz_k_sem_release(uint64_t handle, uint32_t count) {
    (void)handle;
    (void)count;
    return 0;
}

__declspec(dllexport) uint64_t pz_k_async_read_and_wait(
    uint64_t file_handle,
    uint64_t offset,
    uint64_t byte_count,
    void* dest_buf) {
    (void)file_handle;
    (void)offset;
    (void)byte_count;
    (void)dest_buf;
    return 0;
}

__declspec(dllexport) void* pz_k_get_shared_buffer(uint32_t worker_idx) {
    (void)worker_idx;
    return (void*)0;
}

__declspec(dllexport) void pz_k_report_checksum(uint32_t worker_idx, uint64_t fnv1a, uint64_t crc64) {
    (void)worker_idx;
    (void)fnv1a;
    (void)crc64;
}

__declspec(dllexport) uint64_t pz_g_run_compute_and_render(
    const void* input_data,
    uint32_t byte_count,
    uint32_t seed) {
    (void)input_data;
    (void)byte_count;
    (void)seed;
    return 0;
}

__declspec(dllexport) void* pz_g_get_readback_buffer(void) {
    return (void*)0;
}

__declspec(dllexport) uint64_t pz_g_m6_submit_scene_frame(
    const void* guest_cmd_stream,
    uint32_t stream_bytes,
    uint32_t frame_index) {
    (void)guest_cmd_stream;
    (void)stream_bytes;
    (void)frame_index;
    return 0ULL;
}

__declspec(dllexport) uint64_t pz_g_m6_pump_and_present(
    uint64_t frame_index,
    uint64_t asset_handle) {
    (void)frame_index;
    (void)asset_handle;
    return 0ULL;
}

__declspec(dllexport) uint64_t pz_guest_poll_gamepad(
    uint32_t port_index,
    void* out_snapshot) {
    (void)port_index;
    (void)out_snapshot;
    return 0ULL;
}

__declspec(dllexport) uint64_t pz_guest_submit_audio_frames(
    uint32_t voice_id,
    const float* interleaved_stereo_f32,
    uint32_t frame_count,
    float gain) {
    (void)voice_id;
    (void)interleaved_stereo_f32;
    (void)frame_count;
    (void)gain;
    return 0ULL;
}
