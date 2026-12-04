// SPDX-License-Identifier: GPL-3.0-or-later
cbuffer TriParams : register(b0) {
    float4 g_color;
    float  g_depth;
    float  g_scale;
    float2 g_pad;
};

struct VsOut {
    float4 pos : SV_POSITION;
};

VsOut vs_main(uint vid : SV_VertexID) {
    VsOut o;
    float2 verts[3] = {
        float2( 0.0f,  0.75f),
        float2( 0.75f, -0.75f),
        float2(-0.75f, -0.75f)
    };
    float2 p = verts[vid % 3u] * g_scale;
    o.pos = float4(p.x, p.y, g_depth, 1.0f);
    return o;
}

float4 ps_main(VsOut input) : SV_TARGET {
    return g_color;
}
