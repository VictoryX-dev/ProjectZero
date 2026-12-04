// SPDX-License-Identifier: GPL-3.0-or-later
cbuffer HashParams : register(b0) {
    uint g_count;
    uint g_seed;
};

StructuredBuffer<uint> g_input : register(t0);
RWStructuredBuffer<uint> g_output : register(u0);

[numthreads(64, 1, 1)]
void main(uint3 dtid : SV_DispatchThreadID) {
    uint idx = dtid.x;
    if (idx >= g_count) {
        return;
    }
    uint x = g_input[idx] ^ g_seed ^ idx;
    x = (x ^ 2166136261u) * 16777619u;
    x ^= (x >> 16);
    x *= 0x85ebca6bu;
    x ^= (x >> 13);
    x *= 0xc2b2ae35u;
    x ^= (x >> 16);
    g_output[idx] = x;
}
