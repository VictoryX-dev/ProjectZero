// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

int _fltused = 1;

// Host imports (pz_guest_imports.dll)
__declspec(dllimport) uint64_t pz_guest_poll_gamepad(uint32_t port, void* out_snap);
__declspec(dllimport) uint64_t pz_guest_submit_audio_frames(
    uint32_t voice_id, const float* samples, uint32_t frames, float gain);
__declspec(dllimport) void pz_k_report_checksum(uint32_t worker_idx, uint64_t fnv1a, uint64_t crc64);

// Guest-to-guest DLL imports (payload_m8_engine_lib.dll — named + @6 NONAME ordinal!)
__declspec(dllimport) void pz_eng_mat4_mul(const float* a, const float* b, float* out);
__declspec(dllimport) uint32_t pz_eng_frustum_cull_batch(
    const float* spheres_xyzw, uint32_t count, float max_radius, uint32_t* out_visible_indices);
__declspec(dllimport) uint32_t pz_eng_generate_bc1_checker(
    uint32_t width, uint32_t height, uint16_t c0, uint16_t c1, uint8_t* out_blocks, uint32_t cap);
__declspec(dllimport) uint32_t pz_eng_build_pzsh_shader(
    uint32_t stage, uint32_t variant, uint8_t* out_buf, uint32_t out_cap);
__declspec(dllimport) uint32_t pz_eng_synth_audio_chord(
    uint32_t frame_count, uint32_t sample_offset, float gain, float* out_stereo_f32);
__declspec(dllimport) uint64_t pz_eng_fnv1a64(const uint8_t* data, uint32_t len);

// Explicit Win64 PE static-TLS directory + callback
typedef void(__stdcall* PIMAGE_TLS_CALLBACK_FN)(void* dll_handle, uint32_t reason, void* reserved);

typedef struct PzImageTlsDirectory64 {
    uint64_t StartAddressOfRawData;
    uint64_t EndAddressOfRawData;
    uint64_t AddressOfIndex;
    uint64_t AddressOfCallBacks;
    uint32_t SizeOfZeroFill;
    uint32_t Characteristics;
} PzImageTlsDirectory64;

#pragma section(".tls", read, write)
#pragma section(".tls$ZZZ", read, write)
#pragma section(".tls$ZZZZ", read, write)
#pragma section(".rdata$T", read)

__declspec(allocate(".tls")) uint64_t _tls_start = 0ULL;
__declspec(allocate(".tls$ZZZZ")) uint64_t _tls_end = 0ULL;
uint32_t _tls_index = 0u;

static volatile long g_proc_attach = 0;
static volatile long g_thread_attach = 0;

static void __stdcall m8_tls_cb(void* h, uint32_t reason, void* res) {
    (void)h; (void)res;
    if (reason == 1u) _InterlockedIncrement(&g_proc_attach);
    else if (reason == 2u) _InterlockedIncrement(&g_thread_attach);
}

__declspec(allocate(".rdata$T"))
static const PIMAGE_TLS_CALLBACK_FN g_tls_callbacks[2] = { m8_tls_cb, (PIMAGE_TLS_CALLBACK_FN)0 };

__declspec(allocate(".rdata$T"))
const PzImageTlsDirectory64 _tls_used = {
    (uint64_t)(uintptr_t)&_tls_start,
    (uint64_t)(uintptr_t)&_tls_end,
    (uint64_t)(uintptr_t)&_tls_index,
    (uint64_t)(uintptr_t)&g_tls_callbacks[0],
    0u, 0u
};

__declspec(thread) uint64_t g_worker_tls_seed = 0x4D38'544C'5300'0001ULL;

typedef struct PzGuestAppCallbacks {
    uint64_t magic;
    uint64_t version;
    uint64_t worker_fn_addr;
    uint64_t build_shaders_fn_addr;
    uint64_t build_bc1_fn_addr;
    uint64_t tick_fn_addr;
    uint64_t tls_proc_attach_count;
} PzGuestAppCallbacks;

typedef struct PzGuestAppTickArgs {
    uint32_t frame_index;
    uint32_t object_count;
    uint64_t gamepad_buf_ptr;
    float* audio_out_buf;
    uint32_t audio_frames;
    uint32_t visible_count_out;
    uint64_t state_checksum_out;
} PzGuestAppTickArgs;

