// SPDX-License-Identifier: GPL-3.0-or-later
#include <stdint.h>

int _fltused = 1;

static float pz_sin_approx(float x) {
    // O(1) range reduction into [-pi, pi]
    const float kTwoPi = 6.28318530f;
    const float kInvTwoPi = 0.15915494f;
    const int32_t k = (int32_t)(x * kInvTwoPi + (x >= 0.0f ? 0.5f : -0.5f));
    x -= (float)k * kTwoPi;
    const float x2 = x * x;
    return x * (1.0f - x2 * (0.16666667f - x2 * 0.00833333f));
}

__declspec(dllexport) uint64_t pz_eng_fnv1a64(const uint8_t* data, uint32_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (uint32_t i = 0; i < len; ++i) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

__declspec(dllexport) void pz_eng_mat4_mul(const float* a, const float* b, float* out) {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) {
                s += a[r * 4 + k] * b[k * 4 + c];
            }
            out[r * 4 + c] = s;
        }
    }
}

__declspec(dllexport) uint32_t pz_eng_frustum_cull_batch(
    const float* spheres_xyzw,
    uint32_t count,
    float max_radius,
    uint32_t* out_visible_indices) {
    uint32_t vis = 0;
    const float r2 = max_radius * max_radius;
    for (uint32_t i = 0; i < count; ++i) {
        const float x = spheres_xyzw[i * 4u + 0u];
        const float y = spheres_xyzw[i * 4u + 1u];
        const float z = spheres_xyzw[i * 4u + 2u];
        if ((x * x + y * y + z * z) <= r2) {
            if (out_visible_indices != (uint32_t*)0) {
                out_visible_indices[vis] = i;
            }
            ++vis;
        }
    }
    return vis;
}

// Generates a valid 4x4-block-compressed BC1 texture (8 bytes per 4x4 block).
__declspec(dllexport) uint32_t pz_eng_generate_bc1_checker(
    uint32_t width,
    uint32_t height,
    uint16_t color0_rgb565,
    uint16_t color1_rgb565,
    uint8_t* out_blocks,
    uint32_t out_capacity_bytes) {
    const uint32_t bx = (width + 3u) / 4u;
    const uint32_t by = (height + 3u) / 4u;
    const uint32_t needed = bx * by * 8u;
    if (out_blocks == (uint8_t*)0 || out_capacity_bytes < needed) {
        return 0u;
    }
    for (uint32_t y = 0; y < by; ++y) {
        for (uint32_t x = 0; x < bx; ++x) {
            uint8_t* blk = out_blocks + (y * bx + x) * 8u;
            const uint16_t c0 = ((x ^ y) & 1u) ? color0_rgb565 : color1_rgb565;
            const uint16_t c1 = ((x ^ y) & 1u) ? color1_rgb565 : color0_rgb565;
            blk[0] = (uint8_t)(c0 & 0xFFu);
            blk[1] = (uint8_t)((c0 >> 8u) & 0xFFu);
            blk[2] = (uint8_t)(c1 & 0xFFu);
            blk[3] = (uint8_t)((c1 >> 8u) & 0xFFu);
            // 2-bit selector pattern across 4x4 texels
            blk[4] = 0x50u;
            blk[5] = 0x50u;
            blk[6] = 0xAFu;
            blk[7] = 0xAFu;
        }
    }
    return needed;
}

__declspec(dllexport) uint32_t pz_eng_synth_audio_chord(
    uint32_t frame_count,
    uint32_t sample_offset,
    float gain,
    float* out_stereo_f32) {
    if (out_stereo_f32 == (float*)0) {
        return 0u;
    }
    sample_offset %= 48000u;
    const float freqs[3] = {220.0f, 277.18f, 329.63f};
    const float kInvSr = 1.0f / 48000.0f;
    const float kTwoPi = 6.28318530f;
    for (uint32_t i = 0; i < frame_count; ++i) {
        const float t = (float)(sample_offset + i) * kInvSr;
        float s = 0.0f;
        for (int v = 0; v < 3; ++v) {
            s += pz_sin_approx(kTwoPi * freqs[v] * t);
        }
        s = (s * (1.0f / 3.0f)) * gain;
        if (s > 0.95f) s = 0.95f;
        if (s < -0.95f) s = -0.95f;
        out_stereo_f32[i * 2u + 0u] = s;
        out_stereo_f32[i * 2u + 1u] = s * 0.9f;
    }
    return frame_count;
}

