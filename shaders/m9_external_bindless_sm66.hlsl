// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 9 External Precompiled SM 6.6 Bindless Shader (ADR-043)
// Compiled offline by CMake using Windows SDK dxc.exe (-T vs_6_6 / ps_6_6 / cs_6_6 -WX -Ges -O3)
// into both full-reflection and -Qstrip_reflect .dxil binaries, then ingested at runtime by
// ExternalDxilIngestor (IDxcValidator + reflection/PSV0 parser).

cbuffer BindlessParams : register(b0) {
    uint g_tex_base_index;
    uint g_sampler_index;
    uint g_uav_index;
    uint g_mode;
    uint g_width;
    uint g_height;
    uint g_extra_srv_index;
    uint g_flags;
};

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

float4 ps_main(VsOut i) : SV_Target0 {
    float2 uv = saturate(i.uv);

    if (g_mode == 0u) {
        // Mode 0: Direct SM 6.6 ResourceDescriptorHeap + SamplerDescriptorHeap indexing
        Texture2D<float4> tex = ResourceDescriptorHeap[g_tex_base_index];
        SamplerState smp = SamplerDescriptorHeap[g_sampler_index];
        float4 sampled = tex.SampleLevel(smp, uv, 0.0f);
        float3 tinted = saturate(sampled.rgb * float3(0.95f, 0.98f, 1.00f) + float3(0.02f, 0.01f, 0.03f));
        return float4(tinted, 1.0f);
    }

    if (g_mode == 1u) {
        // Mode 1: NonUniformResourceIndex dynamic 4-material + 2-sampler selection
        uint qx = (uv.x >= 0.5f) ? 1u : 0u;
        uint qy = (uv.y >= 0.5f) ? 1u : 0u;
        uint quadrant = qx + (qy * 2u);
        uint tex_idx = g_tex_base_index + quadrant;
        uint smp_idx = g_sampler_index + (quadrant & 1u);

        Texture2D<float4> mat_tex = ResourceDescriptorHeap[NonUniformResourceIndex(tex_idx)];
        SamplerState mat_smp = SamplerDescriptorHeap[NonUniformResourceIndex(smp_idx)];

        float2 local_uv = frac(uv * 2.0f);
        float4 col = mat_tex.SampleLevel(mat_smp, local_uv, 0.0f);

        // Crisp quadrant separator line
        float edge_x = abs(uv.x - 0.5f);
        float edge_y = abs(uv.y - 0.5f);
        if (edge_x < 0.006f || edge_y < 0.006f) {
            return float4(0.92f, 0.94f, 0.96f, 1.0f);
        }
        return float4(saturate(col.rgb), 1.0f);
    }

    // Mode 2: Left half = Morton-detiled texture; Right half = Native D3D12 Reserved Tiled Texture
    uint side = (uv.x >= 0.5f) ? 1u : 0u;
    Texture2D<float4> tex = ResourceDescriptorHeap[NonUniformResourceIndex(g_tex_base_index + side)];
    SamplerState smp = SamplerDescriptorHeap[g_sampler_index];
    float2 local_uv = float2(frac(uv.x * 2.0f), uv.y);
    float4 sampled = tex.SampleLevel(smp, local_uv, 0.0f);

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

    Texture2D<float4> src_tex = ResourceDescriptorHeap[g_extra_srv_index];
    ByteAddressBuffer aliased_buf = ResourceDescriptorHeap[g_tex_base_index];
    RWTexture2D<float4> dst_tex = ResourceDescriptorHeap[g_uav_index];

    float4 src = src_tex.Load(int3(tid.xy, 0));
    uint word_idx = ((tid.y * g_width + tid.x) & 255u) * 4u;
    uint packed = aliased_buf.Load(word_idx);

    float r_mod = float(packed & 0xFFu) / 255.0f;
    float g_mod = float((packed >> 8u) & 0xFFu) / 255.0f;
    float b_mod = float((packed >> 16u) & 0xFFu) / 255.0f;

    float3 out_rgb = saturate(src.rgb * 0.75f + float3(r_mod, g_mod, b_mod) * 0.25f);
    dst_tex[tid.xy] = float4(out_rgb, 1.0f);
}
