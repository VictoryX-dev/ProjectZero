// SPDX-License-Identifier: GPL-3.0-or-later
// Milestone 10 Amplification + Mesh + Pixel Shader Pipeline (ADR-050, as_6_5 / ms_6_5 / ps_6_5)
// Compiled offline via dxc.exe (-T as_6_5 / ms_6_5 / ps_6_5 -WX -Ges -O3).

cbuffer MeshletParams : register(b0) {
    uint g_grid_x;
    uint g_grid_y;
    float g_cull_radius;
    float g_phase;
};

struct MeshletPayload {
    uint meshlet_ids[32];
};

groupshared MeshletPayload s_payload;
groupshared uint s_visible_count;

[numthreads(32, 1, 1)]
void as_main(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID) {
    if (gtid == 0u) {
        s_visible_count = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    uint total = g_grid_x * g_grid_y;
    uint meshlet_id = gid * 32u + gtid;
    if (meshlet_id < total) {
        uint mx = meshlet_id % g_grid_x;
        uint my = meshlet_id / g_grid_x;
        float2 center = float2(
            ((float(mx) + 0.5f) / float(g_grid_x)) * 1.7f - 0.85f,
            0.85f - ((float(my) + 0.5f) / float(g_grid_y)) * 1.7f);
        // Deterministic circular frustum / cone cull test
        if (length(center) <= g_cull_radius) {
            uint slot = 0u;
            InterlockedAdd(s_visible_count, 1u, slot);
            if (slot < 32u) {
                s_payload.meshlet_ids[slot] = meshlet_id;
            }
        }
    }

    GroupMemoryBarrierWithGroupSync();
    DispatchMesh(min(s_visible_count, 32u), 1u, 1u, s_payload);
}

struct MeshVertOut {
    float4 pos   : SV_Position;
    float4 color : COLOR0;
};

[numthreads(8, 1, 1)]
[outputtopology("triangle")]
void ms_main(
    uint gtid : SV_GroupThreadID,
    uint gid : SV_GroupID,
    in payload MeshletPayload in_payload,
    out vertices MeshVertOut verts[7],
    out indices uint3 tris[6]) {
    SetMeshOutputCounts(7u, 6u);

    uint meshlet_id = in_payload.meshlet_ids[gid];
    uint mx = meshlet_id % g_grid_x;
    uint my = meshlet_id / g_grid_x;

    float cell_w = 1.6f / float(max(g_grid_x, 1u));
    float cell_h = 1.6f / float(max(g_grid_y, 1u));
    float2 center = float2(
        ((float(mx) + 0.5f) / float(max(g_grid_x, 1u))) * 1.7f - 0.85f,
        0.85f - ((float(my) + 0.5f) / float(max(g_grid_y, 1u))) * 1.7f);

    float rad = min(cell_w, cell_h) * 0.42f;
    float3 base_col = float3(
        0.25f + 0.70f * (float(mx) / float(max(g_grid_x - 1u, 1u))),
        0.25f + 0.70f * (float(my) / float(max(g_grid_y - 1u, 1u))),
        0.30f + 0.65f * frac(float(meshlet_id) * 0.37f + g_phase));

    if (gtid == 0u) {
        verts[0].pos = float4(center, 0.5f, 1.0f);
        verts[0].color = float4(saturate(base_col + 0.20f), 1.0f);
    } else if (gtid <= 6u) {
        float ang = (float(gtid - 1u) / 6.0f) * 6.2831853f + g_phase;
        float2 p = center + float2(cos(ang), sin(ang)) * rad;
        verts[gtid].pos = float4(p, 0.5f, 1.0f);
        verts[gtid].color = float4(saturate(base_col * 0.82f), 1.0f);
    }

    if (gtid < 6u) {
        uint v1 = gtid + 1u;
        uint v2 = (gtid == 5u) ? 1u : (gtid + 2u);
        tris[gtid] = uint3(0u, v2, v1);
    }
}

float4 ps_main(MeshVertOut i) : SV_Target0 {
    return i.color;
}
