// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <Psapi.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "scene_cull_indirect_cs.hpp"
#include "scene_mesh_ps.hpp"
#include "scene_mesh_vs.hpp"

#include <pz/core/cpu_features.hpp>
#include <pz/core/platform_caps.hpp>
#include <pz/core/time.hpp>
#include <pz/core/types.hpp>
#include <pz/graphics/asset_streamer.hpp>
#include <pz/graphics/command_submission.hpp>
#include <pz/graphics/d3d12_device.hpp>
#include <pz/graphics/descriptors.hpp>
#include <pz/graphics/execute_indirect.hpp>
#include <pz/graphics/frame_pacer.hpp>
#include <pz/graphics/frame_telemetry.hpp>
#include <pz/graphics/gpu_memory.hpp>
#include <pz/graphics/gpu_queues.hpp>
#include <pz/graphics/graphics_runtime.hpp>
#include <pz/graphics/graphics_types.hpp>
#include <pz/graphics/guest_command_stream.hpp>
#include <pz/graphics/pipeline_cache.hpp>
#include <pz/graphics/subresource_state.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using pz::core::ByteSize;
using pz::core::MonotonicClock;
using pz::core::cpu_features;
using pz::core::elapsed_between;
using pz::core::platform_capabilities;
using namespace pz::graphics;
using pz::memory::FenceDependency;

volatile std::uint64_t g_dce_sink = 0;

template <typename T>
inline void do_not_optimize(const T& v) noexcept {
    g_dce_sink ^= static_cast<std::uint64_t>(v);
}

struct ProcMem {
    std::uint64_t ws_mib{0};
    std::uint64_t commit_mib{0};
};

ProcMem query_proc_mem() noexcept {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return ProcMem{
            pmc.WorkingSetSize / (1024ULL * 1024ULL),
            pmc.PrivateUsage / (1024ULL * 1024ULL)};
    }
    return {};
}

double percentile_sorted(const std::vector<double>& s, double q) noexcept {
    if (s.empty()) {
        return 0.0;
    }
    const double pos = q * static_cast<double>(s.size() - 1u);
    const auto lo = static_cast<std::size_t>(std::floor(pos));
    const auto hi = static_cast<std::size_t>(std::ceil(pos));
    const double f = pos - static_cast<double>(lo);
    return s[lo] * (1.0 - f) + s[hi] * f;
}

void print_section(std::string_view title) {
    std::cout << "\n=== " << title << " ===\n";
    std::cout << std::left << std::setw(46) << "Workload"
              << std::right << std::setw(7) << "Smpl"
              << std::setw(10) << "P50(ns)"
              << std::setw(10) << "P95(ns)"
              << std::setw(10) << "P99(ns)"
              << std::setw(11) << "P99.9(ns)"
              << std::setw(12) << "Ops/sec"
              << "  Extra\n";
    std::cout << std::string(134, '-') << '\n';
}

void print_dist(
    std::string_view name,
    std::vector<double> samples_ns,
    std::uint64_t total_ops,
    std::uint64_t wall_ns,
    std::string_view extra = {}) {
    std::sort(samples_ns.begin(), samples_ns.end());
    const double p50 = percentile_sorted(samples_ns, 0.50);
    const double p95 = percentile_sorted(samples_ns, 0.95);
    const double p99 = percentile_sorted(samples_ns, 0.99);
    const double p999 = percentile_sorted(samples_ns, 0.999);
    const double ops_s = wall_ns > 0 ? (static_cast<double>(total_ops) * 1e9 / static_cast<double>(wall_ns)) : 0.0;

    std::cout << std::left << std::setw(46) << name
              << std::right << std::setw(7) << samples_ns.size()
              << std::fixed << std::setprecision(1)
              << std::setw(10) << p50
              << std::setw(10) << p95
              << std::setw(10) << p99
              << std::setw(11) << p999
              << std::setprecision(0) << std::setw(12) << ops_s;
    if (!extra.empty()) {
        std::cout << "  " << extra;
    }
    std::cout << '\n';
}

// =============================================================================
// Shared 3D Scene Geometry, Constants & Procedural Multi-Mip Texture
// =============================================================================

struct alignas(16) SceneVertex {
    float pos[3];
    float normal[3];
    float uv[2];
};

struct alignas(16) SceneFrameConstants {
    float view_proj[16];
    float light_dir_ambient[4];
    float camera_pos_time[4];
};

struct alignas(16) InstanceRecord {
    float world[16];
    float color_tint[4];
};

struct alignas(16) InstanceSeed {
    float phase_scale[4];
    float color_tint[4];
};

struct alignas(16) CullConstants {
    std::uint32_t instance_count;
    std::uint32_t index_count;
    std::uint32_t start_index;
    std::int32_t base_vertex;
    float time_sec;
    float orbit_radius;
    float cull_max_dist;
    std::uint32_t reserved0;
    float camera_pos[4];
};

void build_cube_mesh(std::vector<SceneVertex>& verts, std::vector<std::uint32_t>& indices) {
    verts.clear();
    indices.clear();
    struct Face {
        float n[3];
        float p[4][3];
    };
    const Face faces[6] = {
        {{0, 0, 1}, {{-1, -1, 1}, {1, -1, 1}, {1, 1, 1}, {-1, 1, 1}}},
        {{0, 0, -1}, {{1, -1, -1}, {-1, -1, -1}, {-1, 1, -1}, {1, 1, -1}}},
        {{1, 0, 0}, {{1, -1, 1}, {1, -1, -1}, {1, 1, -1}, {1, 1, 1}}},
        {{-1, 0, 0}, {{-1, -1, -1}, {-1, -1, 1}, {-1, 1, 1}, {-1, 1, -1}}},
        {{0, 1, 0}, {{-1, 1, 1}, {1, 1, 1}, {1, 1, -1}, {-1, 1, -1}}},
        {{0, -1, 0}, {{-1, -1, -1}, {1, -1, -1}, {1, -1, 1}, {-1, -1, 1}}},
    };
    const float uvs[4][2] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    for (std::uint32_t f = 0; f < 6; ++f) {
        const std::uint32_t base = static_cast<std::uint32_t>(verts.size());
        for (int c = 0; c < 4; ++c) {
            SceneVertex v{};
            std::memcpy(v.pos, faces[f].p[c], sizeof(v.pos));
            std::memcpy(v.normal, faces[f].n, sizeof(v.normal));
            std::memcpy(v.uv, uvs[c], sizeof(v.uv));
            verts.push_back(v);
        }
        indices.push_back(base + 0);
        indices.push_back(base + 1);
        indices.push_back(base + 2);
        indices.push_back(base + 0);
        indices.push_back(base + 2);
        indices.push_back(base + 3);
    }
}

void build_camera_view_proj(float out_vp[16], float aspect, float angle) noexcept {
    const float cam_x = std::cos(angle) * 14.0f;
    const float cam_y = 6.5f;
    const float cam_z = std::sin(angle) * 14.0f;

    auto norm3 = [](float v[3]) {
        const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (len > 1e-6f) {
            v[0] /= len;
            v[1] /= len;
            v[2] /= len;
        }
    };
    auto cross3 = [](const float a[3], const float b[3], float r[3]) {
        r[0] = a[1] * b[2] - a[2] * b[1];
        r[1] = a[2] * b[0] - a[0] * b[2];
        r[2] = a[0] * b[1] - a[1] * b[0];
    };
    auto dot3 = [](const float a[3], const float b[3]) {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };

    float eye[3] = {cam_x, cam_y, cam_z};
    float f[3] = {-cam_x, -cam_y, -cam_z};
    norm3(f);
    float up[3] = {0.0f, 1.0f, 0.0f};
    float r[3]{};
    cross3(up, f, r);
    norm3(r);
    float u[3]{};
    cross3(f, r, u);

    // Row-major view matching HLSL mul(gViewProj, worldPos)
    float V[16] = {
        r[0], r[1], r[2], -dot3(r, eye),
        u[0], u[1], u[2], -dot3(u, eye),
        f[0], f[1], f[2], -dot3(f, eye),
        0.0f, 0.0f, 0.0f, 1.0f};

    const float fov = 1.0471975f;  // 60 deg
    const float ys = 1.0f / std::tan(fov * 0.5f);
    const float xs = ys / aspect;
    const float zn = 0.1f;
    const float zf = 200.0f;
    const float q = zf / (zf - zn);

    float P[16] = {
        xs,   0.0f, 0.0f, 0.0f,
        0.0f, ys,   0.0f, 0.0f,
        0.0f, 0.0f, q,    -zn * q,
        0.0f, 0.0f, 1.0f, 0.0f};

    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 4; ++col) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) {
                s += P[row * 4 + k] * V[k * 4 + col];
            }
            out_vp[row * 4 + col] = s;
        }
    }
}

std::vector<std::byte> generate_procedural_mip_chain(
    std::uint32_t base_w,
    std::uint32_t base_h,
    std::uint16_t mips,
    std::uint8_t variant) {
    std::vector<std::byte> out;
    for (std::uint16_t m = 0; m < mips; ++m) {
        const std::uint32_t mw = (std::max)(1u, base_w >> m);
        const std::uint32_t mh = (std::max)(1u, base_h >> m);
        const std::size_t off = out.size();
        out.resize(off + static_cast<std::size_t>(mw) * mh * 4u);
        auto* p = reinterpret_cast<std::uint8_t*>(out.data() + off);
        for (std::uint32_t y = 0; y < mh; ++y) {
            for (std::uint32_t x = 0; x < mw; ++x) {
                const bool chk = (((x >> 3u) ^ (y >> 3u)) & 1u) == 0u;
                const std::uint8_t r = static_cast<std::uint8_t>(chk ? (80 + variant * 40) : 35);
                const std::uint8_t g = static_cast<std::uint8_t>(chk ? (160 - m * 12) : 65);
                const std::uint8_t b = static_cast<std::uint8_t>(chk ? (220 - variant * 30) : 110);
                const std::size_t idx = (static_cast<std::size_t>(y) * mw + x) * 4u;
                p[idx + 0] = r;
                p[idx + 1] = g;
                p[idx + 2] = b;
                p[idx + 3] = 255u;
            }
        }
    }
    return out;
}

