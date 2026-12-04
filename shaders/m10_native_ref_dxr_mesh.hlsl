// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 10 VRS Tier-2 + Enhanced Barriers Verification & Reference Shader (vs_6_0 / ps_6_0 / cs_6_0)
// Exercises high-frequency shading sensitive to Variable Rate Shading (1x1 center vs 2x2 periphery)
// and Enhanced Barrier texture layout transitions (COMMON -> RENDER_TARGET -> SHADER_RESOURCE).

cbuffer VrsParams : register(b0) {
    uint g_width;
    uint g_height;
    float g_phase;
    uint g_mode;
};

Texture2D<float4> g_src_tex : register(t0);
RWTexture2D<float4> g_dst_tex : register(u0);

struct VsOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VsOut vs_vrs(uint vid : SV_VertexID) {
    VsOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.5f, 1.0f);
    o.uv = uv;
    return o;
}

float4 ps_vrs(VsOut i) : SV_Target0 {
    float2 p = i.uv * 2.0f - 1.0f;
    float r = length(p);
    float ring = sin(r * 38.0f + g_phase) * 0.5f + 0.5f;
    float grid = sin(i.uv.x * 64.0f) * sin(i.uv.y * 64.0f) * 0.5f + 0.5f;
    float3 col = float3(
        saturate(0.18f + 0.72f * ring),
        saturate(0.22f + 0.65f * grid),
        saturate(0.88f - 0.55f * r));
    return float4(col, 1.0f);
}

[numthreads(8, 8, 1)]
void cs_enhanced_post(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_width || tid.y >= g_height) {
        return;
    }
    float4 s = g_src_tex.Load(int3(tid.xy, 0));
    float3 out_rgb = saturate(s.rgb * float3(0.96f, 1.02f, 0.98f) + float3(0.02f, 0.01f, 0.02f));
    g_dst_tex[tid.xy] = float4(out_rgb, 1.0f);
}
