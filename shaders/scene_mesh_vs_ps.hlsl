// SPDX-License-Identifier: GPL-3.0-or-later
cbuffer SceneFrameConstants : register(b0) {
    row_major float4x4 gViewProj;
    float4 gLightDirAndAmbient; // xyz = normalized dir toward light, w = ambient strength
    float4 gCameraPosAndTime;   // xyz = camera world pos, w = elapsed time (sec)
};

cbuffer DrawConstants : register(b1) {
    uint gBaseInstanceIndex;
    uint gMaterialFlags; // bit 0: use texture, bit 1: highlight fallback/mip
    float gUvScale;
    float gSpecularPower;
};

struct InstanceRecord {
    row_major float4x4 world;
    float4 colorTint;
};

Texture2D<float4> gAlbedoTex : register(t0);
StructuredBuffer<InstanceRecord> gInstances : register(t1);
SamplerState gSampler : register(s0);

struct VsInput {
    float3 position : POSITION;
    float3 normal : NORMAL;
    float2 uv : TEXCOORD0;
};

struct PsInput {
    float4 svPosition : SV_POSITION;
    float3 worldPos : TEXCOORD0;
    float3 worldNormal : TEXCOORD1;
    float2 uv : TEXCOORD2;
    float4 colorTint : COLOR0;
};

PsInput vs_main(VsInput input, uint instanceId : SV_InstanceID) {
    const InstanceRecord inst = gInstances[gBaseInstanceIndex + instanceId];
    const float4 worldPos = mul(inst.world, float4(input.position, 1.0f));
    const float3 worldNormal = normalize(mul((float3x3)inst.world, input.normal));

    PsInput output;
    output.svPosition = mul(gViewProj, worldPos);
    output.worldPos = worldPos.xyz;
    output.worldNormal = worldNormal;
    output.uv = input.uv * gUvScale;
    output.colorTint = inst.colorTint;
    return output;
}

float4 ps_main(PsInput input) : SV_Target0 {
    const float3 n = normalize(input.worldNormal);
    const float3 l = normalize(gLightDirAndAmbient.xyz);
    const float3 v = normalize(gCameraPosAndTime.xyz - input.worldPos);
    const float3 h = normalize(l + v);

    const float ndotl = saturate(dot(n, l));
    const float hemi = 0.5f + 0.5f * n.y;
    const float3 ambient = gLightDirAndAmbient.w * lerp(float3(0.18f, 0.22f, 0.30f), float3(0.45f, 0.52f, 0.65f), hemi);

    float4 texColor = float4(1.0f, 1.0f, 1.0f, 1.0f);
    if ((gMaterialFlags & 1u) != 0u) {
        texColor = gAlbedoTex.Sample(gSampler, input.uv);
    }

    const float3 baseColor = texColor.rgb * input.colorTint.rgb;
    const float spec = pow(saturate(dot(n, h)), max(gSpecularPower, 4.0f)) * 0.35f;
    const float rim = pow(1.0f - saturate(dot(n, v)), 3.0f) * 0.15f;

    const float3 lit = baseColor * (ambient + ndotl * 0.85f) + float3(spec + rim, spec + rim, (spec + rim) * 1.1f);
    return float4(saturate(lit), input.colorTint.a);
}
