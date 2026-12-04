// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

int _fltused = 1;

static uint32_t part1by1_u32(uint32_t x) {
    x &= 0x0000FFFFu;
    x = (x | (x << 8u)) & 0x00FF00FFu;
    x = (x | (x << 4u)) & 0x0F0F0F0Fu;
    x = (x | (x << 2u)) & 0x33333333u;
    x = (x | (x << 1u)) & 0x55555555u;
    return x;
}

static uint32_t morton2d_encode(uint32_t x, uint32_t y) {
    return part1by1_u32(x) | (part1by1_u32(y) << 1u);
}

__declspec(dllexport) uint64_t ExtBridgeFnv1a64(const uint8_t* data, uint32_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (uint32_t i = 0; i < len; ++i) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

__declspec(dllexport) uint32_t ExtBridgeInit(uint32_t api_version) {
    return (api_version == 1u) ? 0x45585439u : 0u;  // "EXT9"
}

// Generates a 64 KiB Morton-tiled RGBA8 texture (128x128x4 = 65,536 bytes)
__declspec(dllexport) uint32_t ExtBridgeBuildMortonTexture(
    uint32_t width,
    uint32_t height,
    uint8_t* out_morton_64kb,
    uint32_t out_cap) {
    const uint32_t needed = width * height * 4u;
    if (out_morton_64kb == (uint8_t*)0 || out_cap < needed || width != 128u || height != 128u) {
        return 0u;
    }
    // 8x8 micro-tiles inside 128x128 (16x16 micro-tiles)
    for (uint32_t y = 0; y < 128u; ++y) {
        for (uint32_t x = 0; x < 128u; ++x) {
            const uint32_t micro_x = x & 7u;
            const uint32_t micro_y = y & 7u;
            const uint32_t tile_x = x >> 3u;
            const uint32_t tile_y = y >> 3u;
            const uint32_t micro_idx = morton2d_encode(micro_x, micro_y);
            const uint32_t tile_idx = tile_y * 16u + tile_x;
            const uint32_t idx = (tile_idx << 6u) | micro_idx;

            const uint32_t checker = ((x >> 4u) ^ (y >> 4u)) & 1u;
            const uint32_t border = (x < 4u || y < 4u || x >= 124u || y >= 124u) ? 1u : 0u;
            uint8_t* px = out_morton_64kb + idx * 4u;
            if (border) {
                px[0] = 245u;
                px[1] = 210u;
                px[2] = 60u;
            } else if (checker) {
                px[0] = (uint8_t)(40u + (x * 180u) / 127u);
                px[1] = (uint8_t)(190u - (y * 110u) / 127u);
                px[2] = 235u;
            } else {
                px[0] = 235u;
                px[1] = (uint8_t)(80u + (y * 140u) / 127u);
                px[2] = (uint8_t)(55u + (x * 120u) / 127u);
            }
            px[3] = 255u;
        }
    }
    return needed;
}

static const int32_t kImaIndexTable[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
};

static const int32_t kImaStepTable[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};

// Encodes mono PCM16 samples into an IMA-ADPCM block (4-byte header + nibbles)
__declspec(dllexport) uint32_t ExtBridgeEncodeImaAdpcm(
    const int16_t* pcm_samples,
    uint32_t sample_count,
    uint8_t* out_block,
    uint32_t out_cap) {
    if (pcm_samples == (const int16_t*)0 || out_block == (uint8_t*)0 || sample_count < 3u) {
        return 0u;
    }
    const uint32_t nibbles = sample_count - 1u;
    const uint32_t needed = 4u + ((nibbles + 1u) >> 1u);
    if (out_cap < needed) {
        return 0u;
    }
    int32_t predictor = (int32_t)pcm_samples[0];
    int32_t step_idx = 16;
    out_block[0] = (uint8_t)(predictor & 0xFF);
    out_block[1] = (uint8_t)((predictor >> 8) & 0xFF);
    out_block[2] = (uint8_t)step_idx;
    out_block[3] = 0u;

    uint32_t byte_pos = 4u;
    uint8_t packed = 0u;
    for (uint32_t i = 1u; i < sample_count; ++i) {
        const int32_t target = (int32_t)pcm_samples[i];
        int32_t diff = target - predictor;
        int32_t step = kImaStepTable[step_idx];
        uint8_t code = 0u;
        if (diff < 0) {
            code = 8u;
            diff = -diff;
        }
        int32_t delta = step >> 3;
        if (diff >= step) { code |= 4u; diff -= step; delta += step; }
        if (diff >= (step >> 1)) { code |= 2u; diff -= (step >> 1); delta += (step >> 1); }
        if (diff >= (step >> 2)) { code |= 1u; delta += (step >> 2); }
        if (code & 8u) predictor -= delta;
        else predictor += delta;
        if (predictor > 32767) predictor = 32767;
        if (predictor < -32768) predictor = -32768;

        step_idx += kImaIndexTable[code & 15u];
        if (step_idx < 0) step_idx = 0;
        if (step_idx > 88) step_idx = 88;

        if ((i & 1u) != 0u) {
            packed = (uint8_t)(code & 0x0Fu);
        } else {
            out_block[byte_pos++] = (uint8_t)(packed | ((code & 0x0Fu) << 4u));
        }
    }
    if ((nibbles & 1u) != 0u) {
        out_block[byte_pos++] = packed;
    }
    return byte_pos;
}

__declspec(dllexport) uint64_t ExtBridgeUpdateBindlessScene(
    uint32_t frame_index,
    float stick_x,
    float stick_y,
    float* out_camera_xyzw) {
    if (out_camera_xyzw != (float*)0) {
        out_camera_xyzw[0] = stick_x * 4.0f;
        out_camera_xyzw[1] = 2.0f + stick_y * 2.0f;
        out_camera_xyzw[2] = -6.0f + (float)(frame_index & 15u) * 0.05f;
        out_camera_xyzw[3] = (float)frame_index * 0.016f;
    }
    return (uint64_t)frame_index * 0x9E3779B97F4A7C15ULL + 0x505A4D39ULL;
}
