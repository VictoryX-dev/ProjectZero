// SPDX-License-Identifier: GPL-3.0-or-later
cbuffer QuadTint : register(b0) {
    float4 g_tint;
};

Texture2D<float4> g_tex : register(t0);
SamplerState g_samp : register(s0);

struct VsOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

VsOut vs_main(uint vid : SV_VertexID) {
    VsOut o;
    float2 uvs[6] = {
        float2(0.0f, 0.0f),
        float2(1.0f, 0.0f),
        float2(0.0f, 1.0f),
        float2(1.0f, 0.0f),
        float2(1.0f, 1.0f),
        float2(0.0f, 1.0f)
    };
    float2 uv = uvs[vid % 6u];
    o.uv = uv;
    o.pos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
    return o;
}

float4 ps_main(VsOut input) : SV_TARGET {
    return g_tex.Sample(g_samp, input.uv) * g_tint;
}
