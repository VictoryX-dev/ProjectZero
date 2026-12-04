// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 10 DXR 1.0 Hardware Raytracing Reflections Library (ADR-049, lib_6_5)
// Compiled offline via dxc.exe (-T lib_6_5 -WX -Ges -O3) and validated by ExternalDxilIngestor.

cbuffer DxrSceneParams : register(b0) {
    uint g_width;
    uint g_height;
    float g_time_phase;
    uint g_flags;
};

RaytracingAccelerationStructure g_scene : register(t0);
RWTexture2D<float4> g_output : register(u0);

struct ReflectionPayload {
    float3 color;
    uint depth;
};

[shader("raygeneration")]
void RayGen() {
    uint2 launch_idx = DispatchRaysIndex().xy;
    uint2 launch_dim = DispatchRaysDimensions().xy;
    if (launch_idx.x >= g_width || launch_idx.y >= g_height) {
        return;
    }

    float2 uv = (float2(launch_idx) + 0.5f) / float2(launch_dim);
    float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);

    RayDesc ray;
    ray.Origin = float3(0.0f, 0.35f, -3.2f);
    ray.Direction = normalize(float3(ndc.x * 0.95f, ndc.y * 0.95f - 0.08f, 1.8f));
    ray.TMin = 0.001f;
    ray.TMax = 100.0f;

    ReflectionPayload payload;
    payload.color = float3(0.0f, 0.0f, 0.0f);
    payload.depth = 0u;

    TraceRay(
        g_scene,
        RAY_FLAG_FORCE_OPAQUE,
        0xFFu,
        0u,
        1u,
        0u,
        ray,
        payload);

    g_output[launch_idx] = float4(saturate(payload.color), 1.0f);
}

[shader("miss")]
void Miss(inout ReflectionPayload payload) {
    float3 dir = normalize(WorldRayDirection());
    float t = saturate(dir.y * 0.5f + 0.5f);
    float3 horizon = float3(0.14f, 0.24f, 0.42f);
    float3 zenith = float3(0.05f, 0.09f, 0.22f);
    float sun = pow(saturate(dot(dir, normalize(float3(0.45f, 0.55f, 0.70f)))), 12.0f);
    payload.color = lerp(horizon, zenith, t) + float3(0.95f, 0.78f, 0.42f) * sun;
}

[shader("closesthit")]
void ClosestHit(inout ReflectionPayload payload, in BuiltInTriangleIntersectionAttributes attr) {
    uint inst_id = InstanceID();
    float3 bary = float3(1.0f - attr.barycentrics.x - attr.barycentrics.y,
                         attr.barycentrics.x,
                         attr.barycentrics.y);

    float3 hit_pos = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
    float3 normal = (inst_id == 0u) ? float3(0.0f, 1.0f, 0.0f) : normalize(float3(bary.x - 0.33f, 0.65f, -0.75f));
    float3 light_dir = normalize(float3(0.45f, 0.75f, -0.45f));
    float ndotl = saturate(dot(normal, light_dir)) * 0.75f + 0.25f;

    if (inst_id == 0u) {
        // Reflective checkerboard ground plane
        int cx = int(floor(hit_pos.x * 2.5f));
        int cz = int(floor(hit_pos.z * 2.5f));
        bool chk = (((cx + cz) & 1) != 0);
        float3 base_col = chk ? float3(0.20f, 0.26f, 0.34f) : float3(0.09f, 0.12f, 0.18f);

        if (payload.depth == 0u) {
            RayDesc refl_ray;
            refl_ray.Origin = hit_pos + normal * 0.002f;
            refl_ray.Direction = reflect(normalize(WorldRayDirection()), normal);
            refl_ray.TMin = 0.001f;
            refl_ray.TMax = 100.0f;

            ReflectionPayload refl_payload;
            refl_payload.color = float3(0.0f, 0.0f, 0.0f);
            refl_payload.depth = 1u;

            TraceRay(
                g_scene,
                RAY_FLAG_FORCE_OPAQUE,
                0xFFu,
                0u,
                1u,
                0u,
                refl_ray,
                refl_payload);

            payload.color = lerp(base_col * ndotl, refl_payload.color, 0.55f);
        } else {
            payload.color = base_col * ndotl;
        }
        return;
    }

    // Vibrant hero crystal / prism triangles colored by InstanceID + barycentrics
    float3 tint = (inst_id == 1u)
                      ? float3(0.95f, 0.35f, 0.22f)
                      : ((inst_id == 2u) ? float3(0.20f, 0.88f, 0.62f)
                                         : float3(0.35f, 0.55f, 0.98f));
    float3 shaded = tint * ndotl + bary * 0.22f;
    payload.color = saturate(shaded);
}