__declspec(dllexport) uint64_t pz_guest_worker_thread_entry(uint64_t arg0, uint64_t arg1) {
    (void)arg1;
    g_worker_tls_seed ^= (arg0 + 1ULL) * 0x9E3779B97F4A7C15ULL;
    const uint64_t h = pz_eng_fnv1a64((const uint8_t*)&g_worker_tls_seed, (uint32_t)sizeof(g_worker_tls_seed));
    pz_k_report_checksum((uint32_t)(arg0 & 3ULL), h, g_worker_tls_seed);
    return h;
}

__declspec(dllexport) uint32_t pz_guest_build_shaders(
    uint32_t stage, uint32_t variant, uint8_t* out_buf, uint32_t out_cap) {
    return pz_eng_build_pzsh_shader(stage, variant, out_buf, out_cap);
}

__declspec(dllexport) uint32_t pz_guest_generate_bc1_asset(
    uint32_t w, uint32_t h, uint8_t* out_buf, uint32_t out_cap) {
    return pz_eng_generate_bc1_checker(w, h, 0x1F80u, 0xF81Fu, out_buf, out_cap);
}

__declspec(dllexport) uint64_t pz_guest_app_tick(uint64_t args_ptr, uint64_t unused) {
    (void)unused;
    PzGuestAppTickArgs* a = (PzGuestAppTickArgs*)(uintptr_t)args_ptr;
    if (a == (PzGuestAppTickArgs*)0) return 1ULL;

    if (a->gamepad_buf_ptr != 0ULL) {
        (void)pz_guest_poll_gamepad(0u, (void*)(uintptr_t)a->gamepad_buf_ptr);
    }

    float spheres[16 * 4];
    uint32_t vis_idx[16];
    for (uint32_t i = 0; i < 16u; ++i) {
        spheres[i * 4u + 0u] = (float)i * 0.5f;
        spheres[i * 4u + 1u] = 1.0f;
        spheres[i * 4u + 2u] = (float)(a->frame_index & 7u);
        spheres[i * 4u + 3u] = 1.0f;
    }
    a->visible_count_out = pz_eng_frustum_cull_batch(spheres, 16u, 12.0f, vis_idx);

    float mat_a[16], mat_b[16], mat_c[16];
    for (int i = 0; i < 16; ++i) {
        mat_a[i] = (i % 5 == 0) ? 1.0f : 0.1f;
        mat_b[i] = (i % 5 == 0) ? 2.0f : 0.0f;
    }
    pz_eng_mat4_mul(mat_a, mat_b, mat_c);

    if (a->audio_out_buf != (float*)0 && a->audio_frames > 0u) {
        (void)pz_eng_synth_audio_chord(a->audio_frames, a->frame_index * a->audio_frames, 0.35f, a->audio_out_buf);
        (void)pz_guest_submit_audio_frames(0u, a->audio_out_buf, a->audio_frames, 0.8f);
    }

    a->state_checksum_out = pz_eng_fnv1a64((const uint8_t*)mat_c, (uint32_t)sizeof(mat_c));
    pz_k_report_checksum(0u, a->state_checksum_out, (uint64_t)a->visible_count_out);
    return 0ULL;
}

// PE AddressOfEntryPoint for payload_m8_complex_app.exe
uint64_t pz_guest_exe_entry(uint64_t out_callbacks_ptr, uint64_t unused) {
    (void)unused;
    volatile const PzImageTlsDirectory64* keep = &_tls_used;
    (void)keep;

    if (out_callbacks_ptr != 0ULL) {
        PzGuestAppCallbacks* cb = (PzGuestAppCallbacks*)(uintptr_t)out_callbacks_ptr;
        cb->magic = 0x505A4D3841505031ULL;  // "PZM8APP1"
        cb->version = 1ULL;
        cb->worker_fn_addr = (uint64_t)(uintptr_t)&pz_guest_worker_thread_entry;
        cb->build_shaders_fn_addr = (uint64_t)(uintptr_t)&pz_guest_build_shaders;
        cb->build_bc1_fn_addr = (uint64_t)(uintptr_t)&pz_guest_generate_bc1_asset;
        cb->tick_fn_addr = (uint64_t)(uintptr_t)&pz_guest_app_tick;
        cb->tls_proc_attach_count = (uint64_t)g_proc_attach;
    }
    return 0ULL;
}