typedef struct PzshBinHdr {
    char magic[4];
    uint32_t version;
    uint32_t stage;
    uint32_t num_temps;
    uint32_t threads_x;
    uint32_t threads_y;
    uint32_t threads_z;
    uint32_t entry_len;
    uint32_t num_inputs;
    uint32_t num_outputs;
    uint32_t num_resources;
    uint32_t num_instructions;
    uint64_t payload_bytes;
    uint64_t payload_fnv1a64;
} PzshBinHdr;

typedef struct PzshWireSigParam {
    uint8_t semantic;
    uint8_t value_type;
    uint8_t interpolation;
    uint8_t pad;
    uint32_t semantic_index;
} PzshWireSigParam;

typedef struct PzshWireResDecl {
    uint8_t kind;
    uint8_t pad[3];
    uint32_t shader_register;
    uint32_t register_space;
    uint32_t stride_or_cbv_vec4_count;
} PzshWireResDecl;

typedef struct PzshWireOp {
    uint8_t kind;
    uint8_t swizzle[4];
    uint8_t negate;
    uint8_t abs;
    uint8_t pad;
    uint32_t index;
    float imm_f32[4];
    uint32_t imm_u32[4];
} PzshWireOp;

typedef struct PzshWireInsn {
    uint16_t opcode;
    uint8_t write_mask;
    uint8_t pad;
    uint32_t aux_index;
    PzshWireOp dst;
    PzshWireOp src[3];
} PzshWireInsn;

static PzshWireOp pzsh_op_zero(void) {
    PzshWireOp o;
    uint8_t* p = (uint8_t*)&o;
    for (uint32_t i = 0; i < (uint32_t)sizeof(o); ++i) p[i] = 0;
    o.swizzle[0] = 0; o.swizzle[1] = 1; o.swizzle[2] = 2; o.swizzle[3] = 3;
    return o;
}
static PzshWireOp pzsh_op_temp(uint32_t idx) {
    PzshWireOp o = pzsh_op_zero(); o.kind = 1u; o.index = idx; return o;
}
static PzshWireOp pzsh_op_in(uint32_t idx) {
    PzshWireOp o = pzsh_op_zero(); o.kind = 2u; o.index = idx; return o;
}
static PzshWireOp pzsh_op_out(uint32_t idx) {
    PzshWireOp o = pzsh_op_zero(); o.kind = 3u; o.index = idx; return o;
}
static PzshWireOp pzsh_op_f4(float x, float y, float z, float w) {
    PzshWireOp o = pzsh_op_zero(); o.kind = 4u;
    o.imm_f32[0] = x; o.imm_f32[1] = y; o.imm_f32[2] = z; o.imm_f32[3] = w;
    return o;
}
static PzshWireOp pzsh_op_u4(uint32_t x, uint32_t y) {
    PzshWireOp o = pzsh_op_zero(); o.kind = 5u;
    o.imm_u32[0] = x; o.imm_u32[1] = y;
    return o;
}
static PzshWireOp pzsh_op_res(uint32_t idx) {
    PzshWireOp o = pzsh_op_zero(); o.kind = 6u; o.index = idx; return o;
}

static uint32_t pzsh_append(uint8_t* dst, uint32_t pos, uint32_t cap, const void* src, uint32_t n) {
    if (pos + n > cap) return 0xFFFFFFFFu;
    const uint8_t* s = (const uint8_t*)src;
    for (uint32_t i = 0; i < n; ++i) dst[pos + i] = s[i];
    return pos + n;
}

