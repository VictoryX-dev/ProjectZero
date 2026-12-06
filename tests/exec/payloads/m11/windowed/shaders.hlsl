// SPDX-License-Identifier: GPL-3.0-or-later
// Vertex-coloured triangle shaders for the M11-A windowed D3D12 conformance application.
// Compiled at run time with D3DCompileFromFile (vs_5_0 / ps_5_0).

struct VSInput {
    float3 position : POSITION;
    float4 color : COLOR;
};

struct PSInput {
    float4 position : SV_POSITION;
    float4 color : COLOR;
};

PSInput VSMain(VSInput input) {
    PSInput output;
    output.position = float4(input.position, 1.0f);
    output.color = input.color;
    return output;
}

float4 PSMain(PSInput input) : SV_TARGET {
    return input.color;
}
