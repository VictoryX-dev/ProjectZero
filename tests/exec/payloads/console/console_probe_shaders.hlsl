// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 console guests: the shaders of the probe's draw steps (step 7d of console_probe_app.c), of the
// frame guest (console_frame_app.c: vs_main, ps_frame) and of the pipeline guest (console_pipeline_app.c). Compiled to DXIL at build time with the Windows
// SDK's dxc.exe into generated headers (build tree only). These are plain DXIL containers without console
// additions.

cbuffer Colour : register(b0) {  // a root constant buffer view
    float4 colour;
};
cbuffer Add : register(b1) {  // root constants
    float4 add;
};
Texture2D<float4> texels : register(t0);  // descriptor table: shader resource view
SamplerState point_sampler : register(s0);  // descriptor table: sampler

struct VsOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VsOut vs_main(float2 position : POSITION) {
    VsOut o;
    o.position = float4(position, 0.0f, 1.0f);
    o.uv = position * 0.5f + 0.5f;
    return o;
}

// The colour of the first draw: wrong unless both root arguments reached the shader.
float4 ps_colour(float4 position : SV_Position) : SV_Target {
    return colour + add;
}

// The colour of the second draw: the texel the descriptor tables lead to.
float4 ps_texture(VsOut i) : SV_Target {
    return texels.Sample(point_sampler, i.uv);
}

// The colour of the frame guest's triangle: the root constants alone (a different colour every frame).
// Also the colour of the probe's draw into a placed render target (step 7e).
float4 ps_frame(float4 position : SV_Position) : SV_Target {
    return add;
}

// The probe's compute step (step 7e): every word of the source (a root shader resource view) written to
// a placed buffer (a root unordered access view), the first six (a triangle's vertices) as they are,
// every other word plus the seed (a root constant).
ByteAddressBuffer source : register(t1);
RWByteAddressBuffer written : register(u0);
cbuffer Seed : register(b2) {
    uint seed;
};

[numthreads(64, 1, 1)]
void cs_fill(uint3 id : SV_DispatchThreadID) {
    const uint v = source.Load(id.x * 4u);
    written.Store(id.x * 4u, id.x < 6u ? v : v + seed);
}

// The pipeline guest's draw into an integer target: four words from root constants, as they are.
cbuffer Words : register(b3) {
    uint4 words;
};
uint4 ps_uint(float4 position : SV_Position) : SV_Target {
    return words;
}