std::uint64_t readback_rt_checksum(
    GraphicsRuntime& rt,
    ID3D12Resource* rt_tex,
    std::uint32_t w,
    std::uint32_t h,
    GpuResourceState cur_state) {
    const D3D12_RESOURCE_DESC td = rt_tex->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row_sz = 0;
    UINT64 total = 0;
    rt.device().native_device()->GetCopyableFootprints(&td, 0, 1, 0, &fp, &rows, &row_sz, &total);

    GpuBufferDesc rbd{};
    rbd.size = ByteSize{total};
    rbd.domain = GpuHeapDomain::Readback;
    rbd.use_placed_suballocation = false;
    auto rb = rt.gpu_memory().create_buffer(rbd);
    if (!rb) {
        std::abort();
    }
    auto info = rt.gpu_memory().query_resource(*rb);

    auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct, false);
    lease->recorder().transition_resource(rt_tex, cur_state, GpuResourceState::CopySource);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = info->resource;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = rt_tex;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    lease->recorder().copy_texture_region(dst, 0, 0, 0, src, nullptr);
    lease->recorder().transition_resource(rt_tex, GpuResourceState::CopySource, cur_state);
    auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
    (void)rt.direct_queue().wait_for_epoch_cpu(tk->epoch);

    std::uint64_t hash = 14695981039346656037ULL;
    for (std::uint32_t y = 0; y < h; ++y) {
        const auto* row = reinterpret_cast<const std::uint8_t*>(
            info->mapped_cpu_ptr + static_cast<std::size_t>(y) * fp.Footprint.RowPitch);
        for (std::uint32_t x = 0; x < w * 4u; ++x) {
            hash ^= static_cast<std::uint64_t>(row[x]);
            hash *= 1099511628211ULL;
        }
    }
    (void)rt.gpu_memory().retire_resource(*rb, {});
    (void)rt.poll_and_reclaim();
    return hash;
}

// =============================================================================
// 1. 720p / 1080p / 1440p / 4K 3D Scene: Minimal Native D3D12 vs pz_graphics
// =============================================================================

