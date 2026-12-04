// SPDX-License-Identifier: GPL-3.0-or-later
// Project Zero — Milestone 8 Independent Native D3D12 Reference Multi-Pass Shaders (ADR-038)
// Used strictly as Path B (raw ID3D12Device reference) to differentially validate Path A
// (GuestShaderIrModule "PZSH" -> ShaderTranslator -> PipelineReconstructor -> GuestCommandStream).

cbuffer RefDrawCb : register(b0) {
    float4 gColorAndParam; // rgb = tint/multiplier, a = alpha or mode
    float4 gOffsetAndScale; // xy = offset, zw = scale
};

Texture2D<float4> gTex : register(t0);
SamplerState gSamp : register(s0);

StructuredBuffer<float4> gPostIn : register(t0);
RWStructuredBuffer<float4> gPostOut : register(u0);

struct VsIn {
    float4 pos : POSITION0;
    float4 col : COLOR0;
    float4 uv : TEXCOORD0;
};

struct VsOut {
    float4 svPos : SV_Position;
    float4 col : COLOR0;
    float4 uv : TEXCOORD0;
};

VsOut vs_basic(VsIn i) {
    VsOut o;
    o.svPos = i.pos;
    o.col = i.col;
    o.uv = i.uv;
    return o;
}

float4 ps_color(VsOut i) : SV_Target0 {
    return saturate(i.col * gColorAndParam);
}

struct MrtOut {
    float4 rt0 : SV_Target0;
    float4 rt1 : SV_Target1;
};

MrtOut ps_mrt(VsOut i) {
    MrtOut o;
    o.rt0 = saturate(i.col);
    o.rt1 = saturate(float4(i.uv.x, i.uv.y, 1.0f - i.uv.x, 1.0f));
    return o;
}

float4 ps_tex(VsOut i) : SV_Target0 {
    float4 s = gTex.SampleLevel(gSamp, i.uv.xy, 0.0f);
    return saturate(s * i.col);
}

[numthreads(8, 8, 1)]
void cs_tonemap(uint3 dtid : SV_DispatchThreadID) {
    const uint w = (uint)gOffsetAndScale.x;
    const uint h = (uint)gOffsetAndScale.y;
    if (dtid.x >= w || dtid.y >= h) {
        return;
    }
    const uint idx = dtid.y * w + dtid.x;
    const float4 hdr = gPostIn[idx] * gColorAndParam;
    const float4 mapped = saturate(hdr / (hdr + float4(1.0f, 1.0f, 1.0f, 1.0f)));
    gPostOut[idx] = float4(mapped.rgb, 1.0f);
}
