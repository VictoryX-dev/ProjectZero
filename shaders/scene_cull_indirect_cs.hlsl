// SPDX-License-Identifier: GPL-3.0-or-later
cbuffer CullConstants : register(b0) {
    uint gInstanceCount;
    uint gIndexCountPerInstance;
    uint gStartIndexLocation;
    int  gBaseVertexLocation;
    float gTimeSec;
    float gOrbitRadius;
    float gCullMaxDistance;
    uint gReserved0;
    float4 gCameraPos;
};

struct InstanceSeed {
    float4 phaseAndScale; // x = angleOffset, y = heightOffset, z = orbitSpeed, w = scale
    float4 colorTint;
};

struct InstanceRecord {
    row_major float4x4 world;
    float4 colorTint;
};

StructuredBuffer<InstanceSeed> gSeeds : register(t0);
RWStructuredBuffer<InstanceRecord> gVisibleInstances : register(u0);
RWByteAddressBuffer gIndirectArgs : register(u1);
RWByteAddressBuffer gCommandCount : register(u2);

// Note: gIndirectArgs[0..19] (20 bytes) MUST be cleared to 0 prior to dispatch.
[numthreads(128, 1, 1)]
void main(uint3 dtid : SV_DispatchThreadID) {
    const uint idx = dtid.x;
    if (idx >= gInstanceCount) {
        return;
    }

    const InstanceSeed seed = gSeeds[idx];
    const float angle = seed.phaseAndScale.x + gTimeSec * seed.phaseAndScale.z;
    const float radius = gOrbitRadius + 2.5f * sin(gTimeSec * 0.7f + seed.phaseAndScale.x * 2.0f);
    const float3 pos = float3(
        cos(angle) * radius,
        seed.phaseAndScale.y + 0.65f * sin(gTimeSec * 1.4f + idx * 0.25f),
        sin(angle) * radius);

    const float distSq = dot(pos - gCameraPos.xyz, pos - gCameraPos.xyz);
    if (gCullMaxDistance > 0.0f && distSq > (gCullMaxDistance * gCullMaxDistance)) {
        return;
    }

    const float rotY = angle * 1.5f + gTimeSec;
    const float rotX = gTimeSec * 0.8f + idx * 0.13f;
    const float cy = cos(rotY);
    const float sy = sin(rotY);
    const float cx = cos(rotX);
    const float sx = sin(rotX);
    const float s = max(seed.phaseAndScale.w, 0.1f);

    InstanceRecord rec;
    rec.world = float4x4(
        s * cy,          s * sy * sx,   s * sy * cx,  pos.x,
        0.0f,            s * cx,       -s * sx,       pos.y,
       -s * sy,          s * cy * sx,   s * cy * cx,  pos.z,
        0.0f,            0.0f,          0.0f,         1.0f);
    rec.colorTint = seed.colorTint;

    // Atomically increment InstanceCount at byte offset 4 of D3D12_DRAW_INDEXED_ARGUMENTS.
    uint slot = 0u;
    gIndirectArgs.InterlockedAdd(4u, 1u, slot);
    gVisibleInstances[slot] = rec;

    if (slot == 0u) {
        gIndirectArgs.Store(0u, gIndexCountPerInstance);
        gIndirectArgs.Store(8u, gStartIndexLocation);
        gIndirectArgs.Store(12u, asuint(gBaseVertexLocation));
        gIndirectArgs.Store(16u, 0u);
        gCommandCount.Store(0u, 1u);
    }
}