void bench_720p_to_4k_scene(GraphicsRuntime& rt) {
    std::cout << "\n=== 1. 720p / 1080p / 1440p / 4K 3D Lit Multi-Mip Scene: Native D3D12 Ref vs pz_graphics ===\n";
    std::cout << "NOTE: Synthetic 3D D3D12 workload (NOT retail Xbox game FPS). Identical shaders, meshes, 256x256 9-mip texture, D32 depth, 2FiF.\n";
    std::cout << std::left << std::setw(42) << "Renderer / Resolution / Complexity"
              << std::right << std::setw(8) << "MeanFPS"
              << std::setw(8) << "P50(ms)"
              << std::setw(8) << "P95(ms)"
              << std::setw(8) << "P99(ms)"
              << std::setw(9) << "1%L(p99)"
              << std::setw(9) << "1%L(avg)"
              << std::setw(9) << "0.1L(av)"
              << std::setw(10) << "GPU_P50ms"
              << "  Notes\n";
    std::cout << std::string(134, '-') << '\n';

    auto* dev = rt.device().native_device();

    // Shared mesh & instance data
    std::vector<SceneVertex> verts;
    std::vector<std::uint32_t> indices;
    build_cube_mesh(verts, indices);

    constexpr std::uint32_t kMaxDraws = 512;
    std::vector<InstanceRecord> instances(kMaxDraws);
    std::vector<InstanceSeed> seeds(kMaxDraws);
    for (std::uint32_t i = 0; i < kMaxDraws; ++i) {
        const float angle = static_cast<float>(i) * 0.37f;
        const float radius = 4.0f + static_cast<float>(i % 7u) * 1.15f;
        const float y = (static_cast<float>((i % 9u)) - 4.0f) * 0.85f;
        const float sc = 0.38f + static_cast<float>(i % 4u) * 0.12f;
        auto& inst = instances[i];
        std::memset(&inst, 0, sizeof(inst));
        inst.world[0] = sc;
        inst.world[5] = sc;
        inst.world[10] = sc;
        inst.world[15] = 1.0f;
        inst.world[3] = std::cos(angle) * radius;
        inst.world[7] = y;
        inst.world[11] = std::sin(angle) * radius;
        inst.color_tint[0] = 0.45f + 0.5f * static_cast<float>((i * 29u) & 255u) / 255.0f;
        inst.color_tint[1] = 0.45f + 0.5f * static_cast<float>((i * 73u) & 255u) / 255.0f;
        inst.color_tint[2] = 0.55f + 0.45f * static_cast<float>((i * 131u) & 255u) / 255.0f;
        inst.color_tint[3] = 1.0f;

        seeds[i].phase_scale[0] = angle;
        seeds[i].phase_scale[1] = y;
        seeds[i].phase_scale[2] = 0.25f;
        seeds[i].phase_scale[3] = sc;
        std::memcpy(seeds[i].color_tint, inst.color_tint, sizeof(inst.color_tint));
    }

    // Upload VB, IB, Instance buffer, Seed buffer, and 256x256 9-mip texture ONCE!
    auto upload_default_buf = [&](const void* data, std::uint64_t bytes, bool allow_uav, std::string_view name) -> GpuResourceId {
        GpuBufferDesc d{};
        d.size = ByteSize{bytes};
        d.domain = GpuHeapDomain::DefaultDeviceLocal;
        d.allow_uav = allow_uav;
        d.use_placed_suballocation = true;
        d.debug_name = name;
        auto id = rt.gpu_memory().create_buffer(d);
        if (!id) {
            std::abort();
        }
        if (data != nullptr) {
            auto sl = rt.gpu_memory().allocate_upload_slice(bytes, 256);
            std::memcpy(sl->mapped_cpu_ptr, data, static_cast<std::size_t>(bytes));
            auto lease = rt.command_pool().acquire_context(GpuQueueType::Copy, false);
            lease->recorder().copy_buffer_region(
                rt.gpu_memory().native_resource(*id), 0, sl->upload_resource, sl->offset, bytes);
            auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.copy_queue());
            const FenceDependency dep{rt.copy_queue().domain_id(), tk->epoch};
            rt.gpu_memory().seal_upload_slice(sl->slice_token, std::span<const FenceDependency>{&dep, 1});
            (void)rt.copy_queue().wait_for_epoch_cpu(tk->epoch);
            (void)rt.poll_and_reclaim();
        }
        return *id;
    };

    const GpuResourceId vb_id = upload_default_buf(verts.data(), verts.size() * sizeof(SceneVertex), false, "bench_vb");
    const GpuResourceId ib_id = upload_default_buf(indices.data(), indices.size() * sizeof(std::uint32_t), false, "bench_ib");
    const GpuResourceId inst_id = upload_default_buf(instances.data(), instances.size() * sizeof(InstanceRecord), false, "bench_inst");
    const GpuResourceId seed_id = upload_default_buf(seeds.data(), seeds.size() * sizeof(InstanceSeed), false, "bench_seeds");
    const GpuResourceId vis_inst_id = upload_default_buf(nullptr, kMaxDraws * sizeof(InstanceRecord), true, "bench_vis_inst");
    const GpuResourceId indirect_args_id = upload_default_buf(nullptr, kMaxDraws * 20ULL, true, "bench_indirect_args");
    const GpuResourceId indirect_count_id = upload_default_buf(nullptr, 256ULL, true, "bench_indirect_count");

    // Constant buffers (2 FiF)
    GpuBufferDesc cbd{};
    cbd.size = ByteSize{256};
    cbd.domain = GpuHeapDomain::Upload;
    cbd.use_placed_suballocation = false;
    GpuResourceId frame_cb[2]{GpuResourceId{}, GpuResourceId{}};
    GpuResourceId cull_cb[2]{GpuResourceId{}, GpuResourceId{}};
    for (int i = 0; i < 2; ++i) {
        frame_cb[i] = *rt.gpu_memory().create_buffer(cbd);
        cull_cb[i] = *rt.gpu_memory().create_buffer(cbd);
    }

    // 256x256 9-mip texture via AssetStreamer
    auto streamer = *AssetStreamer::create(
        rt.device(), rt.gpu_memory(), rt.descriptors(), rt.copy_queue(), rt.direct_queue(),
        rt.command_pool(), rt.retirement());
    StreamTextureDesc std_tex{};
    std_tex.width = 256;
    std_tex.height = 256;
    std_tex.dxgi_format = 28;
    std_tex.mip_levels = 9;
    std_tex.array_size = 1;
    std_tex.inline_payload = generate_procedural_mip_chain(256, 256, 9, 0);
    std_tex.debug_name = "bench_albedo_256_9mip";
    const auto tex_asset_id = *streamer->request_texture_stream(std::move(std_tex));
    while (streamer->query_status(tex_asset_id)->state != StreamAssetState::DescriptorPublished) {
        (void)streamer->pump();
        (void)rt.copy_queue().wait_for_idle_cpu();
    }
    const auto tex_status = *streamer->query_status(tex_asset_id);
    const GpuResourceId albedo_tex_id = tex_status.gpu_resource;

    // PipelineCache & IndirectExecutionManager
    auto pso_cache = *PipelineCache::create(rt.device(), rt.retirement(), 2);
    auto indirect_mgr = *IndirectExecutionManager::create(
        rt.device(), rt.gpu_memory(), *pso_cache, rt.retirement());

    // Graphics Root Signature:
    // param 0: CBV b0 (SceneFrameConstants)
    // param 1: 4 x 32-bit constants b1 (DrawConstants)
    // param 2: DescriptorTable SRV t0..t1 (2 descs: gAlbedoTex + gInstances)
    // static sampler s0 (anisotropic 4x wrap)
    RootSignatureDesc gfx_rs_desc{};
    gfx_rs_desc.allow_input_assembler = true;
    gfx_rs_desc.params = {
        {RootParamKind::Cbv, 0, 0, 1, ShaderVisibility::All},
        {RootParamKind::Constants32Bit, 1, 0, 4, ShaderVisibility::All},
        {RootParamKind::DescriptorTableSrv, 0, 0, 2, ShaderVisibility::All},
    };
    gfx_rs_desc.static_samplers = {{0, 0, true, true, 4, false, ShaderVisibility::Pixel}};
    gfx_rs_desc.debug_name = "bench_scene_rs";
    const auto gfx_rs = *pso_cache->create_root_signature(gfx_rs_desc);

    GraphicsPipelineDesc gfx_pso_desc{};
    gfx_pso_desc.root_signature = gfx_rs;
    gfx_pso_desc.vs_dxil = std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(kSceneMeshVsDxil),
        sizeof(kSceneMeshVsDxil)};
    gfx_pso_desc.ps_dxil = std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(kSceneMeshPsDxil),
        sizeof(kSceneMeshPsDxil)};
    gfx_pso_desc.input_layout = {
        {"POSITION", 0, 6, 0, 0, false, 0},
        {"NORMAL", 0, 6, 0, 12, false, 0},
        {"TEXCOORD", 0, 16, 0, 24, false, 0},
    };
    gfx_pso_desc.rtv_formats[0] = 28u;
    gfx_pso_desc.num_render_targets = 1;
    gfx_pso_desc.dsv_format = 40u;  // D32_FLOAT
    gfx_pso_desc.depth_enable = true;
    gfx_pso_desc.depth_write = true;
    gfx_pso_desc.cull_mode = 3u;
    gfx_pso_desc.debug_name = "bench_scene_pso";
    const auto gfx_pso = *pso_cache->get_or_create_graphics(gfx_pso_desc);

    // Compute Cull Root Signature:
    // param 0: CBV b0 (CullConstants)
    // param 1: SRV t0 (gSeeds)
    // param 2: DescriptorTable UAV u0..u2 (gVisibleInstances, gIndirectArgs, gCommandCount)
    RootSignatureDesc cs_rs_desc{};
    cs_rs_desc.allow_input_assembler = false;
    cs_rs_desc.params = {
        {RootParamKind::Cbv, 0, 0, 1, ShaderVisibility::All},
        {RootParamKind::Srv, 0, 0, 1, ShaderVisibility::All},
        {RootParamKind::DescriptorTableUav, 0, 0, 3, ShaderVisibility::All},
    };
    cs_rs_desc.debug_name = "bench_cull_rs";
    const auto cs_rs = *pso_cache->create_root_signature(cs_rs_desc);

    ComputePipelineDesc cs_pso_desc{};
    cs_pso_desc.root_signature = cs_rs;
    cs_pso_desc.cs_dxil = std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(kSceneCullIndirectCsDxil),
        sizeof(kSceneCullIndirectCsDxil)};
    cs_pso_desc.debug_name = "bench_cull_pso";
    const auto cs_pso = *pso_cache->get_or_create_compute(cs_pso_desc);

    // Indirect signature: 1-dword root constant (gBaseInstanceIndex at param 1, offset 0)
    // + DrawIndexed (24-byte stride) so every indirect draw renders its exact unique instance
    // (100% bit-exact equivalent to native_d3d12_ref and pz_direct_stream!).
    IndirectSignatureDesc ind_desc{};
    ind_desc.args = {
        {IndirectArgKind::Constant, 1u, 0u, 1u, 0u},
        {IndirectArgKind::DrawIndexed, 0u, 0u, 0u, 0u},
    };
    ind_desc.byte_stride = 24u;
    ind_desc.root_signature = gfx_rs;
    ind_desc.debug_name = "bench_const_draw_indexed_sig";
    const auto ind_sig = *indirect_mgr->create_signature(ind_desc);

    // Populate static 24-byte indirect argument buffer matching instances[0..kMaxDraws-1]
    struct alignas(4) IndirectDrawCmd {
        std::uint32_t base_instance;
        D3D12_DRAW_INDEXED_ARGUMENTS draw;
    };
    static_assert(sizeof(IndirectDrawCmd) == 24);
    std::vector<IndirectDrawCmd> ind_cmds(kMaxDraws);
    for (std::uint32_t d = 0; d < kMaxDraws; ++d) {
        ind_cmds[d].base_instance = d;
        ind_cmds[d].draw.IndexCountPerInstance = static_cast<UINT>(indices.size());
        ind_cmds[d].draw.InstanceCount = 1u;
        ind_cmds[d].draw.StartIndexLocation = 0u;
        ind_cmds[d].draw.BaseVertexLocation = 0;
        ind_cmds[d].draw.StartInstanceLocation = 0u;
    }
    const GpuResourceId ind_draw_buf_id = upload_default_buf(
        ind_cmds.data(), ind_cmds.size() * sizeof(IndirectDrawCmd), false, "bench_ind_draw_cmds");

    // Build persistent shader-visible descriptor tables:
    // Table A (direct draws): [t0=albedo, t1=inst_id]
    // Table B (indirect draws): [t0=albedo, t1=vis_inst_id]
    // Table C (compute cull UAVs): [u0=vis_inst_id, u1=indirect_args_id, u2=indirect_count_id]
    auto make_struct_srv = [&](GpuResourceId rid, std::uint32_t count, std::uint32_t stride) {
        auto h = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Buffer.NumElements = count;
        d.Buffer.StructureByteStride = stride;
        (void)rt.descriptors().create_buffer_srv(h, rt.gpu_memory().native_resource(rid), d);
        return h;
    };
    const auto inst_srv_cpu = make_struct_srv(inst_id, kMaxDraws, sizeof(InstanceRecord));
    const auto vis_srv_cpu = make_struct_srv(vis_inst_id, kMaxDraws, sizeof(InstanceRecord));

    const auto tbl_direct = *rt.descriptors().allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, 2);
    (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, tbl_direct, 0, tex_status.cpu_srv);
    (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, tbl_direct, 1, inst_srv_cpu);

    const auto tbl_indirect = *rt.descriptors().allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, 2);
    (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, tbl_indirect, 0, tex_status.cpu_srv);
    (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, tbl_indirect, 1, vis_srv_cpu);

    auto uav_vis = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_UNKNOWN;
        u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = kMaxDraws;
        u.Buffer.StructureByteStride = sizeof(InstanceRecord);
        (void)rt.descriptors().create_buffer_uav(uav_vis, rt.gpu_memory().native_resource(vis_inst_id), u);
    }
    auto uav_args = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_TYPELESS;
        u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = (kMaxDraws * 20u) / 4u;
        u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        (void)rt.descriptors().create_buffer_uav(uav_args, rt.gpu_memory().native_resource(indirect_args_id), u);
    }
    auto uav_cnt = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_TYPELESS;
        u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = 1;
        u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        (void)rt.descriptors().create_buffer_uav(uav_cnt, rt.gpu_memory().native_resource(indirect_count_id), u);
    }
    const auto tbl_cull = *rt.descriptors().allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, 3);
    (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, tbl_cull, 0, uav_vis);
    (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, tbl_cull, 1, uav_args);
    (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, tbl_cull, 2, uav_cnt);

    // Zero-4B upload buffer for clearing indirect_count before compute cull
    GpuBufferDesc zero_d{};
    zero_d.size = ByteSize{256};
    zero_d.domain = GpuHeapDomain::Upload;
    zero_d.use_placed_suballocation = false;
    const auto zero_buf = *rt.gpu_memory().create_buffer(zero_d);
    std::memset(rt.gpu_memory().query_resource(zero_buf)->mapped_cpu_ptr, 0, 256);

    // Timestamp profiler on Direct queue
    auto ts_prof = *GpuTimestampProfiler::create(rt.device(), rt.direct_queue(), 64);

    // Minimal Raw Native D3D12 reference objects (exact same PSO, RS, VB, IB, texture!)
    ComPtr<ID3D12CommandAllocator> raw_alloc[2];
    ComPtr<ID3D12GraphicsCommandList> raw_list[2];
    for (int i = 0; i < 2; ++i) {
        dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&raw_alloc[i]));
        dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, raw_alloc[i].Get(), nullptr, IID_PPV_ARGS(&raw_list[i]));
        raw_list[i]->Close();
    }
    ComPtr<ID3D12Fence> raw_fence;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&raw_fence));
    HANDLE raw_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::uint64_t raw_next_ep = 1;

    ID3D12DescriptorHeap* gpu_heaps[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
    D3D12_VERTEX_BUFFER_VIEW vbv{
        rt.gpu_memory().query_resource(vb_id)->gpu_va,
        static_cast<UINT>(verts.size() * sizeof(SceneVertex)),
        static_cast<UINT>(sizeof(SceneVertex))};
    D3D12_INDEX_BUFFER_VIEW ibv{
        rt.gpu_memory().query_resource(ib_id)->gpu_va,
        static_cast<UINT>(indices.size() * sizeof(std::uint32_t)),
        DXGI_FORMAT_R32_UINT};

    struct CaseSpec {
        std::uint32_t w;
        std::uint32_t h;
        std::uint32_t draws;
        const char* res_tag;
    };
    const CaseSpec cases[] = {
        {1280, 720, 64, "720p"},
        {1920, 1080, 64, "1080p"},
        {2560, 1440, 64, "1440p"},
        {3840, 2160, 64, "2160p"},
        {1920, 1080, 512, "1080p-512d"},
        {3840, 2160, 512, "2160p-512d"},
    };

    constexpr std::uint32_t kWarmupFrames = 30;
    constexpr std::uint32_t kSteadyFrames = 200;

    std::uint64_t eq_checksum_native = 0;
    std::uint64_t eq_checksum_direct = 0;
    std::uint64_t eq_checksum_ir = 0;
    std::uint64_t eq_checksum_indirect = 0;

    for (const auto& cs : cases) {
        // Create RT + Depth for this resolution
        GpuTexture2DDesc rtd{};
        rtd.width = cs.w;
        rtd.height = cs.h;
        rtd.dxgi_format = 28;
        rtd.allow_render_target = true;
        rtd.debug_name = "bench_rt";
        const auto rt_id = *rt.gpu_memory().create_texture_2d(rtd);
        auto* rt_res = rt.gpu_memory().native_resource(rt_id);
        const auto rtv_h = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Rtv);
        (void)rt.descriptors().create_rtv(rtv_h, rt_res, nullptr);
        const auto rtv_cpu = *rt.descriptors().resolve_cpu_handle(rtv_h);

        GpuTexture2DDesc dsd{};
        dsd.width = cs.w;
        dsd.height = cs.h;
        dsd.dxgi_format = 40;  // D32_FLOAT
        dsd.allow_depth_stencil = true;
        dsd.debug_name = "bench_ds";
        const auto ds_id = *rt.gpu_memory().create_texture_2d(dsd);
        auto* ds_res = rt.gpu_memory().native_resource(ds_id);
        const auto dsv_h = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Dsv);
        (void)rt.descriptors().create_dsv(dsv_h, ds_res, nullptr);
        const auto dsv_cpu = *rt.descriptors().resolve_cpu_handle(dsv_h);

        // Transition DS once to DepthWrite, RT starts in Common -> RenderTarget per frame
        {
            auto l = rt.command_pool().acquire_context(GpuQueueType::Direct, false);
            l->recorder().transition_resource(ds_res, GpuResourceState::Common, GpuResourceState::DepthWrite);
            auto tk = rt.command_pool().submit_and_recycle(std::move(*l), rt.direct_queue());
            (void)rt.direct_queue().wait_for_epoch_cpu(tk->epoch);
        }

        const float aspect = static_cast<float>(cs.w) / static_cast<float>(cs.h);
        const float clear_rgba[4] = {0.06f, 0.08f, 0.13f, 1.0f};
        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(cs.w), static_cast<float>(cs.h), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, static_cast<LONG>(cs.w), static_cast<LONG>(cs.h)};

        auto update_frame_cb = [&](int slot, float angle) {
            SceneFrameConstants fc{};
            build_camera_view_proj(fc.view_proj, aspect, angle);
            fc.light_dir_ambient[0] = 0.577f;
            fc.light_dir_ambient[1] = 0.707f;
            fc.light_dir_ambient[2] = 0.408f;
            fc.light_dir_ambient[3] = 0.25f;
            fc.camera_pos_time[0] = std::cos(angle) * 14.0f;
            fc.camera_pos_time[1] = 6.5f;
            fc.camera_pos_time[2] = std::sin(angle) * 14.0f;
            fc.camera_pos_time[3] = angle;
            std::memcpy(rt.gpu_memory().query_resource(frame_cb[slot])->mapped_cpu_ptr, &fc, sizeof(fc));
        };

        auto print_scene_row = [&](
            std::string_view label,
            const FrameDistributionStats& st,
            double gpu_p50_ms,
            std::string_view notes) {
            std::cout << std::left << std::setw(42) << label
                      << std::right << std::fixed
                      << std::setprecision(1) << std::setw(8) << st.mean_fps
                      << std::setprecision(3) << std::setw(8) << st.median_ms
                      << std::setw(8) << st.p95_ms
                      << std::setw(8) << st.p99_ms
                      << std::setprecision(1) << std::setw(9) << st.low_1pct_fps_percentile
                      << std::setw(9) << st.low_1pct_fps_mean_slowest
                      << std::setw(9) << st.low_0_1pct_fps_mean_slowest;
            if (gpu_p50_ms >= 0.0) {
                std::cout << std::setprecision(3) << std::setw(10) << gpu_p50_ms;
            } else {
                std::cout << std::setw(10) << "same_gpu";
            }
            std::cout << "  " << notes << '\n';
        };

        // ---- Mode A: Minimal Raw Native D3D12 Reference (2 FiF) ----
        {
            auto pacer = *FramePacer::create(FramePacerConfig{2, 0, false});
            pacer->set_phase(PacingPhase::Warmup);
            std::uint64_t slot_ep[2] = {0, 0};
            std::vector<double> gpu_ms;
            gpu_ms.reserve(kSteadyFrames);
            auto* raw_q = rt.direct_queue().native_queue();
            auto* raw_rs = pso_cache->native_root_signature(gfx_rs);
            auto* raw_pso = pso_cache->native_pipeline(gfx_pso);

            for (std::uint32_t f = 0; f < kWarmupFrames + kSteadyFrames; ++f) {
                if (f == kWarmupFrames) {
                    pacer->set_phase(PacingPhase::SteadyState);
                }
                const auto t0 = MonotonicClock::now();
                const int slot = static_cast<int>(f & 1u);
                if (slot_ep[slot] != 0 && raw_fence->GetCompletedValue() < slot_ep[slot]) {
                    raw_fence->SetEventOnCompletion(slot_ep[slot], raw_ev);
                    WaitForSingleObject(raw_ev, INFINITE);
                }
                if (f >= kWarmupFrames + 2u) {
                    auto ns = ts_prof->read_elapsed_ns(static_cast<std::uint32_t>(slot * 2), static_cast<std::uint32_t>(slot * 2 + 1));
                    if (ns.has_value()) {
                        gpu_ms.push_back(*ns / 1e6);
                    }
                }

                const float angle = (f == kWarmupFrames + kSteadyFrames - 1u) ? 0.5f : (0.5f + static_cast<float>(f) * 0.01f);
                update_frame_cb(slot, angle);

                raw_alloc[slot]->Reset();
                raw_list[slot]->Reset(raw_alloc[slot].Get(), raw_pso);
                auto* cl = raw_list[slot].Get();

                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = rt_res;
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                cl->ResourceBarrier(1, &b);

                (void)ts_prof->write_timestamp(cl, static_cast<std::uint32_t>(slot * 2));
                cl->ClearRenderTargetView(rtv_cpu, clear_rgba, 0, nullptr);
                cl->ClearDepthStencilView(dsv_cpu, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                cl->OMSetRenderTargets(1, &rtv_cpu, FALSE, &dsv_cpu);
                cl->RSSetViewports(1, &vp);
                cl->RSSetScissorRects(1, &sc);
                cl->SetDescriptorHeaps(1, gpu_heaps);
                cl->SetGraphicsRootSignature(raw_rs);
                cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                cl->IASetVertexBuffers(0, 1, &vbv);
                cl->IASetIndexBuffer(&ibv);
                cl->SetGraphicsRootConstantBufferView(0, rt.gpu_memory().query_resource(frame_cb[slot])->gpu_va);
                cl->SetGraphicsRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE{tbl_direct.gpu_handle_ptr});

                for (std::uint32_t d = 0; d < cs.draws; ++d) {
                    const std::uint32_t dc[4] = {d, 1u, 0x3F800000u /*1.0f*/, 0x42000000u /*32.0f*/};
                    cl->SetGraphicsRoot32BitConstants(1, 4, dc, 0);
                    cl->DrawIndexedInstanced(static_cast<UINT>(indices.size()), 1, 0, 0, 0);
                }

                (void)ts_prof->write_timestamp(cl, static_cast<std::uint32_t>(slot * 2 + 1));
                (void)ts_prof->resolve_queries(cl, static_cast<std::uint32_t>(slot * 2), 2);
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                cl->ResourceBarrier(1, &b);
                cl->Close();

                ID3D12CommandList* lists[1] = {cl};
                raw_q->ExecuteCommandLists(1, lists);
                const std::uint64_t ep = raw_next_ep++;
                raw_q->Signal(raw_fence.Get(), ep);
                slot_ep[slot] = ep;

                const auto t1 = MonotonicClock::now();
                pacer->record_external_sample_ms(
                    f < kWarmupFrames ? PacingPhase::Warmup : PacingPhase::SteadyState,
                    static_cast<double>(elapsed_between(t0, t1).nanoseconds) / 1e6);
            }
            for (int i = 0; i < 2; ++i) {
                if (slot_ep[i] != 0 && raw_fence->GetCompletedValue() < slot_ep[i]) {
                    raw_fence->SetEventOnCompletion(slot_ep[i], raw_ev);
                    WaitForSingleObject(raw_ev, INFINITE);
                }
            }
            if (cs.w == 1280 && cs.draws == 64) {
                eq_checksum_native = readback_rt_checksum(rt, rt_res, cs.w, cs.h, GpuResourceState::Common);
            }
            std::sort(gpu_ms.begin(), gpu_ms.end());
            print_scene_row(
                std::string("native_d3d12_ref (") + cs.res_tag + ")",
                pacer->compute_stats(PacingPhase::SteadyState),
                percentile_sorted(gpu_ms, 0.50),
                "minimal raw D3D12 baseline");
        }

        // ---- Mode B & C: pz_graphics Direct vs LinearCommandIR (coalescing=ON) ----
        for (int ir_mode = 0; ir_mode < 2; ++ir_mode) {
            if (ir_mode == 1 && cs.draws > 64) {
                continue;  // IR compared across all 4 standard resolutions 720p..2160p
            }
            const bool use_ir = (ir_mode == 1);

            auto pacer = *FramePacer::create(FramePacerConfig{2, 0, false});
            pacer->set_phase(PacingPhase::Warmup);
            std::vector<double> gpu_ms;
            gpu_ms.reserve(kSteadyFrames);
            GuestCommandValidator validator;
            GuestCommandStreamBuilder builder;

            for (std::uint32_t f = 0; f < kWarmupFrames + kSteadyFrames; ++f) {
                if (f == kWarmupFrames) {
                    pacer->set_phase(PacingPhase::SteadyState);
                }
                auto beg = *pacer->begin_frame(rt.direct_queue(), nullptr);
                const int slot = static_cast<int>(beg.slot_index);
                (void)rt.poll_and_reclaim();
                if (f >= kWarmupFrames + 2u) {
                    auto ns = ts_prof->read_elapsed_ns(static_cast<std::uint32_t>(slot * 2), static_cast<std::uint32_t>(slot * 2 + 1));
                    if (ns.has_value()) {
                        gpu_ms.push_back(*ns / 1e6);
                    }
                }

                const float angle = (f == kWarmupFrames + kSteadyFrames - 1u) ? 0.5f : (0.5f + static_cast<float>(f) * 0.01f);
                update_frame_cb(slot, angle);

                // Layer 1 -> Layer 2 -> Layer 3 synthetic guest command stream!
                builder.clear();
                builder.append_set_graphics_pipeline(gfx_pso, 4u);
                builder.append_set_viewport_scissor(GuestCmdSetViewportScissor{
                    0.0f, 0.0f, static_cast<float>(cs.w), static_cast<float>(cs.h), 0.0f, 1.0f,
                    0, 0, static_cast<std::int32_t>(cs.w), static_cast<std::int32_t>(cs.h)});
                builder.append_set_vertex_buffer(0, vb_id, 0, vbv.SizeInBytes, vbv.StrideInBytes);
                builder.append_set_index_buffer(ib_id, 0, ibv.SizeInBytes, true);
                builder.append_set_root_cbv(false, 0, frame_cb[slot], 0);
                builder.append_set_root_table(false, 2, tbl_direct.gpu_handle_ptr);
                for (std::uint32_t d = 0; d < cs.draws; ++d) {
                    const std::uint32_t dc[4] = {d, 1u, 0x3F800000u, 0x42000000u};
                    builder.append_set_root_constants(false, 1, dc, 0);
                    builder.append_draw_indexed_instanced(static_cast<std::uint32_t>(indices.size()), 1, 0, 0, 0);
                }

                auto validated = *validator.validate_stream(
                    builder.data(), GpuQueueType::Direct, *pso_cache, rt.gpu_memory(), indirect_mgr.get());

                auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct, use_ir, use_ir);
                auto& rec = lease->recorder();
                rec.transition_resource(rt_res, GpuResourceState::Common, GpuResourceState::RenderTarget);
                if (!use_ir) {
                    (void)ts_prof->write_timestamp(rec.native_command_list(), static_cast<std::uint32_t>(slot * 2));
                }
                rec.clear_render_target(rtv_cpu, clear_rgba);
                rec.clear_depth_stencil(dsv_cpu, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0);
                rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_cpu, 1}, &dsv_cpu);
                rec.set_descriptor_heaps(gpu_heaps);
                if (!validator.execute_validated_stream(validated, rec, nullptr, indirect_mgr.get())) {
                    std::abort();
                }
                if (!use_ir) {
                    (void)ts_prof->write_timestamp(rec.native_command_list(), static_cast<std::uint32_t>(slot * 2 + 1));
                    (void)ts_prof->resolve_queries(rec.native_command_list(), static_cast<std::uint32_t>(slot * 2), 2);
                }
                rec.transition_resource(rt_res, GpuResourceState::RenderTarget, GpuResourceState::Common);

                auto tk = *rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
                (void)pacer->end_frame(beg.slot_index, tk.epoch, beg.frame_start_ts);
            }
            (void)rt.wait_for_gpu_idle();
            if (cs.w == 1280 && cs.draws == 64) {
                const std::uint64_t csum = readback_rt_checksum(rt, rt_res, cs.w, cs.h, GpuResourceState::Common);
                if (!use_ir) {
                    eq_checksum_direct = csum;
                } else {
                    eq_checksum_ir = csum;
                }
            }
            std::sort(gpu_ms.begin(), gpu_ms.end());
            print_scene_row(
                std::string(use_ir ? "pz_command_ir_coal (" : "pz_direct_stream (") + cs.res_tag + ")",
                pacer->compute_stats(PacingPhase::SteadyState),
                use_ir ? -1.0 : percentile_sorted(gpu_ms, 0.50),
                use_ir ? "3-layer + IR coalescing" : "3-layer + DirectD3D12");
        }

        // ---- Mode D: Compute-Cull + ExecuteIndirect (Direct queue, UAV -> INDIRECT_ARGUMENT) ----
        {
            auto pacer = *FramePacer::create(FramePacerConfig{2, 0, false});
            pacer->set_phase(PacingPhase::Warmup);
            std::vector<double> gpu_ms;
            gpu_ms.reserve(kSteadyFrames);
            SubresourceStateTracker tracker;
            auto* vis_res = rt.gpu_memory().native_resource(vis_inst_id);
            auto* args_res = rt.gpu_memory().native_resource(indirect_args_id);
            auto* cnt_res = rt.gpu_memory().native_resource(indirect_count_id);
            auto* ind_draw_res = rt.gpu_memory().native_resource(ind_draw_buf_id);
            (void)tracker.register_resource(vis_res, GpuResourceState::Common, 1);
            (void)tracker.register_resource(args_res, GpuResourceState::Common, 1);
            (void)tracker.register_resource(cnt_res, GpuResourceState::Common, 1);
            (void)tracker.register_resource(ind_draw_res, GpuResourceState::Common, 1);

            for (std::uint32_t f = 0; f < kWarmupFrames + kSteadyFrames; ++f) {
                if (f == kWarmupFrames) {
                    pacer->set_phase(PacingPhase::SteadyState);
                }
                auto beg = *pacer->begin_frame(rt.direct_queue(), nullptr);
                const int slot = static_cast<int>(beg.slot_index);
                (void)rt.poll_and_reclaim();
                if (f >= kWarmupFrames + 2u) {
                    auto ns = ts_prof->read_elapsed_ns(static_cast<std::uint32_t>(slot * 2), static_cast<std::uint32_t>(slot * 2 + 1));
                    if (ns.has_value()) {
                        gpu_ms.push_back(*ns / 1e6);
                    }
                }

                const float angle = (f == kWarmupFrames + kSteadyFrames - 1u) ? 0.5f : (0.5f + static_cast<float>(f) * 0.01f);
                update_frame_cb(slot, angle);

                CullConstants cc{};
                cc.instance_count = cs.draws;
                cc.index_count = static_cast<std::uint32_t>(indices.size());
                cc.start_index = 0;
                cc.base_vertex = 0;
                cc.time_sec = angle;
                cc.orbit_radius = 6.0f;
                cc.cull_max_dist = 1000.0f;
                cc.camera_pos[0] = std::cos(angle) * 14.0f;
                cc.camera_pos[1] = 6.5f;
                cc.camera_pos[2] = std::sin(angle) * 14.0f;
                std::memcpy(rt.gpu_memory().query_resource(cull_cb[slot])->mapped_cpu_ptr, &cc, sizeof(cc));

                auto lease = rt.command_pool().acquire_context(GpuQueueType::Direct, false);
                auto& rec = lease->recorder();

                (void)ts_prof->write_timestamp(rec.native_command_list(), static_cast<std::uint32_t>(slot * 2));

                // 1. Reset gIndirectArgs[0..19] & gCommandCount[0..3] before compute cull
                (void)tracker.require_state(args_res, GpuResourceState::CopyDest, GpuQueueType::Direct);
                (void)tracker.require_state(cnt_res, GpuResourceState::CopyDest, GpuQueueType::Direct);
                tracker.emit_barriers(rec);
                rec.copy_buffer_region(args_res, 0, rt.gpu_memory().native_resource(zero_buf), 0, 20);
                rec.copy_buffer_region(cnt_res, 0, rt.gpu_memory().native_resource(zero_buf), 0, 4);

                // 2. Compute cull pass (exercises Compute -> UAV -> IndirectArgument pipeline)
                (void)tracker.require_state(vis_res, GpuResourceState::UnorderedAccess, GpuQueueType::Direct);
                (void)tracker.require_state(args_res, GpuResourceState::UnorderedAccess, GpuQueueType::Direct);
                (void)tracker.require_state(cnt_res, GpuResourceState::UnorderedAccess, GpuQueueType::Direct);
                tracker.emit_barriers(rec);

                rec.set_descriptor_heaps(gpu_heaps);
                rec.set_compute_pipeline(pso_cache->native_root_signature(cs_rs), pso_cache->native_pipeline(cs_pso));
                rec.set_compute_root_cbv(0, rt.gpu_memory().query_resource(cull_cb[slot])->gpu_va);
                rec.native_command_list()->SetComputeRootShaderResourceView(
                    1, rt.gpu_memory().query_resource(seed_id)->gpu_va);
                rec.set_compute_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{tbl_cull.gpu_handle_ptr});
                rec.dispatch((cs.draws + 127u) / 128u, 1, 1);

                // Ensure UAV -> IndirectArgument transition on cull outputs before graphics pass
                (void)tracker.require_state(args_res, GpuResourceState::IndirectArgument, GpuQueueType::Direct);
                (void)tracker.require_state(cnt_res, GpuResourceState::IndirectArgument, GpuQueueType::Direct);
                tracker.emit_barriers(rec);

                // 3. Graphics pass via validated ExecuteIndirect (all cs.draws identical 24B commands!)
                rec.transition_resource(rt_res, GpuResourceState::Common, GpuResourceState::RenderTarget);
                rec.clear_render_target(rtv_cpu, clear_rgba);
                rec.clear_depth_stencil(dsv_cpu, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0);
                rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_cpu, 1}, &dsv_cpu);
                rec.set_viewport_and_scissor(vp, sc);
                rec.set_graphics_pipeline(
                    pso_cache->native_root_signature(gfx_rs), pso_cache->native_pipeline(gfx_pso),
                    D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                rec.set_vertex_buffers(0, std::span<const D3D12_VERTEX_BUFFER_VIEW>{&vbv, 1});
                rec.set_index_buffer(&ibv);
                rec.set_graphics_root_cbv(0, rt.gpu_memory().query_resource(frame_cb[slot])->gpu_va);
                const std::uint32_t dc[4] = {0u, 1u, 0x3F800000u, 0x42000000u};
                rec.set_graphics_root_32bit_constants(1, 4, dc, 0);
                rec.set_graphics_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{tbl_direct.gpu_handle_ptr});

                IndirectExecutionDesc ied{};
                ied.signature = ind_sig;
                ied.bound_root_signature = gfx_rs;
                ied.max_command_count = cs.draws;
                ied.argument_buffer = ind_draw_buf_id;
                ied.queue = GpuQueueType::Direct;
                if (!indirect_mgr->validate_and_record_indirect(ied, rec, &tracker)) {
                    std::abort();
                }

                (void)ts_prof->write_timestamp(rec.native_command_list(), static_cast<std::uint32_t>(slot * 2 + 1));
                (void)ts_prof->resolve_queries(rec.native_command_list(), static_cast<std::uint32_t>(slot * 2), 2);
                rec.transition_resource(rt_res, GpuResourceState::RenderTarget, GpuResourceState::Common);

                auto tk = *rt.command_pool().submit_and_recycle(std::move(*lease), rt.direct_queue());
                (void)pacer->end_frame(beg.slot_index, tk.epoch, beg.frame_start_ts);
            }
            (void)rt.wait_for_gpu_idle();
            if (cs.w == 1280 && cs.draws == 64) {
                eq_checksum_indirect = readback_rt_checksum(rt, rt_res, cs.w, cs.h, GpuResourceState::Common);
            }
            std::sort(gpu_ms.begin(), gpu_ms.end());
            print_scene_row(
                std::string("pz_cull+execute_indirect (") + cs.res_tag + ")",
                pacer->compute_stats(PacingPhase::SteadyState),
                percentile_sorted(gpu_ms, 0.50),
                "GPU cull + ExecuteIndirect (24B)");
        }

        (void)rt.descriptors().free_cpu_descriptor(rtv_h);
        (void)rt.descriptors().free_cpu_descriptor(dsv_h);
        (void)rt.gpu_memory().retire_resource(rt_id, {});
        (void)rt.gpu_memory().retire_resource(ds_id, {});
        (void)rt.wait_for_gpu_idle();
    }

    std::cout << "720p Pixel Equivalence Checksum : Native=0x" << std::hex << eq_checksum_native
              << " Direct=0x" << eq_checksum_direct << " CommandIR=0x" << eq_checksum_ir
              << " ExecuteIndirect=0x" << eq_checksum_indirect << std::dec
              << " -> " << ((eq_checksum_native == eq_checksum_direct &&
                             eq_checksum_direct == eq_checksum_ir &&
                             eq_checksum_ir == eq_checksum_indirect)
                                ? "ALL 4 BIT-EXACT MATCH"
                                : "MISMATCH!")
              << '\n';
    do_not_optimize(eq_checksum_native ^ eq_checksum_direct ^ eq_checksum_ir ^ eq_checksum_indirect);

    CloseHandle(raw_ev);
    raw_fence.Reset();
    for (int i = 0; i < 2; ++i) {
        raw_list[i].Reset();
        raw_alloc[i].Reset();
    }
    ts_prof.reset();
    (void)rt.descriptors().retire_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, tbl_direct, {});
    (void)rt.descriptors().retire_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, tbl_indirect, {});
    (void)rt.descriptors().retire_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, tbl_cull, {});
    (void)rt.descriptors().free_cpu_descriptor(inst_srv_cpu);
    (void)rt.descriptors().free_cpu_descriptor(vis_srv_cpu);
    (void)rt.descriptors().free_cpu_descriptor(uav_vis);
    (void)rt.descriptors().free_cpu_descriptor(uav_args);
    (void)rt.descriptors().free_cpu_descriptor(uav_cnt);
    (void)streamer->shutdown();
    indirect_mgr->shutdown();
    pso_cache->shutdown();
    for (GpuResourceId rid : {vb_id, ib_id, inst_id, seed_id, vis_inst_id, indirect_args_id, indirect_count_id, ind_draw_buf_id, zero_buf, frame_cb[0], frame_cb[1], cull_cb[0], cull_cb[1]}) {
        (void)rt.gpu_memory().retire_resource(rid, {});
    }
    (void)albedo_tex_id;
    (void)rt.wait_for_gpu_idle();
}

