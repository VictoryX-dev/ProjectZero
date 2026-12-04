// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 9 Independent Native D3D12 SM 6.0 Reference Shader (ADR-043/044)
// Uses traditional explicit register bindings (t0..t3, s0..s1, u0) to independently verify
// Project Zero's SM 6.6 ResourceDescriptorHeap/SamplerDescriptorHeap bindless path pixel-for-pixel.

cbuffer RefParams : register(b0) {
    uint g_tex_base_index;
    uint g_sampler_index;
    uint g_uav_index;
    uint g_mode;
    uint g_width;
    uint g_height;
    uint g_extra_srv_index;
    uint g_flags;
};

Texture2D<float4> g_tex0 : register(t0);
Texture2D<float4> g_tex1 : register(t1);
Texture2D<float4> g_tex2 : register(t2);
Texture2D<float4> g_tex3 : register(t3);
ByteAddressBuffer g_aliased_buf : register(t4);

SamplerState g_smp0 : register(s0);
SamplerState g_smp1 : register(s1);

RWTexture2D<float4> g_dst_tex : register(u0);

struct VsOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VsOut vs_main(uint vid : SV_VertexID) {
    VsOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.5f, 1.0f);
    o.uv = uv;
    return o;
}

float4 sample_explicit_tex(uint idx, uint smp_sel, float2 uv) {
    if (idx == 0u) {
        return (smp_sel == 0u) ? g_tex0.SampleLevel(g_smp0, uv, 0.0f)
                               : g_tex0.SampleLevel(g_smp1, uv, 0.0f);
    }
    if (idx == 1u) {
        return (smp_sel == 0u) ? g_tex1.SampleLevel(g_smp0, uv, 0.0f)
                               : g_tex1.SampleLevel(g_smp1, uv, 0.0f);
    }
    if (idx == 2u) {
        return (smp_sel == 0u) ? g_tex2.SampleLevel(g_smp0, uv, 0.0f)
                               : g_tex2.SampleLevel(g_smp1, uv, 0.0f);
    }
    return (smp_sel == 0u) ? g_tex3.SampleLevel(g_smp0, uv, 0.0f)
                           : g_tex3.SampleLevel(g_smp1, uv, 0.0f);
}

float4 ps_main(VsOut i) : SV_Target0 {
    float2 uv = saturate(i.uv);

    if (g_mode == 0u) {
        float4 sampled = g_tex0.SampleLevel(g_smp0, uv, 0.0f);
        float3 tinted = saturate(sampled.rgb * float3(0.95f, 0.98f, 1.00f) + float3(0.02f, 0.01f, 0.03f));
        return float4(tinted, 1.0f);
    }

    if (g_mode == 1u) {
        uint qx = (uv.x >= 0.5f) ? 1u : 0u;
        uint qy = (uv.y >= 0.5f) ? 1u : 0u;
        uint quadrant = qx + (qy * 2u);
        float2 local_uv = frac(uv * 2.0f);
        float4 col = sample_explicit_tex(quadrant, quadrant & 1u, local_uv);

        float edge_x = abs(uv.x - 0.5f);
        float edge_y = abs(uv.y - 0.5f);
        if (edge_x < 0.006f || edge_y < 0.006f) {
            return float4(0.92f, 0.94f, 0.96f, 1.0f);
        }
        return float4(saturate(col.rgb), 1.0f);
    }

    uint side = (uv.x >= 0.5f) ? 1u : 0u;
    float2 local_uv = float2(frac(uv.x * 2.0f), uv.y);
    float4 sampled = sample_explicit_tex(side, 0u, local_uv);

    if (abs(uv.x - 0.5f) < 0.006f) {
        return float4(1.0f, 0.85f, 0.25f, 1.0f);
    }
    return float4(saturate(sampled.rgb), 1.0f);
}

[numthreads(8, 8, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_width || tid.y >= g_height) {
        return;
    }

    float4 src = g_tex0.Load(int3(tid.xy, 0));
    uint word_idx = ((tid.y * g_width + tid.x) & 255u) * 4u;
    uint packed = g_aliased_buf.Load(word_idx);

    float r_mod = float(packed & 0xFFu) / 255.0f;
    float g_mod = float((packed >> 8u) & 0xFFu) / 255.0f;
    float b_mod = float((packed >> 16u) & 0xFFu) / 255.0f;

    float3 out_rgb = saturate(src.rgb * 0.75f + float3(r_mod, g_mod, b_mod) * 0.25f);
    g_dst_tex[tid.xy] = float4(out_rgb, 1.0f);
}