// stage: 0=Vertex, 1=Pixel (variant 0=single RT, 1=2-RT MRT), 2=Compute post-process
__declspec(dllexport) uint32_t pz_eng_build_pzsh_shader(
    uint32_t stage,
    uint32_t variant,
    uint8_t* out_buf,
    uint32_t out_cap) {
    if (out_buf == (uint8_t*)0 || out_cap < sizeof(PzshBinHdr) + 64u) return 0u;

    PzshBinHdr hdr;
    uint8_t* hp = (uint8_t*)&hdr;
    for (uint32_t i = 0; i < (uint32_t)sizeof(hdr); ++i) hp[i] = 0;
    hdr.magic[0] = 'P'; hdr.magic[1] = 'Z'; hdr.magic[2] = 'S'; hdr.magic[3] = 'H';
    hdr.version = 1u;
    hdr.stage = stage;
    hdr.num_temps = 8u;
    hdr.threads_x = (stage == 2u) ? 8u : 1u;
    hdr.threads_y = (stage == 2u) ? 8u : 1u;
    hdr.threads_z = 1u;
    hdr.entry_len = 4u;

    uint32_t pos = (uint32_t)sizeof(PzshBinHdr);
    const char entry[4] = {'m', 'a', 'i', 'n'};
    pos = pzsh_append(out_buf, pos, out_cap, entry, 4u);
    if (pos == 0xFFFFFFFFu) return 0u;

    PzshWireSigParam ins[3];
    PzshWireSigParam outs[2];
    PzshWireResDecl ress[3];
    PzshWireInsn insns[8];
    for (uint32_t i = 0; i < 8u; ++i) {
        uint8_t* ip = (uint8_t*)&insns[i];
        for (uint32_t j = 0; j < (uint32_t)sizeof(PzshWireInsn); ++j) ip[j] = 0;
        insns[i].write_mask = 0x0Fu;
        insns[i].dst = pzsh_op_zero();
        insns[i].src[0] = pzsh_op_zero();
        insns[i].src[1] = pzsh_op_zero();
        insns[i].src[2] = pzsh_op_zero();
    }

    if (stage == 0u) {
        // VS: Position(0), Normal(1), TexCoord(2) -> SvPosition(7), Normal(1), TexCoord(2)
        hdr.num_inputs = 3u;
        hdr.num_outputs = 2u;
        hdr.num_resources = 1u;
        hdr.num_instructions = 4u;
        ins[0] = (PzshWireSigParam){0u, 0u, 0u, 0u, 0u}; // Position
        ins[1] = (PzshWireSigParam){1u, 0u, 0u, 0u, 0u}; // Normal
        ins[2] = (PzshWireSigParam){2u, 0u, 0u, 0u, 0u}; // TexCoord
        outs[0] = (PzshWireSigParam){7u, 0u, 0u, 0u, 0u}; // SvPosition
        outs[1] = (PzshWireSigParam){2u, 0u, 0u, 0u, 0u}; // TexCoord
        ress[0] = (PzshWireResDecl){0u, {0,0,0}, 0u, 0u, 4u}; // CBV b0

        // LoadCbvVec4 t0, b0[0]
        insns[0].opcode = 38u; insns[0].dst = pzsh_op_temp(0u);
        insns[0].src[0] = pzsh_op_res(0u); insns[0].src[1] = pzsh_op_u4(0u, 0u);
        // Mul t1, in0, t0 (scale/offset position)
        insns[1].opcode = 3u; insns[1].dst = pzsh_op_out(0u);
        insns[1].src[0] = pzsh_op_in(0u); insns[1].src[1] = pzsh_op_temp(0u);
        // Mov out1, in2 (texcoord)
        insns[2].opcode = 0u; insns[2].dst = pzsh_op_out(1u);
        insns[2].src[0] = pzsh_op_in(2u);
        // Return
        insns[3].opcode = 49u;
    } else if (stage == 1u) {
        // PS: SvPosition, TexCoord -> SvTarget0 (and SvTarget1 if variant==1)
        hdr.num_inputs = 2u;
        hdr.num_outputs = (variant == 1u) ? 2u : 1u;
        hdr.num_resources = 2u;
        hdr.num_instructions = (variant == 1u) ? 4u : 3u;
        ins[0] = (PzshWireSigParam){7u, 0u, 0u, 0u, 0u};
        ins[1] = (PzshWireSigParam){2u, 0u, 0u, 0u, 0u};
        outs[0] = (PzshWireSigParam){8u, 0u, 0u, 0u, 0u};
        outs[1] = (PzshWireSigParam){8u, 0u, 0u, 0u, 1u};
        ress[0] = (PzshWireResDecl){1u, {0,0,0}, 0u, 0u, 1u}; // Texture2D t0
        ress[1] = (PzshWireResDecl){8u, {0,0,0}, 0u, 0u, 1u}; // Sampler s0

        // SampleTex2D t0, t0_tex, uv, s0
        insns[0].opcode = 39u; insns[0].dst = pzsh_op_temp(0u);
        insns[0].src[0] = pzsh_op_res(0u); insns[0].src[1] = pzsh_op_in(1u);
        insns[0].aux_index = 1u;
        // Saturate out0, t0
        insns[1].opcode = 15u; insns[1].dst = pzsh_op_out(0u);
        insns[1].src[0] = pzsh_op_temp(0u);
        if (variant == 1u) {
            insns[2].opcode = 4u; // Mad out1, t0, 0.5, 0.25
            insns[2].dst = pzsh_op_out(1u);
            insns[2].src[0] = pzsh_op_temp(0u);
            insns[2].src[1] = pzsh_op_f4(0.5f, 0.5f, 0.5f, 1.0f);
            insns[2].src[2] = pzsh_op_f4(0.25f, 0.25f, 0.25f, 0.0f);
            insns[3].opcode = 49u;
        } else {
            insns[2].opcode = 49u;
        }
    } else {
        // CS: SvDispatchThreadId -> AtomicAddU32 on RWByteAddressBuffer u0 + GroupBarrier
        hdr.num_inputs = 1u;
        hdr.num_outputs = 0u;
        hdr.num_resources = 1u;
        hdr.num_instructions = 3u;
        ins[0] = (PzshWireSigParam){10u, 1u, 1u, 0u, 0u}; // SvDispatchThreadId
        ress[0] = (PzshWireResDecl){7u, {0,0,0}, 0u, 0u, 1u}; // RWByteAddressBuffer u0
        insns[0].opcode = 46u; insns[0].write_mask = 0x01u;
        insns[0].dst = pzsh_op_temp(0u);
        insns[0].src[0] = pzsh_op_res(0u);
        insns[0].src[1] = pzsh_op_u4(0u, 0u);
        insns[0].src[2] = pzsh_op_u4(1u, 0u);
        insns[1].opcode = 48u; // GroupBarrierWithSync
        insns[2].opcode = 49u; // Return
    }

    for (uint32_t i = 0; i < hdr.num_inputs; ++i) {
        pos = pzsh_append(out_buf, pos, out_cap, &ins[i], (uint32_t)sizeof(PzshWireSigParam));
    }
    for (uint32_t i = 0; i < hdr.num_outputs; ++i) {
        pos = pzsh_append(out_buf, pos, out_cap, &outs[i], (uint32_t)sizeof(PzshWireSigParam));
    }
    for (uint32_t i = 0; i < hdr.num_resources; ++i) {
        pos = pzsh_append(out_buf, pos, out_cap, &ress[i], (uint32_t)sizeof(PzshWireResDecl));
    }
    for (uint32_t i = 0; i < hdr.num_instructions; ++i) {
        pos = pzsh_append(out_buf, pos, out_cap, &insns[i], (uint32_t)sizeof(PzshWireInsn));
    }
    if (pos == 0xFFFFFFFFu) return 0u;

    hdr.payload_bytes = (uint64_t)(pos - (uint32_t)sizeof(PzshBinHdr));
    hdr.payload_fnv1a64 = pz_eng_fnv1a64(out_buf + sizeof(PzshBinHdr), (uint32_t)hdr.payload_bytes);
    const uint8_t* hsrc = (const uint8_t*)&hdr;
    for (uint32_t i = 0; i < (uint32_t)sizeof(PzshBinHdr); ++i) out_buf[i] = hsrc[i];
    return pos;
}