// =============================================================================
// 2. Section 14: 6-Part GPU Allocation & Residency Cost Breakdown (ADR-031)
// =============================================================================

void bench_section14_allocation_breakdown(GraphicsRuntime& rt) {
    print_section("2. Section 14: 6-Part GPU Allocation & Residency Breakdown (ADR-031)");

    const std::uint64_t sizes[] = {64ULL * 1024ULL, 1024ULL * 1024ULL};
    for (std::uint64_t sz : sizes) {
        const std::string tag = (sz == 65536ULL) ? "64KiB" : "1MiB";
        constexpr std::size_t kRuns = 1000;

        // (1) Pure CPU heap metadata block suballocation (zero D3D12 calls)
        {
            std::vector<double> lat;
            lat.reserve(kRuns);
            const auto w0 = MonotonicClock::now();
            for (std::size_t i = 0; i < kRuns; ++i) {
                const auto t0 = MonotonicClock::now();
                auto h = rt.gpu_memory().allocate_placed_block_metadata_only(sz);
                (void)rt.gpu_memory().free_placed_block_metadata_only(*h);
                const auto t1 = MonotonicClock::now();
                lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
                do_not_optimize(h->offset);
            }
            const auto w1 = MonotonicClock::now();
            print_dist("s14/1_metadata_suballoc_only (" + tag + ")", std::move(lat), kRuns, elapsed_between(w0, w1).nanoseconds, "CPU bookkeeping only");
        }

        // (2) CreatePlacedResource inside already-resident persistent 64 MiB ID3D12Heap
        {
            std::vector<double> lat;
            lat.reserve(kRuns);
            GpuBufferDesc bd{};
            bd.size = ByteSize{sz};
            bd.domain = GpuHeapDomain::DefaultDeviceLocal;
            bd.use_placed_suballocation = true;
            const auto w0 = MonotonicClock::now();
            for (std::size_t i = 0; i < kRuns; ++i) {
                const auto t0 = MonotonicClock::now();
                auto id = rt.gpu_memory().create_buffer(bd);
                const auto t1 = MonotonicClock::now();
                lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
                do_not_optimize(id->value());
                (void)rt.gpu_memory().retire_resource(*id, {});
                (void)rt.retirement().poll();
            }
            const auto w1 = MonotonicClock::now();
            print_dist("s14/2_CreatePlacedResource (" + tag + ")", std::move(lat), kRuns, elapsed_between(w0, w1).nanoseconds, "pre-resident heap, no init");
        }

        // (3) CreateCommittedResource (implicit heap + OS MakeResident)
        {
            std::vector<double> lat;
            lat.reserve(200);
            GpuBufferDesc bd{};
            bd.size = ByteSize{sz};
            bd.domain = GpuHeapDomain::DefaultDeviceLocal;
            bd.use_placed_suballocation = false;
            const auto w0 = MonotonicClock::now();
            for (std::size_t i = 0; i < 200; ++i) {
                const auto t0 = MonotonicClock::now();
                auto id = rt.gpu_memory().create_buffer(bd);
                const auto t1 = MonotonicClock::now();
                lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
                do_not_optimize(id->value());
                (void)rt.gpu_memory().retire_resource(*id, {});
                (void)rt.retirement().poll();
            }
            const auto w1 = MonotonicClock::now();
            print_dist("s14/3_CreateCommittedResource (" + tag + ")", std::move(lat), 200, elapsed_between(w0, w1).nanoseconds, "implicit heap + MakeResident");
        }

        // (4) Placed resource creation + Copy-queue upload data initialization
        {
            std::vector<std::byte> init_data(static_cast<std::size_t>(sz), std::byte{0x5A});
            std::vector<double> lat;
            lat.reserve(100);
            GpuBufferDesc bd{};
            bd.size = ByteSize{sz};
            bd.domain = GpuHeapDomain::DefaultDeviceLocal;
            bd.use_placed_suballocation = true;
            const auto w0 = MonotonicClock::now();
            for (std::size_t i = 0; i < 100; ++i) {
                const auto t0 = MonotonicClock::now();
                auto id = rt.gpu_memory().create_buffer(bd);
                auto sl = rt.gpu_memory().allocate_upload_slice(sz, 256);
                std::memcpy(sl->mapped_cpu_ptr, init_data.data(), static_cast<std::size_t>(sz));
                auto lease = rt.command_pool().acquire_context(GpuQueueType::Copy, false);
                lease->recorder().copy_buffer_region(
                    rt.gpu_memory().native_resource(*id), 0, sl->upload_resource, sl->offset, sz);
                auto tk = rt.command_pool().submit_and_recycle(std::move(*lease), rt.copy_queue());
                const FenceDependency dep{rt.copy_queue().domain_id(), tk->epoch};
                rt.gpu_memory().seal_upload_slice(sl->slice_token, std::span<const FenceDependency>{&dep, 1});
                (void)rt.copy_queue().wait_for_epoch_cpu(tk->epoch);
                const auto t1 = MonotonicClock::now();
                lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
                (void)rt.gpu_memory().retire_resource(*id, {});
                (void)rt.poll_and_reclaim();
            }
            const auto w1 = MonotonicClock::now();
            print_dist("s14/4_placed_create+upload_init (" + tag + ")", std::move(lat), 100, elapsed_between(w0, w1).nanoseconds, "create + memcpy + Copy DMA");
        }

        // (5) Explicit Evict + MakeResident OS residency cycle
        {
            GpuBufferDesc bd{};
            bd.size = ByteSize{sz};
            bd.domain = GpuHeapDomain::DefaultDeviceLocal;
            bd.use_placed_suballocation = false;
            auto id = rt.gpu_memory().create_buffer(bd);
            std::vector<double> lat;
            lat.reserve(200);
            const auto w0 = MonotonicClock::now();
            for (std::size_t i = 0; i < 200; ++i) {
                const auto t0 = MonotonicClock::now();
                (void)rt.gpu_memory().evict_resource(*id);
                (void)rt.gpu_memory().make_resource_resident(*id);
                const auto t1 = MonotonicClock::now();
                lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
            }
            const auto w1 = MonotonicClock::now();
            (void)rt.gpu_memory().retire_resource(*id, {});
            (void)rt.poll_and_reclaim();
            print_dist("s14/5_Evict+MakeResident (" + tag + ")", std::move(lat), 200, elapsed_between(w0, w1).nanoseconds, "WDDM residency syscall pair");
        }

        // (6) Deferred RetirementManager reclamation (retire_resource + poll)
        {
            std::vector<GpuResourceId> ids;
            ids.reserve(kRuns);
            GpuBufferDesc bd{};
            bd.size = ByteSize{sz};
            bd.domain = GpuHeapDomain::DefaultDeviceLocal;
            bd.use_placed_suballocation = true;
            std::vector<double> lat;
            lat.reserve(kRuns);
            const auto w0 = MonotonicClock::now();
            for (std::size_t i = 0; i < kRuns; ++i) {
                auto id = rt.gpu_memory().create_buffer(bd);
                const auto t0 = MonotonicClock::now();
                (void)rt.gpu_memory().retire_resource(*id, {});
                (void)rt.retirement().poll();
                const auto t1 = MonotonicClock::now();
                lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
            }
            const auto w1 = MonotonicClock::now();
            print_dist("s14/6_deferred_retire+poll (" + tag + ")", std::move(lat), kRuns, elapsed_between(w0, w1).nanoseconds, "RetirementManager reclaim");
        }
    }
}

