// SPDX-License-Identifier: GPL-3.0-or-later
// Project Zero — Milestone 7 Original Synthetic Async Compute Simulation Shader
// Updates thousands of 3D instance transforms and color tints concurrently on the Compute queue.

cbuffer SimConstants : register(b0) {
    uint gObjectCount;
    float gTimeSec;
    float gDeltaTime;
    float gOrbitScale;
    float4 gCameraPosAndSpread; // xyz = camera pos, w = vertical wave amplitude
};

struct ParticleSeed {
    float4 orbitAndScale; // x = baseAngle, y = baseHeight, z = orbitSpeed, w = scale
    float4 colorTint;     // rgb = base albedo tint, a = phase
};

struct SimulatedInstance {
    row_major float4x4 world;
    float4 colorTint;
};

StructuredBuffer<ParticleSeed> gSeeds : register(t0);
RWStructuredBuffer<SimulatedInstance> gInstances : register(u0);

[numthreads(128, 1, 1)]
void main(uint3 dtid : SV_DispatchThreadID) {
    const uint idx = dtid.x;
    if (idx >= gObjectCount) {
        return;
    }

    const ParticleSeed seed = gSeeds[idx];
    const float angle = seed.orbitAndScale.x + gTimeSec * seed.orbitAndScale.z;
    const float ringLayer = (float)(idx & 15u);
    const float baseRadius = (4.5f + ringLayer * 1.35f) * max(gOrbitScale, 0.25f);
    const float radialPulse = 0.85f * sin(gTimeSec * 1.1f + seed.colorTint.a * 6.2831853f);
    const float radius = baseRadius + radialPulse;

    const float waveAmp = max(gCameraPosAndSpread.w, 0.1f);
    const float posY = seed.orbitAndScale.y + waveAmp * sin(gTimeSec * 1.5f + angle * 2.0f);
    const float3 pos = float3(cos(angle) * radius, posY, sin(angle) * radius);

    const float rotY = angle * 1.25f + gTimeSec * 0.9f;
    const float rotX = gTimeSec * 0.65f + seed.colorTint.a * 3.1415926f;
    const float cy = cos(rotY);
    const float sy = sin(rotY);
    const float cx = cos(rotX);
    const float sx = sin(rotX);
    const float s = max(seed.orbitAndScale.w, 0.08f);

    SimulatedInstance outInst;
    outInst.world = float4x4(
        s * cy,        s * sy * sx,   s * sy * cx,  pos.x,
        0.0f,          s * cx,       -s * sx,       pos.y,
       -s * sy,        s * cy * sx,   s * cy * cx,  pos.z,
        0.0f,          0.0f,          0.0f,         1.0f);

    const float pulse = 0.82f + 0.18f * sin(gTimeSec * 2.2f + seed.colorTint.a * 6.2831853f + gDeltaTime);
    outInst.colorTint = float4(saturate(seed.colorTint.rgb * pulse), 1.0f);
    gInstances[idx] = outInst;
}
