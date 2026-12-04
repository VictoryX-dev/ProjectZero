// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 10 DXR 1.1 Inline RayQuery Hard Shadows Compute Shader (ADR-049, cs_6_5)
// Compiled offline via dxc.exe (-T cs_6_5 -WX -Ges -O3) and validated by ExternalDxilIngestor.

cbuffer RayQueryParams : register(b0) {
    uint g_width;
    uint g_height;
    float g_light_x;
    float g_light_y;
    float g_light_z;
    float g_phase;
    uint g_flags;
    uint g_reserved;
};

RaytracingAccelerationStructure g_scene : register(t0);
RWTexture2D<float4> g_output : register(u0);

[numthreads(8, 8, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= g_width || tid.y >= g_height) {
        return;
    }

    float2 uv = (float2(tid.xy) + 0.5f) / float2(float(g_width), float(g_height));
    float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);

    RayDesc primary;
    primary.Origin = float3(0.0f, 0.45f, -3.2f);
    primary.Direction = normalize(float3(ndc.x * 0.95f, ndc.y * 0.95f - 0.10f, 1.8f));
    primary.TMin = 0.001f;
    primary.TMax = 100.0f;

    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(g_scene, RAY_FLAG_NONE, 0xFFu, primary);
    while (q.Proceed()) {
    }

    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
        uint inst_id = q.CommittedInstanceID();
        float t_hit = q.CommittedRayT();
        float3 hit_pos = primary.Origin + primary.Direction * t_hit;

        float3 light_dir = normalize(float3(g_light_x, g_light_y, g_light_z));
        RayDesc shadow_ray;
        shadow_ray.Origin = hit_pos + float3(0.0f, 0.003f, 0.0f);
        shadow_ray.Direction = light_dir;
        shadow_ray.TMin = 0.002f;
        shadow_ray.TMax = 50.0f;

        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> sq;
        sq.TraceRayInline(g_scene, RAY_FLAG_NONE, 0xFFu, shadow_ray);
        while (sq.Proceed()) {
        }
        bool occluded = (sq.CommittedStatus() == COMMITTED_TRIANGLE_HIT);

        float3 base_col;
        if (inst_id == 0u) {
            int cx = int(floor(hit_pos.x * 2.0f));
            int cz = int(floor(hit_pos.z * 2.0f));
            bool chk = (((cx + cz) & 1) != 0);
            base_col = chk ? float3(0.74f, 0.78f, 0.84f) : float3(0.46f, 0.50f, 0.58f);
        } else if (inst_id == 1u) {
            base_col = float3(0.95f, 0.45f, 0.20f);
        } else if (inst_id == 2u) {
            base_col = float3(0.24f, 0.86f, 0.65f);
        } else {
            base_col = float3(0.40f, 0.62f, 0.96f);
        }

        float vis = occluded ? 0.22f : 1.0f;
        g_output[tid.xy] = float4(saturate(base_col * vis), 1.0f);
        return;
    }

    // Crisp sky background
    float3 bg = lerp(float3(0.08f, 0.14f, 0.26f), float3(0.18f, 0.28f, 0.48f), saturate(uv.y));
    g_output[tid.xy] = float4(bg, 1.0f);
}