// =============================================================================
// 3. PipelineCache Cold Compile vs Warm Hit (1T & 4T) vs Disk Blob Reload
// =============================================================================

void bench_pipeline_cache(GraphicsRuntime& rt) {
    print_section("3. PipelineCache: Cold Compile vs Warm Lookup (1T & 4T) vs Disk Reload");

    auto cache = *PipelineCache::create(rt.device(), rt.retirement(), 2);
    RootSignatureDesc rsd{};
    rsd.allow_input_assembler = true;
    rsd.params = {
        {RootParamKind::Cbv, 0, 0, 1, ShaderVisibility::All},
        {RootParamKind::Constants32Bit, 1, 0, 4, ShaderVisibility::All},
        {RootParamKind::DescriptorTableSrv, 0, 0, 2, ShaderVisibility::All},
    };
    rsd.static_samplers = {{0, 0, true, true, 4, false, ShaderVisibility::Pixel}};
    const auto rs = *cache->create_root_signature(rsd);

    auto make_pso_desc = [&](bool blend, std::uint32_t cull, bool wire) {
        GraphicsPipelineDesc d{};
        d.root_signature = rs;
        d.vs_dxil = std::span<const std::byte>{
            reinterpret_cast<const std::byte*>(kSceneMeshVsDxil),
            sizeof(kSceneMeshVsDxil)};
        d.ps_dxil = std::span<const std::byte>{
            reinterpret_cast<const std::byte*>(kSceneMeshPsDxil),
            sizeof(kSceneMeshPsDxil)};
        d.input_layout = {
            {"POSITION", 0, 6, 0, 0, false, 0},
            {"NORMAL", 0, 6, 0, 12, false, 0},
            {"TEXCOORD", 0, 16, 0, 24, false, 0},
        };
        d.rtv_formats[0] = 28u;
        d.dsv_format = 40u;
        d.depth_enable = true;
        d.blend_enable = blend;
        d.cull_mode = cull;
        d.wireframe = wire;
        return d;
    };

    // Cold compiles across distinct permutations
    {
        std::vector<double> lat;
        const auto w0 = MonotonicClock::now();
        for (int b = 0; b < 2; ++b) {
            for (std::uint32_t c = 1; c <= 3; ++c) {
                for (int w = 0; w < 2; ++w) {
                    const auto d = make_pso_desc(b != 0, c, w != 0);
                    const auto t0 = MonotonicClock::now();
                    auto h = cache->get_or_create_graphics(d);
                    const auto t1 = MonotonicClock::now();
                    if (!h) {
                        std::abort();
                    }
                    lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
                    do_not_optimize(h->value());
                }
            }
        }
        const auto w1 = MonotonicClock::now();
        print_dist("pso/cold_compile (12 permutations)", std::move(lat), 12, elapsed_between(w0, w1).nanoseconds, "D3D12 CreateGraphicsPipelineState");
    }

    // Warm 1T cache hit (10,000 samples)
    const auto hot_desc = make_pso_desc(false, 3u, false);
    {
        constexpr std::size_t kSamples = 10000;
        std::vector<double> lat;
        lat.reserve(kSamples);
        const auto w0 = MonotonicClock::now();
        for (std::size_t i = 0; i < kSamples; ++i) {
            const auto t0 = MonotonicClock::now();
            auto h = cache->get_or_create_graphics(hot_desc);
            const auto t1 = MonotonicClock::now();
            lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
            do_not_optimize(h->value());
        }
        const auto w1 = MonotonicClock::now();
        print_dist("pso/warm_cache_hit (1T)", std::move(lat), kSamples, elapsed_between(w0, w1).nanoseconds, "128-bit key + shared lock");
    }

    // Warm 4T concurrent cache hits (10,000 samples)
    {
        constexpr std::size_t kThreads = 4;
        constexpr std::size_t kPerT = 2500;
        std::array<std::vector<double>, kThreads> t_lat;
        std::barrier sync(kThreads);
        const auto w0 = MonotonicClock::now();
        std::vector<std::thread> workers;
        for (std::size_t t = 0; t < kThreads; ++t) {
            t_lat[t].reserve(kPerT);
            workers.emplace_back([&, t]() {
                sync.arrive_and_wait();
                for (std::size_t i = 0; i < kPerT; ++i) {
                    const auto t0 = MonotonicClock::now();
                    auto h = cache->get_or_create_graphics(hot_desc);
                    const auto t1 = MonotonicClock::now();
                    t_lat[t].push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
                    do_not_optimize(h->value());
                }
            });
        }
        for (auto& th : workers) {
            th.join();
        }
        const auto w1 = MonotonicClock::now();
        std::vector<double> all;
        all.reserve(kThreads * kPerT);
        for (const auto& v : t_lat) {
            all.insert(all.end(), v.begin(), v.end());
        }
        print_dist("pso/warm_cache_hit (4T concurrent)", std::move(all), kThreads * kPerT, elapsed_between(w0, w1).nanoseconds, "ContentionSharedMutex");
    }

    // Disk blob serialize + reload into fresh PipelineCache
    {
        const auto blob = *cache->save_cache_blob();
        auto cache2 = *PipelineCache::create(rt.device(), rt.retirement(), 1);
        const auto rs2 = *cache2->create_root_signature(rsd);
        const auto t0 = MonotonicClock::now();
        auto load_st = cache2->load_cache_blob(blob);
        auto d2 = make_pso_desc(false, 3u, false);
        d2.root_signature = rs2;
        auto h2 = cache2->get_or_create_graphics(d2);
        const auto t1 = MonotonicClock::now();
        if (!load_st || !h2) {
            std::abort();
        }
        std::vector<double> single{static_cast<double>(elapsed_between(t0, t1).nanoseconds)};
        std::ostringstream oss;
        oss << "blob=" << (blob.size() / 1024ULL) << "KiB lib=" << (cache2->metrics().using_pipeline_library ? "yes" : "no");
        print_dist("pso/disk_blob_load+warm_create", std::move(single), 1, elapsed_between(t0, t1).nanoseconds, oss.str());
        cache2->shutdown();
    }

    cache->shutdown();
}

