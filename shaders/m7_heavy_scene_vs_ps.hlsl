// SPDX-License-Identifier: GPL-3.0-or-later
// Project Zero — Milestone 7 Original Synthetic High-Scale Lit Scene Shader
// Supports 2,500-4,096+ per-draw and instanced 3D objects, multi-mip textures, and PSO variants.

cbuffer HeavyFrameConstants : register(b0) {
    row_major float4x4 gViewProj;
    float4 gLightDirAndAmbient;   // xyz = normalized dir toward light, w = ambient strength
    float4 gCameraPosAndTime;     // xyz = camera world pos, w = elapsed time (sec)
    float4 gFogColorAndDensity;   // rgb = fog color, a = exponential fog density
};

cbuffer HeavyDrawConstants : register(b1) {
    uint gBaseInstanceIndex;
    uint gMaterialFlags;          // bit 0: sample albedo tex, bit 1: fallback PSO tint, bit 2: emissive pulse
    float gUvScale;
    float gRoughness;
};

struct SimulatedInstance {
    row_major float4x4 world;
    float4 colorTint;
};

StructuredBuffer<SimulatedInstance> gInstances : register(t0);
Texture2D<float4> gAlbedoTex : register(t1);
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
    const SimulatedInstance inst = gInstances[gBaseInstanceIndex + instanceId];
    const float4 worldPos = mul(inst.world, float4(input.position, 1.0f));
    const float3 worldNormal = normalize(mul((float3x3)inst.world, input.normal));

    PsInput output;
    output.svPosition = mul(gViewProj, worldPos);
    output.worldPos = worldPos.xyz;
    output.worldNormal = worldNormal;
    output.uv = input.uv * max(gUvScale, 0.01f);
    output.colorTint = inst.colorTint;
    return output;
}

float4 ps_main(PsInput input) : SV_Target0 {
    const float3 n = normalize(input.worldNormal);
    const float3 l = normalize(gLightDirAndAmbient.xyz);
    const float3 toCam = gCameraPosAndTime.xyz - input.worldPos;
    const float dist = length(toCam);
    const float3 v = toCam / max(dist, 1e-4f);
    const float3 h = normalize(l + v);

    const float ndotl = saturate(dot(n, l));
    const float hemi = 0.5f + 0.5f * n.y;
    const float3 ambient = gLightDirAndAmbient.w *
        lerp(float3(0.14f, 0.18f, 0.26f), float3(0.42f, 0.50f, 0.64f), hemi);

    float4 texColor = float4(1.0f, 1.0f, 1.0f, 1.0f);
    if ((gMaterialFlags & 1u) != 0u) {
        texColor = gAlbedoTex.Sample(gSampler, input.uv);
    }

    float3 baseColor = texColor.rgb * input.colorTint.rgb;
    if ((gMaterialFlags & 2u) != 0u) {
        // Subtle amber rim accent when rendered via async-PSO fallback material
        baseColor = lerp(baseColor, float3(0.95f, 0.68f, 0.22f), 0.25f);
    }

    const float specPower = lerp(64.0f, 6.0f, saturate(gRoughness));
    const float spec = pow(saturate(dot(n, h)), specPower) * lerp(0.55f, 0.10f, saturate(gRoughness));
    const float fresnel = pow(1.0f - saturate(dot(n, v)), 3.0f) * 0.18f;
    float3 emissive = float3(0.0f, 0.0f, 0.0f);
    if ((gMaterialFlags & 4u) != 0u) {
        emissive = input.colorTint.rgb * (0.15f + 0.10f * sin(gCameraPosAndTime.w * 3.0f));
    }

    const float3 lit = baseColor * (ambient + ndotl * 0.88f) +
                       float3(spec + fresnel, spec + fresnel, (spec + fresnel) * 1.12f) +
                       emissive;

    const float fogFactor = 1.0f - exp(-dist * max(gFogColorAndDensity.w, 0.0f));
    const float3 finalRgb = lerp(saturate(lit), gFogColorAndDensity.rgb, saturate(fogFactor));
    return float4(finalRgb, input.colorTint.a);
}