// =============================================================================
// 4. 10,000-Sample Investigation of M5 4T Command Recording P99.9 Variance
// =============================================================================

void bench_m5_4t_p999_investigation(GraphicsRuntime& rt) {
    print_section("4. M5 4T Recording P99.9 Variance Investigation (10,000 samples, 256 cmds)");

    auto pso_cache = *PipelineCache::create(rt.device(), rt.retirement(), 1);
    RootSignatureDesc rsd{};
    rsd.allow_input_assembler = false;
    rsd.params = {{RootParamKind::Constants32Bit, 0, 0, 4, ShaderVisibility::All}};
    const auto rs = *pso_cache->create_root_signature(rsd);
    ComputePipelineDesc cpd{};
    cpd.root_signature = rs;
    cpd.cs_dxil = std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(kSceneCullIndirectCsDxil),
        sizeof(kSceneCullIndirectCsDxil)};
    const auto pso = *pso_cache->get_or_create_compute(cpd);
    auto* raw_rs = pso_cache->native_root_signature(rs);
    auto* raw_pso = pso_cache->native_pipeline(pso);

    auto run_4t = [&](std::string_view label, bool cold_pool, bool pin_same_ccd, bool reuse_thread_local_lease) {
        constexpr std::size_t kThreads = 4;
        constexpr std::size_t kPerT = 2500;
        std::array<std::vector<double>, kThreads> t_lat;
        std::barrier sync(kThreads);

        auto fresh_pool = *CommandContextPool::create(rt.device(), rt.timelines(), false, false);
        if (!cold_pool) {
            std::vector<CommandContextLease> warm;
            for (std::size_t i = 0; i < kThreads; ++i) {
                warm.push_back(*fresh_pool->acquire_context(GpuQueueType::Direct, false));
            }
        } else {
            // Mirror M5 state: only 1 allocator warmed from prior 1T run -> threads 1..3 hit cold CreateCommandAllocator!
            auto one = *fresh_pool->acquire_context(GpuQueueType::Direct, false);
        }

        const auto w0 = MonotonicClock::now();
        std::vector<std::thread> threads;
        for (std::size_t t = 0; t < kThreads; ++t) {
            t_lat[t].reserve(kPerT);
            threads.emplace_back([&, t]() {
                if (pin_same_ccd) {
                    const DWORD_PTR mask = DWORD_PTR{1} << (t * 2u);
                    (void)SetThreadAffinityMask(GetCurrentThread(), mask);
                }
                sync.arrive_and_wait();

                if (reuse_thread_local_lease) {
                    ComPtr<ID3D12CommandAllocator> alloc;
                    ComPtr<ID3D12GraphicsCommandList> cl;
                    rt.device().native_device()->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
                    rt.device().native_device()->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl));
                    cl->Close();
                    for (std::size_t i = 0; i < kPerT; ++i) {
                        const auto t0 = MonotonicClock::now();
                        alloc->Reset();
                        cl->Reset(alloc.Get(), raw_pso);
                        cl->SetComputeRootSignature(raw_rs);
                        const std::uint32_t c[4] = {static_cast<std::uint32_t>(i), 1, 2, 3};
                        for (int k = 0; k < 256; ++k) {
                            cl->SetComputeRoot32BitConstants(0, 4, c, 0);
                            if ((k & 7) == 7) {
                                cl->Dispatch(1, 1, 1);
                            }
                        }
                        cl->Close();
                        const auto t1 = MonotonicClock::now();
                        t_lat[t].push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
                    }
                } else {
                    for (std::size_t i = 0; i < kPerT; ++i) {
                        const auto t0 = MonotonicClock::now();
                        auto lease = fresh_pool->acquire_context(GpuQueueType::Direct, false);
                        auto& rec = lease->recorder();
                        rec.set_compute_pipeline(raw_rs, raw_pso);
                        const std::uint32_t c[4] = {static_cast<std::uint32_t>(i), 1, 2, 3};
                        for (int k = 0; k < 256; ++k) {
                            rec.set_compute_root_32bit_constants(0, 4, c, 0);
                            if ((k & 7) == 7) {
                                rec.dispatch(1, 1, 1);
                            }
                        }
                        (void)rec.close();
                        const auto t1 = MonotonicClock::now();
                        t_lat[t].push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
                    }
                }
            });
        }
        for (auto& th : threads) {
            th.join();
        }
        const auto w1 = MonotonicClock::now();

        std::vector<double> all;
        all.reserve(kThreads * kPerT);
        for (const auto& v : t_lat) {
            all.insert(all.end(), v.begin(), v.end());
        }
        std::ostringstream oss;
        const auto pm = fresh_pool->metrics(GpuQueueType::Direct);
        const double max_ns = *std::max_element(all.begin(), all.end());
        oss << "max=" << std::fixed << std::setprecision(0) << max_ns << "ns cont=" << pm.contention.contentions << "/" << pm.contention.acquisitions;
        print_dist(label, std::move(all), kThreads * kPerT, elapsed_between(w0, w1).nanoseconds, oss.str());
        fresh_pool->shutdown();
    };

    run_4t("4T_rec/cold_pool_unpinned (M5 exact)", true, false, false);
    run_4t("4T_rec/prewarmed_pool_unpinned", false, false, false);
    run_4t("4T_rec/prewarmed_pool_CCD0_pinned", false, true, false);
    run_4t("4T_rec/thread_local_CCD0_pinned", false, true, true);

    pso_cache->shutdown();
}

// =============================================================================
// 5. FrameTelemetry Overhead (ON+ETW vs ON No-ETW vs OFF) & AssetStreamer Churn
// =============================================================================

void bench_telemetry_and_streaming(GraphicsRuntime& rt) {
    print_section("5. FrameTelemetry Overhead (10,000 samples) & 10-State AssetStreamer");

    constexpr std::size_t kTelSamples = 10000;
    FrameTelemetrySample sample{};
    sample.render_width = 1920;
    sample.render_height = 1080;
    sample.draw_calls = 64;
    sample.indirect_draw_calls = 128;

    auto bench_tel = [&](std::string_view label, bool enabled, bool etw) {
        constexpr std::size_t kBatch = 16;
        FrameTelemetryConfig cfg{};
        cfg.ring_capacity = 2048;
        cfg.enabled = enabled;
        cfg.enable_etw_tracelogging = etw;
        FrameTelemetryCollector col(cfg);
        std::vector<double> lat;
        lat.reserve(kTelSamples);
        const auto w0 = MonotonicClock::now();
        for (std::size_t i = 0; i < kTelSamples; ++i) {
            const auto t0 = MonotonicClock::now();
            for (std::size_t b = 0; b < kBatch; ++b) {
                sample.frame_index = i * kBatch + b;
                col.emit_cpu_marker_begin("BenchFrame");
                col.record_frame(sample);
                col.emit_cpu_marker_end();
            }
            const auto t1 = MonotonicClock::now();
            lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds) / static_cast<double>(kBatch));
        }
        const auto w1 = MonotonicClock::now();
        do_not_optimize(col.total_recorded_frames());
        print_dist(label, std::move(lat), kTelSamples * kBatch, elapsed_between(w0, w1).nanoseconds, "per-frame (batch=16)");
    };

    bench_tel("telemetry/disabled (atomic fast-path)", false, false);
    bench_tel("telemetry/enabled_ring_only (no ETW)", true, false);
    bench_tel("telemetry/enabled_ring+ETW_TraceLogging", true, true);

    // 10-state AssetStreamer stream -> publish -> evict -> reclaim cycle (100 cycles, 256x256 9-mip)
    {
        auto streamer = *AssetStreamer::create(
            rt.device(), rt.gpu_memory(), rt.descriptors(), rt.copy_queue(), rt.direct_queue(),
            rt.command_pool(), rt.retirement(), nullptr, nullptr, nullptr,
            AssetStreamerConfig{8ULL * 1024ULL * 1024ULL, 8, 4, 64});
        const auto mip_bytes = generate_procedural_mip_chain(256, 256, 9, 1);

        constexpr std::size_t kCycles = 100;
        std::vector<double> lat;
        lat.reserve(kCycles);
        const auto w0 = MonotonicClock::now();
        for (std::size_t i = 0; i < kCycles; ++i) {
            const auto t0 = MonotonicClock::now();
            StreamTextureDesc td{};
            td.width = 256;
            td.height = 256;
            td.dxgi_format = 28;
            td.mip_levels = 9;
            td.inline_payload = mip_bytes;
            auto id = *streamer->request_texture_stream(std::move(td));
            // Verify fallback before publish!
            if (streamer->get_descriptor_or_fallback(id).gpu_handle_ptr !=
                streamer->fallback_gpu_descriptor().gpu_handle_ptr) {
                std::abort();
            }
            while (streamer->query_status(id)->state != StreamAssetState::DescriptorPublished) {
                (void)streamer->pump();
                (void)rt.copy_queue().wait_for_idle_cpu();
            }
            (void)streamer->evict_asset(id, {});
            (void)rt.poll_and_reclaim();
            const auto t1 = MonotonicClock::now();
            lat.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
        }
        const auto w1 = MonotonicClock::now();
        const auto sm = streamer->metrics();
        std::ostringstream oss;
        oss << "pub=" << sm.total_published << " recl=" << sm.total_reclaimed
            << " peak_stg=" << (sm.peak_staging_bytes / 1024ULL) << "KiB";
        print_dist("stream/256x256_9mip_full_10state_cycle", std::move(lat), kCycles, elapsed_between(w0, w1).nanoseconds, oss.str());
        (void)streamer->shutdown();
    }
}

}  // namespace

int main() {
    const auto& cpu = cpu_features();
    const auto& pcaps = platform_capabilities();
    const auto mem0 = query_proc_mem();

    GraphicsRuntimeConfig cfg{};
    cfg.device.enable_debug_layer = false;
    cfg.device.enable_gpu_based_validation = false;
    cfg.device.enable_dred = false;
    cfg.memory.default_placed_heap_size_bytes = 64ULL * 1024ULL * 1024ULL;
    cfg.memory.upload_ring_capacity_bytes = 64ULL * 1024ULL * 1024ULL;

    auto rt_res = GraphicsRuntime::create(cfg);
    if (!rt_res) {
        std::cerr << "GraphicsRuntime::create failed: " << rt_res.error().message << '\n';
        return 1;
    }
    auto& rt = **rt_res;
    const auto& ac = rt.device().capabilities();
    const auto dxgi0 = rt.device().query_dxgi_memory_budget();

    std::cout << "=== Project Zero — Milestone 6 Graphics Execution, Presentation & Pacing Benchmarks (Release, DebugLayer=OFF) ===\n";
    std::cout << "CPU               : " << cpu.vendor << " | " << cpu.brand << " ("
              << pcaps.physical_core_count << "C/" << pcaps.logical_processor_count << "T)\n";
    std::cout << "OS                : Windows " << pcaps.windows_major << '.' << pcaps.windows_minor
              << " (Build " << pcaps.windows_build << "), QPC=" << MonotonicClock::frequency_hz() << " Hz\n";
    std::cout << "GPU Adapter       : " << ac.adapter_name << " (Vendor=0x" << std::hex << ac.vendor_id
              << " Device=0x" << ac.device_id << std::dec
              << ", VRAM=" << (ac.dedicated_vram_bytes / (1024ULL * 1024ULL * 1024ULL)) << " GiB"
              << ", Software=" << (ac.is_software_adapter ? "yes" : "no") << ")\n";
    std::cout << "D3D12 Features    : FL=0x" << std::hex << ac.max_feature_level
              << " SM=0x" << ac.max_shader_model << std::dec
              << " GPU_UPLOAD=" << (ac.gpu_upload_heap_supported ? "yes" : "no")
              << " ReBAR_L1=" << (ac.rebar_custom_l1_cpu_visible ? "yes" : "no")
              << " EnhancedBarriers=" << (ac.enhanced_barriers_supported ? "yes" : "no") << '\n';
    if (dxgi0) {
        std::cout << "DXGI Local Budget : Budget=" << (dxgi0->local_budget_bytes / (1024ULL * 1024ULL))
                  << " MiB, Usage=" << (dxgi0->local_current_usage_bytes / (1024ULL * 1024ULL)) << " MiB\n";
    }
    std::cout << "Initial Proc Mem  : WorkingSet=" << mem0.ws_mib << " MiB, PrivateCommit=" << mem0.commit_mib << " MiB\n";

    bench_720p_to_4k_scene(rt);
    bench_section14_allocation_breakdown(rt);
    bench_pipeline_cache(rt);
    bench_m5_4t_p999_investigation(rt);
    bench_telemetry_and_streaming(rt);

    (void)rt.shutdown();
    const auto mem1 = query_proc_mem();
    std::cout << "\nFinal Proc Mem    : WorkingSet=" << mem1.ws_mib << " MiB, PrivateCommit=" << mem1.commit_mib << " MiB\n";
    std::cout << "DCE Checksum      : 0x" << std::hex << g_dce_sink << std::dec << '\n';
    return 0;
}
