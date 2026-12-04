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

#include "m7_async_particle_sim_cs.hpp"
#include "m7_heavy_scene_ps.hpp"
#include "m7_heavy_scene_vs.hpp"

#include <pz/core/cpu_features.hpp>
#include <pz/core/platform_caps.hpp>
#include <pz/core/time.hpp>
#include <pz/core/types.hpp>
#include <pz/graphics/asset_streamer.hpp>
#include <pz/graphics/command_submission.hpp>
#include <pz/graphics/d3d12_device.hpp>
#include <pz/graphics/descriptors.hpp>
#include <pz/graphics/frame_telemetry.hpp>
#include <pz/graphics/gpu_memory.hpp>
#include <pz/graphics/gpu_queues.hpp>
#include <pz/graphics/gpu_residency.hpp>
#include <pz/graphics/graphics_runtime.hpp>
#include <pz/graphics/graphics_types.hpp>
#include <pz/graphics/guest_command_stream.hpp>
#include <pz/graphics/pipeline_cache.hpp>
#include <pz/memory/memory_budget.hpp>
#include <pz/services/audio_service.hpp>
#include <pz/services/input_service.hpp>

#include <algorithm>
#include <array>
#include <atomic>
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

using pz::core::ByteSize;
using pz::core::MonotonicClock;
using pz::core::cpu_features;
using pz::core::elapsed_between;
using pz::core::platform_capabilities;
using namespace pz::graphics;
using pz::memory::FenceDependency;
using pz::memory::MemoryBudgetConfig;
using pz::memory::MemoryBudgetTracker;
using namespace pz::services;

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
    if (K32GetProcessMemoryInfo(
            GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
            sizeof(pmc))) {
        return ProcMem{
            pmc.WorkingSetSize / (1024ULL * 1024ULL),
            pmc.PrivateUsage / (1024ULL * 1024ULL),
        };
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

struct DistStats {
    std::size_t count{0};
    double mean{0.0};
    double p50{0.0};
    double p95{0.0};
    double p99{0.0};
    double p999{0.0};
    double max_val{0.0};
    double slowest_1pct_mean{0.0};
    double slowest_01pct_mean{0.0};
};

DistStats compute_dist(std::vector<double> samples) {
    DistStats st{};
    if (samples.empty()) {
        return st;
    }
    std::sort(samples.begin(), samples.end());
    st.count = samples.size();
    const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
    st.mean = sum / static_cast<double>(st.count);
    st.p50 = percentile_sorted(samples, 0.50);
    st.p95 = percentile_sorted(samples, 0.95);
    st.p99 = percentile_sorted(samples, 0.99);
    st.p999 = percentile_sorted(samples, 0.999);
    st.max_val = samples.back();

    const std::size_t n1 = (std::max)(std::size_t{1}, (st.count + 99u) / 100u);
    double s1 = 0.0;
    for (std::size_t i = st.count - n1; i < st.count; ++i) {
        s1 += samples[i];
    }
    st.slowest_1pct_mean = s1 / static_cast<double>(n1);

    const std::size_t n01 = (std::max)(std::size_t{1}, (st.count + 999u) / 1000u);
    double s01 = 0.0;
    for (std::size_t i = st.count - n01; i < st.count; ++i) {
        s01 += samples[i];
    }
    st.slowest_01pct_mean = s01 / static_cast<double>(n01);
    return st;
}

void print_section(std::string_view title) {
    std::cout << "\n========================================================================================================\n";
    std::cout << "  " << title << "\n";
    std::cout << "========================================================================================================\n";
}

void print_us_row(
    std::string_view label,
    const DistStats& st,
    std::string_view extra = {}) {
    std::cout << std::left << std::setw(42) << label
              << std::right << std::setw(6) << st.count
              << std::fixed << std::setprecision(1)
              << "  P50=" << std::setw(8) << (st.p50 / 1e3) << "us"
              << "  P95=" << std::setw(8) << (st.p95 / 1e3) << "us"
              << "  P99=" << std::setw(8) << (st.p99 / 1e3) << "us"
              << "  P99.9=" << std::setw(8) << (st.p999 / 1e3) << "us"
              << "  Max=" << std::setw(8) << (st.max_val / 1e3) << "us";
    if (!extra.empty()) {
        std::cout << "  | " << extra;
    }
    std::cout << '\n';
}

// =============================================================================
// Shader Data Contracts Matching shaders/m7_async_particle_sim_cs.hlsl and
// shaders/m7_heavy_scene_vs_ps.hlsl
// =============================================================================

struct alignas(16) HeavyVertex {
    float pos[3];
    float normal[3];
    float uv[2];
};

struct alignas(16) SimConstants {
    std::uint32_t object_count{0};
    float time_sec{0.0f};
    float delta_time{0.01667f};
    float orbit_scale{1.0f};
    float camera_pos_and_spread[4]{0.0f, 8.0f, -22.0f, 1.5f};
};

struct alignas(16) ParticleSeed {
    float orbit_and_scale[4];  // baseAngle, baseHeight, orbitSpeed, scale
    float color_tint[4];       // rgb, phase
};

struct alignas(16) SimulatedInstance {
    float world[16];
    float color_tint[4];
};
static_assert(sizeof(SimulatedInstance) == 80);

struct alignas(16) HeavyFrameConstants {
    float view_proj[16];
    float light_dir_ambient[4];
    float camera_pos_time[4];
    float fog_color_density[4];
};

struct HeavyDrawConstants {
    std::uint32_t base_instance_index{0};
    std::uint32_t material_flags{1u};
    float uv_scale{1.0f};
    float roughness{0.35f};
};
static_assert(sizeof(HeavyDrawConstants) == 16);

void build_cube_mesh(std::vector<HeavyVertex>& verts, std::vector<std::uint32_t>& indices) {
    verts.clear();
    indices.clear();
    struct Face {
        float n[3];
        float p[4][3];
    };
    const Face faces[6] = {
        {{0, 0, 1}, {{-0.5f, -0.5f, 0.5f}, {0.5f, -0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f}}},
        {{0, 0, -1}, {{0.5f, -0.5f, -0.5f}, {-0.5f, -0.5f, -0.5f}, {-0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}}},
        {{1, 0, 0}, {{0.5f, -0.5f, 0.5f}, {0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}}},
        {{-1, 0, 0}, {{-0.5f, -0.5f, -0.5f}, {-0.5f, -0.5f, 0.5f}, {-0.5f, 0.5f, 0.5f}, {-0.5f, 0.5f, -0.5f}}},
        {{0, 1, 0}, {{-0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, -0.5f}, {-0.5f, 0.5f, -0.5f}}},
        {{0, -1, 0}, {{-0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, -0.5f}, {0.5f, -0.5f, 0.5f}, {-0.5f, -0.5f, 0.5f}}},
    };
    const float uvs[4][2] = {{0.0f, 1.0f}, {1.0f, 1.0f}, {1.0f, 0.0f}, {0.0f, 0.0f}};
    for (std::uint32_t f = 0; f < 6u; ++f) {
        const auto base = static_cast<std::uint32_t>(verts.size());
        for (int c = 0; c < 4; ++c) {
            HeavyVertex v{};
            std::memcpy(v.pos, faces[f].p[c], sizeof(v.pos));
            std::memcpy(v.normal, faces[f].n, sizeof(v.normal));
            std::memcpy(v.uv, uvs[c], sizeof(v.uv));
            verts.push_back(v);
        }
        indices.push_back(base + 0u);
        indices.push_back(base + 1u);
        indices.push_back(base + 2u);
        indices.push_back(base + 0u);
        indices.push_back(base + 2u);
        indices.push_back(base + 3u);
    }
}

void build_camera_view_proj(float out_vp[16], float aspect, float angle, float radius, float cam_y) noexcept {
    const float cam_x = std::cos(angle) * radius;
    const float cam_z = std::sin(angle) * radius;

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

    float V[16] = {
        r[0], r[1], r[2], -dot3(r, eye),
        u[0], u[1], u[2], -dot3(u, eye),
        f[0], f[1], f[2], -dot3(f, eye),
        0.0f, 0.0f, 0.0f, 1.0f};

    const float fov_y = 1.04719755f;  // 60 deg
    const float y_scale = 1.0f / std::tan(fov_y * 0.5f);
    const float x_scale = y_scale / (std::max)(aspect, 0.1f);
    const float zn = 0.25f;
    const float zf = 220.0f;
    float P[16] = {
        x_scale, 0.0f, 0.0f, 0.0f,
        0.0f, y_scale, 0.0f, 0.0f,
        0.0f, 0.0f, zf / (zf - zn), -zn * zf / (zf - zn),
        0.0f, 0.0f, 1.0f, 0.0f};

    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 4; ++col) {
            float acc = 0.0f;
            for (int k = 0; k < 4; ++k) {
                acc += P[row * 4 + k] * V[k * 4 + col];
            }
            out_vp[row * 4 + col] = acc;
        }
    }
}

std::vector<std::byte> build_procedural_mip_texture(std::uint32_t base_dim, std::uint16_t mips, std::uint32_t seed) {
    std::vector<std::byte> out;
    std::uint32_t w = base_dim;
    std::uint32_t h = base_dim;
    for (std::uint16_t m = 0; m < mips; ++m) {
        const std::size_t off = out.size();
        out.resize(off + static_cast<std::size_t>(w) * h * 4u);
        for (std::uint32_t y = 0; y < h; ++y) {
            for (std::uint32_t x = 0; x < w; ++x) {
                const bool chk = (((x >> 3u) ^ (y >> 3u)) & 1u) != 0u;
                const std::size_t p = off + (static_cast<std::size_t>(y) * w + x) * 4u;
                out[p + 0u] = static_cast<std::byte>(chk ? ((80u + seed * 37u + m * 31u) & 0xFFu) : 42u);
                out[p + 1u] = static_cast<std::byte>(chk ? ((140u + seed * 19u) & 0xFFu) : 64u);
                out[p + 2u] = static_cast<std::byte>(chk ? 220u : ((96u + m * 40u) & 0xFFu));
                out[p + 3u] = static_cast<std::byte>(255u);
            }
        }
        w = (std::max)(1u, w >> 1u);
        h = (std::max)(1u, h >> 1u);
    }
    return out;
}

std::vector<InputElementDesc> heavy_scene_input_layout() {
    return {
        InputElementDesc{"POSITION", 0, 6u, 0, 0u, false, 0},
        InputElementDesc{"NORMAL", 0, 6u, 0, 12u, false, 0},
        InputElementDesc{"TEXCOORD", 0, 16u, 0, 24u, false, 0},
    };
}

RootSignatureDesc heavy_scene_root_sig_desc() {
    RootSignatureDesc rs{};
    rs.allow_input_assembler = true;
    rs.debug_name = "M7HeavySceneRS";
    // 0: b0 HeavyFrameConstants (root CBV)
    rs.params.push_back(RootParamDesc{RootParamKind::Cbv, 0, 0, 1, ShaderVisibility::All});
    // 1: b1 HeavyDrawConstants (4x 32-bit root constants)
    rs.params.push_back(RootParamDesc{RootParamKind::Constants32Bit, 1, 0, 4, ShaderVisibility::All});
    // 2: t0 SimulatedInstance structured buffer SRV table (1 descriptor)
    rs.params.push_back(RootParamDesc{RootParamKind::DescriptorTableSrv, 0, 0, 1, ShaderVisibility::Vertex});
    // 3: t1 Albedo texture SRV table (1 descriptor)
    rs.params.push_back(RootParamDesc{RootParamKind::DescriptorTableSrv, 1, 0, 1, ShaderVisibility::Pixel});
    // s0 linear wrap static sampler
    rs.static_samplers.push_back(StaticSamplerDesc{0, 0, true, false, 1, false, ShaderVisibility::Pixel});
    return rs;
}

RootSignatureDesc async_sim_root_sig_desc() {
    RootSignatureDesc rs{};
    rs.allow_input_assembler = false;
    rs.debug_name = "M7AsyncSimRS";
    // 0: b0 SimConstants (root CBV)
    rs.params.push_back(RootParamDesc{RootParamKind::Cbv, 0, 0, 1, ShaderVisibility::All});
    // 1: t0 ParticleSeed SRV table
    rs.params.push_back(RootParamDesc{RootParamKind::DescriptorTableSrv, 0, 0, 1, ShaderVisibility::All});
    // 2: u0 SimulatedInstance UAV table
    rs.params.push_back(RootParamDesc{RootParamKind::DescriptorTableUav, 0, 0, 1, ShaderVisibility::All});
    return rs;
}

std::span<const std::byte> as_bytes(const unsigned char* p, std::size_t n) noexcept {
    return std::span<const std::byte>(reinterpret_cast<const std::byte*>(p), n);
}

bool upload_buffer_sync(
    GraphicsRuntime& rt,
    GpuResourceId dst_id,
    const void* src_data,
    std::uint64_t byte_count,
    GpuResourceState final_state) {
    auto slice_r = rt.gpu_memory().allocate_upload_slice(byte_count, 256);
    if (!slice_r.has_value()) {
        return false;
    }
    std::memcpy(slice_r->mapped_cpu_ptr, src_data, static_cast<std::size_t>(byte_count));
    auto lease_r = rt.command_pool().acquire_context(GpuQueueType::Direct);
    if (!lease_r.has_value()) {
        return false;
    }
    auto& rec = lease_r->recorder();
    ID3D12Resource* dst_res = rt.gpu_memory().native_resource(dst_id);
    rec.transition_resource(dst_res, GpuResourceState::Common, GpuResourceState::CopyDest);
    rec.copy_buffer_region(dst_res, 0, slice_r->upload_resource, slice_r->offset, byte_count);
    rec.transition_resource(dst_res, GpuResourceState::CopyDest, final_state);
    auto ticket_r = rt.command_pool().submit_and_recycle(std::move(*lease_r), rt.direct_queue());
    if (!ticket_r.has_value()) {
        return false;
    }
    const FenceDependency dep{rt.direct_queue().domain_id(), ticket_r->epoch};
    rt.gpu_memory().seal_upload_slice(slice_r->slice_token, std::span<const FenceDependency>{&dep, 1});
    if (!rt.direct_queue().wait_for_epoch_cpu(ticket_r->epoch).has_value()) {
        return false;
    }
    (void)rt.poll_and_reclaim();
    return true;
}

std::vector<SimulatedInstance> build_initial_instances(std::uint32_t count) {
    std::vector<SimulatedInstance> out(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const float angle = static_cast<float>(i) * 0.1375f;
        const float ring = 4.5f + static_cast<float>(i & 15u) * 1.35f;
        const float px = std::cos(angle) * ring;
        const float py = -3.0f + static_cast<float>((i / 16u) % 16u) * 0.42f;
        const float pz = std::sin(angle) * ring;
        const float s = 0.28f;
        SimulatedInstance inst{};
        inst.world[0] = s;
        inst.world[3] = px;
        inst.world[5] = s;
        inst.world[7] = py;
        inst.world[10] = s;
        inst.world[11] = pz;
        inst.world[15] = 1.0f;
        inst.color_tint[0] = 0.35f + 0.60f * static_cast<float>((i * 29u) & 255u) / 255.0f;
        inst.color_tint[1] = 0.35f + 0.60f * static_cast<float>((i * 53u) & 255u) / 255.0f;
        inst.color_tint[2] = 0.35f + 0.60f * static_cast<float>((i * 97u) & 255u) / 255.0f;
        inst.color_tint[3] = 1.0f;
        out[i] = inst;
    }
    return out;
}

std::vector<ParticleSeed> build_particle_seeds(std::uint32_t count) {
    std::vector<ParticleSeed> seeds(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        ParticleSeed s{};
        s.orbit_and_scale[0] = static_cast<float>(i) * 0.1375f;
        s.orbit_and_scale[1] = -3.0f + static_cast<float>((i / 16u) % 16u) * 0.42f;
        s.orbit_and_scale[2] = 0.18f + 0.25f * static_cast<float>(i & 7u) / 7.0f;
        s.orbit_and_scale[3] = 0.26f + 0.08f * static_cast<float>(i & 3u);
        s.color_tint[0] = 0.30f + 0.65f * static_cast<float>((i * 31u) & 255u) / 255.0f;
        s.color_tint[1] = 0.30f + 0.65f * static_cast<float>((i * 67u) & 255u) / 255.0f;
        s.color_tint[2] = 0.30f + 0.65f * static_cast<float>((i * 113u) & 255u) / 255.0f;
        s.color_tint[3] = static_cast<float>(i % 256u) / 256.0f;
        seeds[i] = s;
    }
    return seeds;
}

// =============================================================================
// Benchmark A: M6-Parity Baseline Check (1080p & 1440p Synthetic Lit Scene)
// =============================================================================

bool run_benchmark_a_m6_parity() {
    print_section("A. M6-Parity Sanity Check (256 Instanced Objects, 1080p & 1440p, Direct Queue)");

    GraphicsRuntimeConfig cfg{};
    cfg.device.enable_debug_layer = false;
    cfg.device.enable_gpu_based_validation = false;
    cfg.device.allow_software_warp_fallback = false;
    cfg.memory.default_placed_heap_size_bytes = 64ULL * 1024ULL * 1024ULL;
    cfg.memory.upload_ring_capacity_bytes = 32ULL * 1024ULL * 1024ULL;

    auto rt_r = GraphicsRuntime::create(cfg);
    if (!rt_r.has_value()) {
        std::cerr << "[FAIL] Bench A GraphicsRuntime::create: " << rt_r.error().message << "\n";
        return false;
    }
    auto& rt = **rt_r;
    (void)rt.command_pool().prewarm_contexts(GpuQueueType::Direct, 8);

    auto pso_cache_r = PipelineCache::create(rt.device(), rt.retirement(), 2);
    auto ts_r = GpuTimestampProfiler::create(rt.device(), rt.direct_queue(), 128);
    if (!pso_cache_r.has_value() || !ts_r.has_value()) {
        std::cerr << "[FAIL] Bench A pipeline/timestamp init failed\n";
        return false;
    }
    auto& pso_cache = **pso_cache_r;
    auto& ts = **ts_r;

    auto rs_r = pso_cache.create_root_signature(heavy_scene_root_sig_desc());
    if (!rs_r.has_value()) {
        return false;
    }
    GraphicsPipelineDesc pso_desc{};
    pso_desc.root_signature = *rs_r;
    pso_desc.vs_dxil = as_bytes(kM7HeavySceneVsDxil, sizeof(kM7HeavySceneVsDxil));
    pso_desc.ps_dxil = as_bytes(kM7HeavyScenePsDxil, sizeof(kM7HeavyScenePsDxil));
    pso_desc.input_layout = heavy_scene_input_layout();
    pso_desc.dsv_format = 40u;
    pso_desc.depth_enable = true;
    pso_desc.depth_write = true;
    pso_desc.debug_name = "BenchA_ParityPSO";
    auto pso_r = pso_cache.get_or_create_graphics(pso_desc);
    if (!pso_r.has_value()) {
        return false;
    }

    std::vector<HeavyVertex> verts;
    std::vector<std::uint32_t> indices;
    build_cube_mesh(verts, indices);
    const auto instances = build_initial_instances(256u);

    auto vb_r = rt.gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{verts.size() * sizeof(HeavyVertex)},
        .use_placed_suballocation = true,
        .debug_name = "BenchA_VB",
    });
    auto ib_r = rt.gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{indices.size() * sizeof(std::uint32_t)},
        .use_placed_suballocation = true,
        .debug_name = "BenchA_IB",
    });
    auto inst_r = rt.gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{instances.size() * sizeof(SimulatedInstance)},
        .use_placed_suballocation = true,
        .debug_name = "BenchA_Inst",
    });
    if (!vb_r.has_value() || !ib_r.has_value() || !inst_r.has_value()) {
        return false;
    }
    if (!upload_buffer_sync(rt, *vb_r, verts.data(), verts.size() * sizeof(HeavyVertex), GpuResourceState::GenericRead) ||
        !upload_buffer_sync(rt, *ib_r, indices.data(), indices.size() * sizeof(std::uint32_t), GpuResourceState::GenericRead) ||
        !upload_buffer_sync(rt, *inst_r, instances.data(), instances.size() * sizeof(SimulatedInstance), GpuResourceState::GenericRead)) {
        return false;
    }

    auto inst_cpu_r = rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
    auto inst_gpu_r = rt.descriptors().allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, 1);
    if (!inst_cpu_r.has_value() || !inst_gpu_r.has_value()) {
        return false;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_d{};
    srv_d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv_d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_d.Format = DXGI_FORMAT_UNKNOWN;
    srv_d.Buffer.FirstElement = 0;
    srv_d.Buffer.NumElements = 256u;
    srv_d.Buffer.StructureByteStride = sizeof(SimulatedInstance);
    (void)rt.descriptors().create_buffer_srv(*inst_cpu_r, rt.gpu_memory().native_resource(*inst_r), srv_d);
    (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, *inst_gpu_r, 0, *inst_cpu_r);

    const auto vb_info = *rt.gpu_memory().query_resource(*vb_r);
    const auto ib_info = *rt.gpu_memory().query_resource(*ib_r);
    D3D12_VERTEX_BUFFER_VIEW vbv{vb_info.gpu_va, static_cast<UINT>(verts.size() * sizeof(HeavyVertex)), sizeof(HeavyVertex)};
    D3D12_INDEX_BUFFER_VIEW ibv{ib_info.gpu_va, static_cast<UINT>(indices.size() * sizeof(std::uint32_t)), DXGI_FORMAT_R32_UINT};

    struct ResCase {
        const char* name;
        std::uint32_t w;
        std::uint32_t h;
    };
    const ResCase cases[2] = {
        {"M6-Parity 1920x1080 (256 inst, 1 draw)", 1920, 1080},
        {"M6-Parity 2560x1440 (256 inst, 1 draw)", 2560, 1440},
    };

    for (const auto& rc : cases) {
        auto rtv_tex_r = rt.gpu_memory().create_texture_2d(GpuTexture2DDesc{
            .width = rc.w,
            .height = rc.h,
            .dxgi_format = 28u,
            .allow_render_target = true,
            .debug_name = "BenchA_RTV",
        });
        auto dsv_tex_r = rt.gpu_memory().create_texture_2d(GpuTexture2DDesc{
            .width = rc.w,
            .height = rc.h,
            .dxgi_format = 40u,
            .allow_depth_stencil = true,
            .debug_name = "BenchA_DSV",
        });
        auto rtv_h_r = rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Rtv);
        auto dsv_h_r = rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Dsv);
        if (!rtv_tex_r.has_value() || !dsv_tex_r.has_value() || !rtv_h_r.has_value() || !dsv_h_r.has_value()) {
            return false;
        }
        (void)rt.descriptors().create_rtv(*rtv_h_r, rt.gpu_memory().native_resource(*rtv_tex_r));
        (void)rt.descriptors().create_dsv(*dsv_h_r, rt.gpu_memory().native_resource(*dsv_tex_r));
        const auto rtv_cpu = *rt.descriptors().resolve_cpu_handle(*rtv_h_r);
        const auto dsv_cpu = *rt.descriptors().resolve_cpu_handle(*dsv_h_r);

        // Transition RTV to RenderTarget once
        {
            auto init_l = rt.command_pool().acquire_context(GpuQueueType::Direct);
            init_l->recorder().transition_resource(
                rt.gpu_memory().native_resource(*rtv_tex_r),
                GpuResourceState::Common,
                GpuResourceState::RenderTarget);
            auto tk = rt.command_pool().submit_and_recycle(std::move(*init_l), rt.direct_queue());
            (void)rt.direct_queue().wait_for_epoch_cpu(tk->epoch);
        }

        constexpr std::uint32_t kWarmup = 16;
        constexpr std::uint32_t kMeasured = 120;
        std::vector<double> cpu_submit_ns;
        std::vector<double> gpu_direct_ns;
        std::vector<double> frame_total_ns;
        cpu_submit_ns.reserve(kMeasured);
        gpu_direct_ns.reserve(kMeasured);
        frame_total_ns.reserve(kMeasured);

        std::array<std::uint64_t, 3> ring_epochs{};
        std::array<std::uint32_t, 3> ring_ts_slot{};
        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(rc.w), static_cast<float>(rc.h), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(rc.w), static_cast<LONG>(rc.h)};
        const float clear_rgba[4] = {0.06f, 0.08f, 0.12f, 1.0f};

        for (std::uint32_t f = 0; f < kWarmup + kMeasured; ++f) {
            const auto t_frame0 = MonotonicClock::now();
            const std::uint32_t slot = f % 3u;
            if (ring_epochs[slot] != 0) {
                (void)rt.direct_queue().wait_for_epoch_cpu(ring_epochs[slot]);
                (void)rt.poll_and_reclaim();
                if (f >= kWarmup + 3u) {
                    auto g_ns = ts.read_elapsed_ns(ring_ts_slot[slot] * 2u, ring_ts_slot[slot] * 2u + 1u);
                    if (g_ns.has_value()) {
                        gpu_direct_ns.push_back(*g_ns);
                    }
                }
            }

            const auto t_cpu0 = MonotonicClock::now();
            auto cb_slice = *rt.gpu_memory().allocate_upload_slice(sizeof(HeavyFrameConstants), 256);
            HeavyFrameConstants fcb{};
            build_camera_view_proj(fcb.view_proj, static_cast<float>(rc.w) / static_cast<float>(rc.h), 0.02f * static_cast<float>(f), 20.0f, 7.0f);
            fcb.light_dir_ambient[0] = 0.45f;
            fcb.light_dir_ambient[1] = 0.80f;
            fcb.light_dir_ambient[2] = 0.35f;
            fcb.light_dir_ambient[3] = 0.25f;
            fcb.camera_pos_time[0] = std::cos(0.02f * static_cast<float>(f)) * 20.0f;
            fcb.camera_pos_time[1] = 7.0f;
            fcb.camera_pos_time[2] = std::sin(0.02f * static_cast<float>(f)) * 20.0f;
            fcb.camera_pos_time[3] = static_cast<float>(f) * 0.016f;
            fcb.fog_color_density[0] = 0.06f;
            fcb.fog_color_density[1] = 0.08f;
            fcb.fog_color_density[2] = 0.12f;
            fcb.fog_color_density[3] = 0.012f;
            std::memcpy(cb_slice.mapped_cpu_ptr, &fcb, sizeof(fcb));

            auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
            auto& rec = lease.recorder();
            const std::uint32_t ts_pair = slot;
            (void)ts.write_timestamp(rec.native_command_list(), ts_pair * 2u);
            ID3D12DescriptorHeap* heaps[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
            rec.set_descriptor_heaps(heaps);
            rec.clear_render_target(rtv_cpu, clear_rgba);
            rec.clear_depth_stencil(dsv_cpu, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0);
            rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_cpu, 1}, &dsv_cpu);
            rec.set_viewport_and_scissor(vp, scissor);
            rec.set_graphics_pipeline(pso_cache.native_root_signature(*rs_r), pso_cache.native_pipeline(*pso_r));
            rec.set_graphics_root_cbv(0, cb_slice.gpu_va);
            const HeavyDrawConstants dcb{0u, 0u, 1.0f, 0.35f};
            rec.set_graphics_root_32bit_constants(1, 4, &dcb);
            rec.set_graphics_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{inst_gpu_r->gpu_handle_ptr});
            rec.set_graphics_root_descriptor_table(3, D3D12_GPU_DESCRIPTOR_HANDLE{inst_gpu_r->gpu_handle_ptr});
            rec.set_vertex_buffers(0, std::span<const D3D12_VERTEX_BUFFER_VIEW>{&vbv, 1});
            rec.set_index_buffer(&ibv);
            rec.draw_indexed_instanced(static_cast<std::uint32_t>(indices.size()), 256u, 0, 0, 0);
            (void)ts.write_timestamp(rec.native_command_list(), ts_pair * 2u + 1u);
            (void)ts.resolve_queries(rec.native_command_list(), ts_pair * 2u, 2u);

            auto ticket = *rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue());
            const FenceDependency dep{rt.direct_queue().domain_id(), ticket.epoch};
            rt.gpu_memory().seal_upload_slice(cb_slice.slice_token, std::span<const FenceDependency>{&dep, 1});
            const auto t_cpu1 = MonotonicClock::now();

            ring_epochs[slot] = ticket.epoch;
            ring_ts_slot[slot] = ts_pair;

            if (f >= kWarmup) {
                cpu_submit_ns.push_back(static_cast<double>(elapsed_between(t_cpu0, t_cpu1).nanoseconds));
                frame_total_ns.push_back(static_cast<double>(elapsed_between(t_frame0, t_cpu1).nanoseconds));
            }
        }
        (void)rt.wait_for_gpu_idle();
        (void)rt.poll_and_reclaim();

        const auto cpu_st = compute_dist(cpu_submit_ns);
        const auto gpu_st = compute_dist(gpu_direct_ns);
        const auto frm_st = compute_dist(frame_total_ns);
        print_us_row(std::string(rc.name) + " CPU", cpu_st);
        print_us_row(std::string(rc.name) + " GPU", gpu_st);
        std::ostringstream ex;
        ex << std::fixed << std::setprecision(1) << "P50=" << (frm_st.p50 / 1e3) << "us ("
           << (frm_st.p50 > 0 ? 1e9 / frm_st.p50 : 0.0) << " synth fps, NOT retail game FPS)";
        print_us_row(std::string(rc.name) + " Frame", frm_st, ex.str());

        (void)rt.gpu_memory().retire_resource(*rtv_tex_r);
        (void)rt.gpu_memory().retire_resource(*dsv_tex_r);
        (void)rt.descriptors().free_cpu_descriptor(*rtv_h_r);
        (void)rt.descriptors().free_cpu_descriptor(*dsv_h_r);
        (void)rt.poll_and_reclaim();
    }

    (void)rt.wait_for_gpu_idle();
    pso_cache.shutdown();
    (void)rt.shutdown();
    return true;
}

// =============================================================================
// Benchmark B: High-Scale 4,096 Placed Resources / 8,192 Descriptors / 4,096 Draws
//              1T vs 4T Parallel Command Recording (Direct vs Command IR)
// =============================================================================

bool run_benchmark_b_high_scale_4096() {
    print_section("B. High-Scale Execution: 4,096 Placed Resources / 8,192 Descriptors / 4,096 Draws (1T vs 4T, Direct vs IR)");

    constexpr std::uint32_t kPlacedResources = 4096u;
    constexpr std::uint32_t kActiveDescriptors = 8192u;
    constexpr std::uint32_t kDrawsPerFrame = 4096u;
    constexpr std::uint32_t kWidth = 1920u;
    constexpr std::uint32_t kHeight = 1080u;

    GraphicsRuntimeConfig cfg{};
    cfg.device.enable_debug_layer = false;
    cfg.device.enable_gpu_based_validation = false;
    cfg.device.allow_software_warp_fallback = false;
    cfg.memory.default_placed_heap_size_bytes = 64ULL * 1024ULL * 1024ULL;
    cfg.memory.upload_ring_capacity_bytes = 64ULL * 1024ULL * 1024ULL;
    cfg.memory.max_placed_heaps = 128u;
    cfg.descriptors.cpu_cbv_srv_uav_capacity = 16384u;
    cfg.descriptors.gpu_cbv_srv_uav_persistent_capacity = 16384u;
    cfg.descriptors.gpu_cbv_srv_uav_ring_capacity = 65536u;

    auto rt_r = GraphicsRuntime::create(cfg);
    if (!rt_r.has_value()) {
        std::cerr << "[FAIL] Bench B GraphicsRuntime::create: " << rt_r.error().message << "\n";
        return false;
    }
    auto& rt = **rt_r;

    // Prewarm 16 contexts (4 threads * 4 frames in flight) so allocator creation never hits the hot path.
    if (!rt.command_pool().prewarm_contexts(GpuQueueType::Direct, 16u).has_value()) {
        std::cerr << "[FAIL] Bench B prewarm_contexts failed\n";
        return false;
    }

    auto pso_cache_r = PipelineCache::create(rt.device(), rt.retirement(), 2);
    auto ts_r = GpuTimestampProfiler::create(rt.device(), rt.direct_queue(), 128);
    if (!pso_cache_r.has_value() || !ts_r.has_value()) {
        return false;
    }
    auto& pso_cache = **pso_cache_r;
    auto& ts = **ts_r;

    // 1. Allocate 4,096 active placed GPU resources spanning multiple 64 MiB slabs (256 MiB total)
    const auto t_alloc0 = MonotonicClock::now();
    std::vector<GpuResourceId> placed_buffers;
    placed_buffers.reserve(kPlacedResources);
    for (std::uint32_t i = 0; i < kPlacedResources; ++i) {
        auto buf_r = rt.gpu_memory().create_buffer(GpuBufferDesc{
            .size = ByteSize{65536ULL},
            .domain = GpuHeapDomain::DefaultDeviceLocal,
            .allow_uav = false,
            .use_placed_suballocation = true,
        });
        if (!buf_r.has_value()) {
            std::cerr << "[FAIL] Bench B create_buffer #" << i << ": " << buf_r.error().message << "\n";
            return false;
        }
        placed_buffers.push_back(*buf_r);
    }
    const auto t_alloc1 = MonotonicClock::now();

    // 2. Allocate & populate 8,192 active shader-visible descriptors (4,096 SRVs + 4,096 CBVs)
    const auto t_desc0 = MonotonicClock::now();
    std::vector<CpuDescriptorHandle> cpu_descs;
    cpu_descs.reserve(kActiveDescriptors);
    auto bindless_table_r = rt.descriptors().allocate_persistent_gpu_range(
        DescriptorHeapKind::CbvSrvUav, kActiveDescriptors);
    if (!bindless_table_r.has_value()) {
        std::cerr << "[FAIL] Bench B allocate_persistent_gpu_range(8192): "
                  << bindless_table_r.error().message << "\n";
        return false;
    }
    for (std::uint32_t i = 0; i < kPlacedResources; ++i) {
        const auto info = *rt.gpu_memory().query_resource(placed_buffers[i]);
        auto srv_cpu = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        auto cbv_cpu = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.Buffer.FirstElement = 0;
        sd.Buffer.NumElements = 1024u;
        sd.Buffer.StructureByteStride = 64u;
        (void)rt.descriptors().create_buffer_srv(srv_cpu, info.resource, sd);
        D3D12_CONSTANT_BUFFER_VIEW_DESC cd{info.gpu_va, 256u};
        (void)rt.descriptors().create_cbv(cbv_cpu, cd);

        (void)rt.descriptors().copy_to_persistent_gpu_slot(
            DescriptorHeapKind::CbvSrvUav, *bindless_table_r, i * 2u, srv_cpu);
        (void)rt.descriptors().copy_to_persistent_gpu_slot(
            DescriptorHeapKind::CbvSrvUav, *bindless_table_r, i * 2u + 1u, cbv_cpu);
        cpu_descs.push_back(srv_cpu);
        cpu_descs.push_back(cbv_cpu);
    }
    const auto t_desc1 = MonotonicClock::now();

    const auto mem_m = rt.gpu_memory().metrics();
    const auto desc_m = rt.descriptors().metrics();
    std::cout << "Scale Setup: active_resources=" << rt.gpu_memory().active_resource_count()
              << "  placed_heaps=" << rt.gpu_memory().placed_heap_count()
              << " (" << (mem_m.persistent_heap_reserved_bytes / (1024ULL * 1024ULL)) << " MiB)"
              << "  alloc_ms=" << std::fixed << std::setprecision(2)
              << (static_cast<double>(elapsed_between(t_alloc0, t_alloc1).nanoseconds) / 1e6)
              << "  active_gpu_descs=" << desc_m.gpu_cbv_srv_uav_persistent_in_use
              << "  desc_ms=" << (static_cast<double>(elapsed_between(t_desc0, t_desc1).nanoseconds) / 1e6) << "\n";

    // 3. Setup heavy scene pipeline + 4,096 instances + RTV/DSV
    auto rs_r = pso_cache.create_root_signature(heavy_scene_root_sig_desc());
    GraphicsPipelineDesc pso_desc{};
    pso_desc.root_signature = *rs_r;
    pso_desc.vs_dxil = as_bytes(kM7HeavySceneVsDxil, sizeof(kM7HeavySceneVsDxil));
    pso_desc.ps_dxil = as_bytes(kM7HeavyScenePsDxil, sizeof(kM7HeavyScenePsDxil));
    pso_desc.input_layout = heavy_scene_input_layout();
    pso_desc.dsv_format = 40u;
    pso_desc.depth_enable = true;
    pso_desc.depth_write = true;
    pso_desc.debug_name = "BenchB_4096DrawPSO";
    auto pso_r = pso_cache.get_or_create_graphics(pso_desc);
    if (!pso_r.has_value()) {
        return false;
    }

    std::vector<HeavyVertex> verts;
    std::vector<std::uint32_t> indices;
    build_cube_mesh(verts, indices);
    const auto instances = build_initial_instances(kDrawsPerFrame);

    auto vb_r = rt.gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{verts.size() * sizeof(HeavyVertex)},
        .use_placed_suballocation = true,
    });
    auto ib_r = rt.gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{indices.size() * sizeof(std::uint32_t)},
        .use_placed_suballocation = true,
    });
    auto inst_r = rt.gpu_memory().create_buffer(GpuBufferDesc{
        .size = ByteSize{instances.size() * sizeof(SimulatedInstance)},
        .use_placed_suballocation = true,
    });
    auto rtv_tex_r = rt.gpu_memory().create_texture_2d(GpuTexture2DDesc{
        .width = kWidth,
        .height = kHeight,
        .dxgi_format = 28u,
        .allow_render_target = true,
    });
    auto dsv_tex_r = rt.gpu_memory().create_texture_2d(GpuTexture2DDesc{
        .width = kWidth,
        .height = kHeight,
        .dxgi_format = 40u,
        .allow_depth_stencil = true,
    });
    if (!vb_r.has_value() || !ib_r.has_value() || !inst_r.has_value() ||
        !rtv_tex_r.has_value() || !dsv_tex_r.has_value()) {
        return false;
    }
    if (!upload_buffer_sync(rt, *vb_r, verts.data(), verts.size() * sizeof(HeavyVertex), GpuResourceState::GenericRead) ||
        !upload_buffer_sync(rt, *ib_r, indices.data(), indices.size() * sizeof(std::uint32_t), GpuResourceState::GenericRead) ||
        !upload_buffer_sync(rt, *inst_r, instances.data(), instances.size() * sizeof(SimulatedInstance), GpuResourceState::GenericRead)) {
        return false;
    }

    auto inst_cpu = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
    auto inst_gpu = *rt.descriptors().allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, 1);
    D3D12_SHADER_RESOURCE_VIEW_DESC inst_sd{};
    inst_sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    inst_sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    inst_sd.Format = DXGI_FORMAT_UNKNOWN;
    inst_sd.Buffer.NumElements = kDrawsPerFrame;
    inst_sd.Buffer.StructureByteStride = sizeof(SimulatedInstance);
    (void)rt.descriptors().create_buffer_srv(inst_cpu, rt.gpu_memory().native_resource(*inst_r), inst_sd);
    (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, inst_gpu, 0, inst_cpu);

    auto rtv_h = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Rtv);
    auto dsv_h = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Dsv);
    (void)rt.descriptors().create_rtv(rtv_h, rt.gpu_memory().native_resource(*rtv_tex_r));
    (void)rt.descriptors().create_dsv(dsv_h, rt.gpu_memory().native_resource(*dsv_tex_r));
    const auto rtv_cpu = *rt.descriptors().resolve_cpu_handle(rtv_h);
    const auto dsv_cpu = *rt.descriptors().resolve_cpu_handle(dsv_h);

    // Transition RTV once
    {
        auto init_l = *rt.command_pool().acquire_context(GpuQueueType::Direct);
        init_l.recorder().transition_resource(
            rt.gpu_memory().native_resource(*rtv_tex_r),
            GpuResourceState::Common,
            GpuResourceState::RenderTarget);
        auto tk = *rt.command_pool().submit_and_recycle(std::move(init_l), rt.direct_queue());
        (void)rt.direct_queue().wait_for_epoch_cpu(tk.epoch);
    }

    // 4. Build & validate a 4,096-draw GuestCommandStream (8,192 packets: SetRootConstants + DrawIndexedInstanced)
    GuestCommandStreamBuilder builder;
    for (std::uint32_t d = 0; d < kDrawsPerFrame; ++d) {
        const HeavyDrawConstants dcb{
            .base_instance_index = d,
            .material_flags = 0u,
            .uv_scale = 1.0f,
            .roughness = 0.25f + 0.5f * static_cast<float>(d & 7u) / 7.0f,
        };
        std::array<std::uint32_t, 4> words{};
        std::memcpy(words.data(), &dcb, sizeof(dcb));
        builder.append_set_root_constants(false, 1u, words, 0u);
        builder.append_draw_indexed_instanced(static_cast<std::uint32_t>(indices.size()), 1u, 0u, 0, 0u);
    }
    GuestCommandValidator validator;
    const auto t_val0 = MonotonicClock::now();
    auto validated_r = validator.validate_stream(
        builder.data(), GpuQueueType::Direct, pso_cache, rt.gpu_memory(), nullptr);
    const auto t_val1 = MonotonicClock::now();
    if (!validated_r.has_value()) {
        std::cerr << "[FAIL] Bench B validate_stream: " << validated_r.error().message << "\n";
        return false;
    }
    const auto& vstream = *validated_r;
    std::cout << "Validated Guest Stream: packets=" << vstream.commands.size()
              << " (4,096 draws), validate_us=" << std::fixed << std::setprecision(1)
              << (static_cast<double>(elapsed_between(t_val0, t_val1).nanoseconds) / 1e3) << "\n\n";

    const auto vb_info = *rt.gpu_memory().query_resource(*vb_r);
    const auto ib_info = *rt.gpu_memory().query_resource(*ib_r);
    const D3D12_VERTEX_BUFFER_VIEW vbv{vb_info.gpu_va, static_cast<UINT>(verts.size() * sizeof(HeavyVertex)), sizeof(HeavyVertex)};
    const D3D12_INDEX_BUFFER_VIEW ibv{ib_info.gpu_va, static_cast<UINT>(indices.size() * sizeof(std::uint32_t)), DXGI_FORMAT_R32_UINT};
    const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight)};
    const float clear_rgba[4] = {0.05f, 0.07f, 0.11f, 1.0f};

    struct ScaleMode {
        const char* name;
        std::uint32_t threads;
        bool use_ir;
    };
    const ScaleMode modes[4] = {
        {"4,096 Draws Direct  1T", 1u, false},
        {"4,096 Draws Direct  4T", 4u, false},
        {"4,096 Draws Cmd-IR  1T", 1u, true},
        {"4,096 Draws Cmd-IR  4T", 4u, true},
    };

    double direct_1t_rec_p50 = 0.0;
    double ir_1t_rec_p50 = 0.0;

    for (const auto& mode : modes) {
        constexpr std::uint32_t kWarmup = 12;
        constexpr std::uint32_t kMeasured = 100;
        std::vector<double> rec_ns;
        std::vector<double> submit_ns;
        std::vector<double> gpu_ns;
        rec_ns.reserve(kMeasured);
        submit_ns.reserve(kMeasured);
        gpu_ns.reserve(kMeasured);

        std::vector<ParallelStreamSlice> slices(mode.threads);
        const std::size_t cmds_per_slice = vstream.commands.size() / mode.threads;
        for (std::uint32_t s = 0; s < mode.threads; ++s) {
            slices[s].begin_index = s * cmds_per_slice;
            slices[s].end_index = (s + 1u == mode.threads) ? vstream.commands.size() : (s + 1u) * cmds_per_slice;
        }

        std::array<std::uint64_t, 3> ring_epochs{};
        for (std::uint32_t f = 0; f < kWarmup + kMeasured; ++f) {
            const std::uint32_t slot = f % 3u;
            if (ring_epochs[slot] != 0) {
                (void)rt.direct_queue().wait_for_epoch_cpu(ring_epochs[slot]);
                (void)rt.poll_and_reclaim();
                if (!mode.use_ir && f >= kWarmup + 3u) {
                    auto g = ts.read_elapsed_ns(slot * 2u, slot * 2u + 1u);
                    if (g.has_value()) {
                        gpu_ns.push_back(*g);
                    }
                }
            }

            auto cb_slice = *rt.gpu_memory().allocate_upload_slice(sizeof(HeavyFrameConstants), 256);
            HeavyFrameConstants fcb{};
            build_camera_view_proj(fcb.view_proj, static_cast<float>(kWidth) / static_cast<float>(kHeight), 0.015f * static_cast<float>(f), 30.0f, 10.0f);
            fcb.light_dir_ambient[0] = 0.45f;
            fcb.light_dir_ambient[1] = 0.80f;
            fcb.light_dir_ambient[2] = 0.35f;
            fcb.light_dir_ambient[3] = 0.25f;
            fcb.camera_pos_time[0] = std::cos(0.015f * static_cast<float>(f)) * 30.0f;
            fcb.camera_pos_time[1] = 10.0f;
            fcb.camera_pos_time[2] = std::sin(0.015f * static_cast<float>(f)) * 30.0f;
            fcb.camera_pos_time[3] = static_cast<float>(f) * 0.016f;
            fcb.fog_color_density[0] = 0.05f;
            fcb.fog_color_density[1] = 0.07f;
            fcb.fog_color_density[2] = 0.11f;
            fcb.fog_color_density[3] = 0.008f;
            std::memcpy(cb_slice.mapped_cpu_ptr, &fcb, sizeof(fcb));

            const auto t_rec0 = MonotonicClock::now();
            std::vector<CommandContextLease> leases;
            leases.reserve(mode.threads);
            for (std::uint32_t s = 0; s < mode.threads; ++s) {
                auto lr = rt.command_pool().acquire_context(GpuQueueType::Direct, mode.use_ir, false);
                if (!lr.has_value()) {
                    std::cerr << "[FAIL] Bench B acquire_context failed\n";
                    return false;
                }
                leases.push_back(std::move(*lr));
            }

            if (!mode.use_ir) {
                (void)ts.write_timestamp(leases[0].native_command_list(), slot * 2u);
            }

            auto prelude = [&](ICommandRecorder& rec, std::size_t s_idx) {
                ID3D12DescriptorHeap* heaps[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
                rec.set_descriptor_heaps(heaps);
                if (s_idx == 0u) {
                    rec.clear_render_target(rtv_cpu, clear_rgba);
                    rec.clear_depth_stencil(dsv_cpu, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0);
                }
                rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_cpu, 1}, &dsv_cpu);
                rec.set_viewport_and_scissor(vp, scissor);
                rec.set_graphics_pipeline(pso_cache.native_root_signature(*rs_r), pso_cache.native_pipeline(*pso_r));
                rec.set_graphics_root_cbv(0, cb_slice.gpu_va);
                rec.set_graphics_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{inst_gpu.gpu_handle_ptr});
                rec.set_graphics_root_descriptor_table(3, D3D12_GPU_DESCRIPTOR_HANDLE{inst_gpu.gpu_handle_ptr});
                rec.set_vertex_buffers(0, std::span<const D3D12_VERTEX_BUFFER_VIEW>{&vbv, 1});
                rec.set_index_buffer(&ibv);
            };

            auto low_st = validator.lower_stream_parallel(vstream, leases, slices, prelude, nullptr);
            if (!low_st.has_value()) {
                std::cerr << "[FAIL] Bench B lower_stream_parallel: " << low_st.error().message << "\n";
                return false;
            }
            if (!mode.use_ir) {
                (void)ts.write_timestamp(leases.back().native_command_list(), slot * 2u + 1u);
                (void)ts.resolve_queries(leases.back().native_command_list(), slot * 2u, 2u);
            }
            const auto t_rec1 = MonotonicClock::now();

            auto tk_r = rt.command_pool().submit_batch_and_recycle(leases, rt.direct_queue());
            const auto t_sub1 = MonotonicClock::now();
            if (!tk_r.has_value()) {
                std::cerr << "[FAIL] Bench B submit_batch_and_recycle: " << tk_r.error().message << "\n";
                return false;
            }
            const FenceDependency dep{rt.direct_queue().domain_id(), tk_r->epoch};
            rt.gpu_memory().seal_upload_slice(cb_slice.slice_token, std::span<const FenceDependency>{&dep, 1});
            ring_epochs[slot] = tk_r->epoch;

            if (f >= kWarmup) {
                rec_ns.push_back(static_cast<double>(elapsed_between(t_rec0, t_rec1).nanoseconds));
                submit_ns.push_back(static_cast<double>(elapsed_between(t_rec1, t_sub1).nanoseconds));
            }
        }
        (void)rt.wait_for_gpu_idle();
        (void)rt.poll_and_reclaim();

        const auto rec_st = compute_dist(rec_ns);
        const auto sub_st = compute_dist(submit_ns);
        std::ostringstream extra;
        if (!mode.use_ir && mode.threads == 1u) {
            direct_1t_rec_p50 = rec_st.p50;
            extra << "baseline 1.00x";
        } else if (!mode.use_ir && mode.threads == 4u) {
            extra << "record speedup=" << std::fixed << std::setprecision(2)
                  << (rec_st.p50 > 0.0 ? direct_1t_rec_p50 / rec_st.p50 : 0.0) << "x";
        } else if (mode.use_ir && mode.threads == 1u) {
            ir_1t_rec_p50 = rec_st.p50;
            extra << "IR replay included in submit";
        } else {
            extra << "IR record speedup=" << std::fixed << std::setprecision(2)
                  << (rec_st.p50 > 0.0 ? ir_1t_rec_p50 / rec_st.p50 : 0.0) << "x";
        }

        print_us_row(std::string(mode.name) + " CPU Record", rec_st, extra.str());
        print_us_row(std::string(mode.name) + " Close+Submit", sub_st);
        if (!gpu_ns.empty()) {
            const auto gpu_st = compute_dist(gpu_ns);
            print_us_row(std::string(mode.name) + " GPU Direct", gpu_st);
        }
    }

    (void)rt.wait_for_gpu_idle();
    pso_cache.shutdown();
    (void)rt.shutdown();
    return true;
}

// =============================================================================
// Benchmark C: Series S (7.6 GB) & Series X (13.5 GB) Pressure Profiles +
//              GpuResidencyManager Active MakeResident / Evict Paging Cost
// =============================================================================

bool run_benchmark_c_residency_and_profiles() {
    print_section("C. Console Memory Pressure Profiles (Series S 7.6 GB / Series X 13.5 GB) & GpuResidencyManager Paging");

    // 1. Validate exact Series S (7.6 GB = 7,600,000,000 B) and Series X (13.5 GB = 13,500,000,000 B) profiles
    const auto ss_cfg = MemoryBudgetConfig::series_s_pressure_profile();
    const auto sx_cfg = MemoryBudgetConfig::series_x_pressure_profile();
    std::cout << "Series S Pressure Profile: physical=" << ss_cfg.guest_physical_capacity.value()
              << " B (10 GiB), title_budget=" << ss_cfg.title_accessible_budget.value()
              << " B (7.6 GB decimal = " << std::fixed << std::setprecision(3)
              << (static_cast<double>(ss_cfg.title_accessible_budget.value()) / (1024.0 * 1024.0 * 1024.0)) << " GiB)\n";
    std::cout << "Series X Pressure Profile: physical=" << sx_cfg.guest_physical_capacity.value()
              << " B (16 GiB), title_budget=" << sx_cfg.title_accessible_budget.value()
              << " B (13.5 GB decimal = " << std::fixed << std::setprecision(3)
              << (static_cast<double>(sx_cfg.title_accessible_budget.value()) / (1024.0 * 1024.0 * 1024.0)) << " GiB)\n";

    auto test_profile_cap = [](const char* label, const MemoryBudgetConfig& pcfg) {
        MemoryBudgetTracker tracker(pcfg);
        constexpr std::uint64_t kChunk = 100'000'000ULL;  // 100 MB decimal
        std::uint64_t charged = 0;
        std::uint32_t chunks = 0;
        while (tracker.try_charge_physical_backing(ByteSize{kChunk}, true, true).has_value()) {
            charged += kChunk;
            ++chunks;
        }
        const auto overflow_st = tracker.try_charge_physical_backing(ByteSize{1ULL}, true, true);
        const bool rejected = !overflow_st.has_value() &&
                              overflow_st.error().category == pz::core::ErrorCategory::OutOfMemory;
        tracker.release_physical_backing(ByteSize{charged}, true, true);
        std::cout << "  " << label << " cap check: accepted=" << chunks << "x100MB (" << charged
                  << " B), +1B rejected_OOM=" << (rejected ? "YES" : "NO") << "\n";
        return rejected && charged == pcfg.title_accessible_budget.value();
    };
    if (!test_profile_cap("Series S 7.6 GB", ss_cfg) || !test_profile_cap("Series X 13.5 GB", sx_cfg)) {
        std::cerr << "[FAIL] Bench C console budget profile enforcement failed\n";
        return false;
    }

    // 2. Multi-heap placed GPU residency pressure: 16 heaps x 32 MiB = 512 MiB under 256 MiB soft cap!
    constexpr std::uint64_t kHeapBytes = 32ULL * 1024ULL * 1024ULL;
    constexpr std::uint32_t kTotalHeaps = 16u;
    constexpr std::uint64_t kSoftCapBytes = 256ULL * 1024ULL * 1024ULL;  // 8 heaps resident max (2x overcommit)

    GraphicsRuntimeConfig cfg{};
    cfg.device.enable_debug_layer = false;
    cfg.device.enable_gpu_based_validation = false;
    cfg.device.allow_software_warp_fallback = false;
    cfg.budget = ss_cfg;
    cfg.memory.default_placed_heap_size_bytes = kHeapBytes;
    cfg.memory.upload_ring_capacity_bytes = 32ULL * 1024ULL * 1024ULL;
    cfg.memory.max_placed_heaps = 64u;

    auto rt_r = GraphicsRuntime::create(cfg);
    if (!rt_r.has_value()) {
        std::cerr << "[FAIL] Bench C GraphicsRuntime::create: " << rt_r.error().message << "\n";
        return false;
    }
    auto& rt = **rt_r;

    auto res_mgr_r = GpuResidencyManager::create(
        rt.device(), rt.gpu_memory(), rt.timelines(),
        GpuResidencyConfig{.soft_residency_budget_bytes = kSoftCapBytes});
    if (!res_mgr_r.has_value()) {
        std::cerr << "[FAIL] Bench C GpuResidencyManager::create: " << res_mgr_r.error().message << "\n";
        return false;
    }
    auto& residency = **res_mgr_r;

    // Create 16 placed 32 MiB buffers -> 16 distinct 32 MiB ID3D12Heaps = 512 MiB committed VRAM
    std::vector<GpuResourceId> heap_buffers;
    std::vector<GpuHeapId> heap_ids;
    heap_buffers.reserve(kTotalHeaps);
    heap_ids.reserve(kTotalHeaps);
    for (std::uint32_t h = 0; h < kTotalHeaps; ++h) {
        auto br = rt.gpu_memory().create_buffer(GpuBufferDesc{
            .size = ByteSize{kHeapBytes},
            .domain = GpuHeapDomain::DefaultDeviceLocal,
            .allow_uav = false,
            .use_placed_suballocation = true,
        });
        if (!br.has_value()) {
            std::cerr << "[FAIL] Bench C create_buffer heap #" << h << ": " << br.error().message << "\n";
            return false;
        }
        const auto info = *rt.gpu_memory().query_resource(*br);
        heap_buffers.push_back(*br);
        heap_ids.push_back(info.heap_id);
        const ResidencyPriority prio =
            (h == 0u) ? ResidencyPriority::CriticalPinned :
            (h <= 3u) ? ResidencyPriority::High :
            (h <= 9u) ? ResidencyPriority::Normal :
                        ResidencyPriority::Low;
        if (!residency.register_heap(info.heap_id, kHeapBytes, prio).has_value()) {
            std::cerr << "[FAIL] Bench C register_heap #" << h << " failed\n";
            return false;
        }
    }

    // Initial trim to establish steady-state 256 MiB residency ceiling before timed frames
    (void)residency.trim_to_budget(0);
    (void)residency.consume_frame_deltas();

    constexpr std::uint32_t kWarmup = 8;
    constexpr std::uint32_t kMeasured = 80;
    std::vector<double> ensure_call_ns;
    std::vector<double> make_res_frame_ns;
    std::vector<double> evict_frame_ns;
    ensure_call_ns.reserve(kMeasured);
    make_res_frame_ns.reserve(kMeasured);
    evict_frame_ns.reserve(kMeasured);

    std::array<std::uint64_t, 2> copy_epochs{};
    std::uint32_t total_mr_ops = 0;
    std::uint32_t total_ev_ops = 0;

    for (std::uint32_t f = 1u; f <= kWarmup + kMeasured; ++f) {
        const std::uint32_t slot = f % 2u;
        if (copy_epochs[slot] != 0) {
            (void)rt.copy_queue().wait_for_epoch_cpu(copy_epochs[slot]);
            (void)rt.poll_and_reclaim();
        }

        // Rotating 6-heap working set (192 MiB <= 256 MiB soft cap):
        // Heap 0 (CriticalPinned), 1 High heap, 4 rotating Normal/Low heaps from [4..15]
        std::array<GpuHeapId, 6> working_set{
            GpuHeapId{0}, GpuHeapId{0}, GpuHeapId{0}, GpuHeapId{0}, GpuHeapId{0}, GpuHeapId{0}};
        std::array<std::uint32_t, 6> working_idx{};
        working_idx[0] = 0u;
        working_idx[1] = 1u + (f % 3u);
        for (std::uint32_t k = 0; k < 4u; ++k) {
            working_idx[2u + k] = 4u + ((f * 2u + k) % 12u);
        }
        for (std::uint32_t k = 0; k < 6u; ++k) {
            working_set[k] = heap_ids[working_idx[k]];
        }

        const auto t_res0 = MonotonicClock::now();
        auto ens_st = residency.ensure_resident(working_set, f);
        const auto t_res1 = MonotonicClock::now();
        if (!ens_st.has_value()) {
            std::cerr << "[FAIL] Bench C ensure_resident frame " << f << ": " << ens_st.error().message << "\n";
            return false;
        }
        const auto deltas = residency.consume_frame_deltas();

        // Issue real Copy-queue writes into the 6 resident working-set heaps to verify GPU page validity!
        auto up = *rt.gpu_memory().allocate_upload_slice(4096ULL * 6u, 256);
        std::memset(up.mapped_cpu_ptr, static_cast<int>(f & 0xFFu), 4096u * 6u);
        auto lease = *rt.command_pool().acquire_context(GpuQueueType::Copy);
        auto& rec = lease.recorder();
        for (std::uint32_t k = 0; k < 6u; ++k) {
            rec.copy_buffer_region(
                rt.gpu_memory().native_resource(heap_buffers[working_idx[k]]),
                0,
                up.upload_resource,
                up.offset + static_cast<std::uint64_t>(k) * 4096ULL,
                4096ULL);
        }
        auto tk = *rt.command_pool().submit_and_recycle(std::move(lease), rt.copy_queue());
        const FenceDependency dep{rt.copy_queue().domain_id(), tk.epoch};
        rt.gpu_memory().seal_upload_slice(up.slice_token, std::span<const FenceDependency>{&dep, 1});
        residency.record_queue_submission(working_set, GpuQueueType::Copy, tk.epoch);
        copy_epochs[slot] = tk.epoch;

        if (f > kWarmup) {
            ensure_call_ns.push_back(static_cast<double>(elapsed_between(t_res0, t_res1).nanoseconds));
            if (deltas.make_resident_ops > 0) {
                make_res_frame_ns.push_back(static_cast<double>(deltas.make_resident_ns));
                total_mr_ops += deltas.make_resident_ops;
            }
            if (deltas.evict_ops > 0) {
                evict_frame_ns.push_back(static_cast<double>(deltas.evict_ns));
                total_ev_ops += deltas.evict_ops;
            }
        }
    }

    (void)rt.wait_for_gpu_idle();
    (void)rt.poll_and_reclaim();
    const auto rm = residency.metrics();
    const auto dxgi = rt.device().query_dxgi_memory_budget().value_or(DxgiMemoryBudgetInfo{});
    std::cout << "\nResidency Pressure Summary (16x32 MiB = 512 MiB committed, 256 MiB soft cap):\n"
              << "  steady resident=" << (rm.resident_heap_bytes / (1024ULL * 1024ULL)) << " MiB ("
              << rm.resident_heap_count << " heaps), evicted=" << (rm.evicted_heap_bytes / (1024ULL * 1024ULL))
              << " MiB (" << rm.evicted_heap_count << " heaps)\n"
              << "  total MakeResident=" << rm.make_resident_count << " ops ("
              << (rm.bytes_made_resident / (1024ULL * 1024ULL)) << " MiB), total Evict=" << rm.eviction_count
              << " ops (" << (rm.bytes_evicted / (1024ULL * 1024ULL)) << " MiB)\n"
              << "  in_flight_eviction_skips=" << rm.in_flight_eviction_skips
              << ", device_lost=" << (rt.device().is_device_lost() ? "YES" : "NO")
              << ", DXGI local usage=" << (dxgi.local_current_usage_bytes / (1024ULL * 1024ULL)) << " MiB\n";

    print_us_row("Residency ensure_resident() total/frame", compute_dist(ensure_call_ns));
    if (!make_res_frame_ns.empty()) {
        std::ostringstream ex;
        ex << "measured_ops=" << total_mr_ops
           << ", avg_per_32MiB_heap=" << std::fixed << std::setprecision(1)
           << (static_cast<double>(rm.make_resident_time_ns) / (std::max)(1.0, static_cast<double>(rm.make_resident_count)) / 1e3)
           << "us";
        print_us_row("Residency MakeResident (active frames)", compute_dist(make_res_frame_ns), ex.str());
    }
    if (!evict_frame_ns.empty()) {
        std::ostringstream ex;
        ex << "measured_ops=" << total_ev_ops
           << ", avg_per_32MiB_heap=" << std::fixed << std::setprecision(1)
           << (static_cast<double>(rm.evict_time_ns) / (std::max)(1.0, static_cast<double>(rm.eviction_count)) / 1e3)
           << "us";
        print_us_row("Residency Evict (active frames)", compute_dist(evict_frame_ns), ex.str());
    }

    res_mgr_r->reset();
    (void)rt.shutdown();
    return true;
}

// =============================================================================
// Benchmark D: 64-PSO Cold-Miss Burst (Synchronous Hitch vs Async + Fallback)
// =============================================================================

std::vector<GraphicsPipelineDesc> build_64_distinct_pso_descs(RootSignatureHandle rs) {
    std::vector<GraphicsPipelineDesc> out;
    out.reserve(64u);
    const std::uint32_t culls[3] = {1u, 2u, 3u};  // NONE, FRONT, BACK
    // First 48: dsv_format = 40 (D32_FLOAT), all combinations of cull(3)*wire(2)*blend(2)*depth(2)*depthWrite(2)
    for (std::uint32_t cull : culls) {
        for (bool wire : {false, true}) {
            for (bool blend : {false, true}) {
                for (bool depth : {false, true}) {
                    for (bool dwrite : {false, true}) {
                        GraphicsPipelineDesc d{};
                        d.root_signature = rs;
                        d.vs_dxil = as_bytes(kM7HeavySceneVsDxil, sizeof(kM7HeavySceneVsDxil));
                        d.ps_dxil = as_bytes(kM7HeavyScenePsDxil, sizeof(kM7HeavyScenePsDxil));
                        d.input_layout = heavy_scene_input_layout();
                        d.rtv_formats[0] = 28u;
                        d.num_render_targets = 1u;
                        d.dsv_format = 40u;
                        d.depth_enable = depth;
                        d.depth_write = dwrite;
                        d.blend_enable = blend;
                        d.cull_mode = cull;
                        d.wireframe = wire;
                        d.debug_name = "M7_PSO_" + std::to_string(out.size());
                        out.push_back(std::move(d));
                    }
                }
            }
        }
    }
    // Next 16: dsv_format = 0 (no DSV), depth_enable = false, distinct cull/wire/blend/dwrite combinations
    for (std::uint32_t cull : culls) {
        for (bool wire : {false, true}) {
            for (bool blend : {false, true}) {
                for (bool dwrite : {false, true}) {
                    if (out.size() >= 64u) {
                        break;
                    }
                    GraphicsPipelineDesc d{};
                    d.root_signature = rs;
                    d.vs_dxil = as_bytes(kM7HeavySceneVsDxil, sizeof(kM7HeavySceneVsDxil));
                    d.ps_dxil = as_bytes(kM7HeavyScenePsDxil, sizeof(kM7HeavyScenePsDxil));
                    d.input_layout = heavy_scene_input_layout();
                    d.rtv_formats[0] = 28u;
                    d.num_render_targets = 1u;
                    d.dsv_format = 0u;
                    d.depth_enable = false;
                    d.depth_write = dwrite;
                    d.blend_enable = blend;
                    d.cull_mode = cull;
                    d.wireframe = wire;
                    d.debug_name = "M7_PSO_" + std::to_string(out.size());
                    out.push_back(std::move(d));
                }
            }
        }
    }
    return out;
}

bool run_benchmark_d_pso_storm() {
    print_section("D. 64-PSO Cold-Miss Storm: Synchronous Hitch vs Async PipelineCache + Fallback Protection");

    GraphicsRuntimeConfig cfg{};
    cfg.device.enable_debug_layer = false;
    cfg.device.enable_gpu_based_validation = false;
    cfg.device.allow_software_warp_fallback = false;
    cfg.memory.default_placed_heap_size_bytes = 64ULL * 1024ULL * 1024ULL;
    cfg.memory.upload_ring_capacity_bytes = 32ULL * 1024ULL * 1024ULL;

    auto rt_r = GraphicsRuntime::create(cfg);
    if (!rt_r.has_value()) {
        return false;
    }
    auto& rt = **rt_r;
    (void)rt.command_pool().prewarm_contexts(GpuQueueType::Direct, 8u);

    std::vector<HeavyVertex> verts;
    std::vector<std::uint32_t> indices;
    build_cube_mesh(verts, indices);
    const auto instances = build_initial_instances(256u);

    auto vb_r = rt.gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{verts.size() * sizeof(HeavyVertex)}, .use_placed_suballocation = true});
    auto ib_r = rt.gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{indices.size() * sizeof(std::uint32_t)}, .use_placed_suballocation = true});
    auto inst_r = rt.gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{instances.size() * sizeof(SimulatedInstance)}, .use_placed_suballocation = true});
    auto rtv_tex_r = rt.gpu_memory().create_texture_2d(GpuTexture2DDesc{.width = 1280, .height = 720, .dxgi_format = 28u, .allow_render_target = true});
    auto dsv_tex_r = rt.gpu_memory().create_texture_2d(GpuTexture2DDesc{.width = 1280, .height = 720, .dxgi_format = 40u, .allow_depth_stencil = true});
    if (!vb_r.has_value() || !ib_r.has_value() || !inst_r.has_value() ||
        !rtv_tex_r.has_value() || !dsv_tex_r.has_value()) {
        return false;
    }
    if (!upload_buffer_sync(rt, *vb_r, verts.data(), verts.size() * sizeof(HeavyVertex), GpuResourceState::GenericRead) ||
        !upload_buffer_sync(rt, *ib_r, indices.data(), indices.size() * sizeof(std::uint32_t), GpuResourceState::GenericRead) ||
        !upload_buffer_sync(rt, *inst_r, instances.data(), instances.size() * sizeof(SimulatedInstance), GpuResourceState::GenericRead)) {
        return false;
    }

    auto inst_cpu = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
    auto inst_gpu = *rt.descriptors().allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, 1);
    D3D12_SHADER_RESOURCE_VIEW_DESC isd{};
    isd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    isd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    isd.Format = DXGI_FORMAT_UNKNOWN;
    isd.Buffer.NumElements = 256u;
    isd.Buffer.StructureByteStride = sizeof(SimulatedInstance);
    (void)rt.descriptors().create_buffer_srv(inst_cpu, rt.gpu_memory().native_resource(*inst_r), isd);
    (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, inst_gpu, 0, inst_cpu);

    auto rtv_h = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Rtv);
    auto dsv_h = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Dsv);
    (void)rt.descriptors().create_rtv(rtv_h, rt.gpu_memory().native_resource(*rtv_tex_r));
    (void)rt.descriptors().create_dsv(dsv_h, rt.gpu_memory().native_resource(*dsv_tex_r));
    const auto rtv_cpu = *rt.descriptors().resolve_cpu_handle(rtv_h);
    const auto dsv_cpu = *rt.descriptors().resolve_cpu_handle(dsv_h);

    {
        auto init_l = *rt.command_pool().acquire_context(GpuQueueType::Direct);
        init_l.recorder().transition_resource(
            rt.gpu_memory().native_resource(*rtv_tex_r), GpuResourceState::Common, GpuResourceState::RenderTarget);
        auto tk = *rt.command_pool().submit_and_recycle(std::move(init_l), rt.direct_queue());
        (void)rt.direct_queue().wait_for_epoch_cpu(tk.epoch);
    }

    const auto vb_info = *rt.gpu_memory().query_resource(*vb_r);
    const auto ib_info = *rt.gpu_memory().query_resource(*ib_r);
    const D3D12_VERTEX_BUFFER_VIEW vbv{vb_info.gpu_va, static_cast<UINT>(verts.size() * sizeof(HeavyVertex)), sizeof(HeavyVertex)};
    const D3D12_INDEX_BUFFER_VIEW ibv{ib_info.gpu_va, static_cast<UINT>(indices.size() * sizeof(std::uint32_t)), DXGI_FORMAT_R32_UINT};
    const D3D12_VIEWPORT vp{0.0f, 0.0f, 1280.0f, 720.0f, 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, 1280, 720};
    const float clear_rgba[4] = {0.06f, 0.07f, 0.10f, 1.0f};

    auto submit_one_frame = [&](PipelineCache& cache, RootSignatureHandle rs, PipelineHandle pso, bool has_dsv, bool is_fallback, std::uint32_t frame_idx) -> std::uint64_t {
        auto cb_slice = *rt.gpu_memory().allocate_upload_slice(sizeof(HeavyFrameConstants), 256);
        HeavyFrameConstants fcb{};
        build_camera_view_proj(fcb.view_proj, 1280.0f / 720.0f, 0.02f * static_cast<float>(frame_idx), 20.0f, 7.0f);
        fcb.light_dir_ambient[0] = 0.45f;
        fcb.light_dir_ambient[1] = 0.80f;
        fcb.light_dir_ambient[2] = 0.35f;
        fcb.light_dir_ambient[3] = 0.25f;
        fcb.camera_pos_time[3] = static_cast<float>(frame_idx) * 0.016f;
        std::memcpy(cb_slice.mapped_cpu_ptr, &fcb, sizeof(fcb));

        auto lease = *rt.command_pool().acquire_context(GpuQueueType::Direct);
        auto& rec = lease.recorder();
        ID3D12DescriptorHeap* heaps[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
        rec.set_descriptor_heaps(heaps);
        rec.clear_render_target(rtv_cpu, clear_rgba);
        if (has_dsv) {
            rec.clear_depth_stencil(dsv_cpu, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0);
            rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_cpu, 1}, &dsv_cpu);
        } else {
            rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_cpu, 1}, nullptr);
        }
        rec.set_viewport_and_scissor(vp, scissor);
        rec.set_graphics_pipeline(cache.native_root_signature(rs), cache.native_pipeline(pso));
        rec.set_graphics_root_cbv(0, cb_slice.gpu_va);
        rec.set_graphics_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{inst_gpu.gpu_handle_ptr});
        rec.set_graphics_root_descriptor_table(3, D3D12_GPU_DESCRIPTOR_HANDLE{inst_gpu.gpu_handle_ptr});
        rec.set_vertex_buffers(0, std::span<const D3D12_VERTEX_BUFFER_VIEW>{&vbv, 1});
        rec.set_index_buffer(&ibv);
        for (std::uint32_t d = 0; d < 64u; ++d) {
            const HeavyDrawConstants dcb{d * 4u, is_fallback ? 2u : 0u, 1.0f, 0.35f};
            rec.set_graphics_root_32bit_constants(1, 4, &dcb);
            rec.draw_indexed_instanced(static_cast<std::uint32_t>(indices.size()), 4u, 0, 0, 0);
        }
        auto tk = *rt.command_pool().submit_and_recycle(std::move(lease), rt.direct_queue());
        const FenceDependency dep{rt.direct_queue().domain_id(), tk.epoch};
        rt.gpu_memory().seal_upload_slice(cb_slice.slice_token, std::span<const FenceDependency>{&dep, 1});
        return tk.epoch;
    };

    // --- Phase D1: Synchronous 64-PSO Cold-Miss Burst (1 cold PSO miss per frame on main thread) ---
    std::vector<double> sync_frame_ns;
    sync_frame_ns.reserve(64u);
    PipelineCacheMetrics sync_m{};
    {
        auto cache_r = PipelineCache::create(rt.device(), rt.retirement(), 2);
        auto& cache = **cache_r;
        auto rs = *cache.create_root_signature(heavy_scene_root_sig_desc());
        const auto descs = build_64_distinct_pso_descs(rs);

        std::array<std::uint64_t, 3> epochs{};
        for (std::uint32_t f = 0; f < 64u; ++f) {
            const std::uint32_t slot = f % 3u;
            if (epochs[slot] != 0) {
                (void)rt.direct_queue().wait_for_epoch_cpu(epochs[slot]);
                (void)rt.poll_and_reclaim();
            }
            const auto t0 = MonotonicClock::now();
            auto pso_r = cache.get_or_create_graphics(descs[f]);
            if (!pso_r.has_value()) {
                std::cerr << "[FAIL] Bench D1 sync PSO #" << f << ": " << pso_r.error().message << "\n";
                return false;
            }
            epochs[slot] = submit_one_frame(cache, rs, *pso_r, descs[f].dsv_format != 0, false, f);
            const auto t1 = MonotonicClock::now();
            sync_frame_ns.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
        }
        (void)rt.wait_for_gpu_idle();
        (void)rt.poll_and_reclaim();
        sync_m = cache.metrics();
        cache.shutdown();
    }

    // --- Phase D2: Async 64-PSO Storm + Pre-Warmed Fallback PSO (Zero Main-Thread Compile Hitch) ---
    std::vector<double> async_frame_ns;
    async_frame_ns.reserve(128u);
    PipelineCacheMetrics async_m{};
    std::uint64_t async_drain_ns = 0;
    std::uint32_t async_frames_to_drain = 0;
    {
        auto cache_r = PipelineCache::create(rt.device(), rt.retirement(), 2);
        auto& cache = **cache_r;
        auto rs = *cache.create_root_signature(heavy_scene_root_sig_desc());
        const auto descs = build_64_distinct_pso_descs(rs);

        // Pre-warm ONE fallback PSO before the storm
        GraphicsPipelineDesc fb_desc = descs[0];
        fb_desc.cull_mode = 3u;
        fb_desc.wireframe = false;
        fb_desc.blend_enable = false;
        fb_desc.depth_enable = true;
        fb_desc.depth_write = true;
        fb_desc.dsv_format = 40u;
        fb_desc.rtv_formats[1] = 0u;
        auto fallback_pso = *cache.get_or_create_graphics(fb_desc);

        std::vector<std::uint64_t> job_ids(64u, 0);
        std::vector<PipelineHandle> ready_psos(64u);
        std::vector<bool> is_ready(64u, false);
        std::uint32_t ready_count = 0;
        std::array<std::uint64_t, 3> epochs{};

        const auto t_storm0 = MonotonicClock::now();
        for (std::uint32_t f = 0; f < 160u && (f < 64u || ready_count < 64u); ++f) {
            const std::uint32_t slot = f % 3u;
            if (epochs[slot] != 0) {
                (void)rt.direct_queue().wait_for_epoch_cpu(epochs[slot]);
                (void)rt.poll_and_reclaim();
            }
            const auto t0 = MonotonicClock::now();
            // Dispatch 1 new cold PSO miss asynchronously per frame for frames 0..63 (matching D1's exact arrival pattern!)
            if (f < 64u) {
                auto jr = cache.compile_graphics_async(descs[f]);
                if (!jr.has_value()) {
                    std::cerr << "[FAIL] Bench D2 compile_graphics_async #" << f << ": " << jr.error().message << "\n";
                    return false;
                }
                job_ids[f] = *jr;
            }

            // Poll all submitted async PSOs (non-blocking)
            for (std::uint32_t i = 0; i <= (std::min)(f, 63u); ++i) {
                if (!is_ready[i] && job_ids[i] != 0) {
                    PipelineHandle h{};
                    const auto st = cache.poll_async_compile(job_ids[i], h);
                    if (st == AsyncCompileStatus::Ready) {
                        is_ready[i] = true;
                        ready_psos[i] = h;
                        ++ready_count;
                    } else if (st == AsyncCompileStatus::Failed) {
                        std::cerr << "[FAIL] Bench D2 async PSO #" << i << " failed\n";
                        return false;
                    }
                }
            }

            const std::uint32_t target_idx = f % 64u;
            PipelineHandle use_pso = fallback_pso;
            bool use_dsv = true;
            bool used_fb = false;
            if (is_ready[target_idx]) {
                use_pso = ready_psos[target_idx];
                use_dsv = (descs[target_idx].dsv_format != 0u);
            } else {
                cache.record_fallback_substitution();
                used_fb = true;
            }
            epochs[slot] = submit_one_frame(cache, rs, use_pso, use_dsv, used_fb, f);
            const auto t1 = MonotonicClock::now();
            async_frame_ns.push_back(static_cast<double>(elapsed_between(t0, t1).nanoseconds));
            async_frames_to_drain = f + 1u;
        }
        async_drain_ns = elapsed_between(t_storm0, MonotonicClock::now()).nanoseconds;
        (void)rt.wait_for_gpu_idle();
        (void)rt.poll_and_reclaim();
        async_m = cache.metrics();
        cache.shutdown();
    }

    const auto sync_st = compute_dist(sync_frame_ns);
    const auto async_st = compute_dist(async_frame_ns);
    std::ostringstream s_ex;
    s_ex << "misses=" << sync_m.cache_misses
         << " compile_P50=" << std::fixed << std::setprecision(1) << (static_cast<double>(sync_m.compile_p50_ns) / 1e3)
         << "us compile_P99=" << (static_cast<double>(sync_m.compile_p99_ns) / 1e3)
         << "us compile_Max=" << (static_cast<double>(sync_m.compile_max_ns) / 1e3) << "us";
    std::ostringstream a_ex;
    a_ex << "async_done=" << async_m.async_jobs_completed
         << " fallback_subs=" << async_m.fallback_substitutions
         << " drain=" << std::fixed << std::setprecision(2) << (static_cast<double>(async_drain_ns) / 1e6)
         << "ms (" << async_frames_to_drain << " frames)";

    print_us_row("64-PSO Cold Storm: Sync Main-Thread", sync_st, s_ex.str());
    print_us_row("64-PSO Cold Storm: Async + Fallback", async_st, a_ex.str());
    std::cout << "  -> Main-thread P99 frame-time reduction: "
              << std::fixed << std::setprecision(2)
              << (async_st.p99 > 0.0 ? sync_st.p99 / async_st.p99 : 0.0)
              << "x, Max hitch reduction: "
              << (async_st.max_val > 0.0 ? sync_st.max_val / async_st.max_val : 0.0) << "x\n";

    (void)rt.shutdown();
    return true;
}

// =============================================================================
// Benchmark E: Full-Loop Mixed Workload (Direct 4T + Async Compute + Copy
//              Streaming + AudioService 32v + InputService + CPU Contention)
// =============================================================================

bool run_benchmark_e_mixed_full_loop() {
    print_section("E. Full-Loop Mixed Workload (Direct 4T + Async Compute + Copy Streaming + Audio 32v + Input + CPU Contention)");

    constexpr std::uint32_t kWidth = 1920u;
    constexpr std::uint32_t kHeight = 1080u;
    constexpr std::uint32_t kInstances = 4096u;
    constexpr std::uint32_t kDrawsPerFrame = 2048u;  // 2 instances/draw = 4,096 simulated objects
    constexpr std::uint32_t kThreads = 4u;
    constexpr std::uint32_t kWarmupFrames = 30u;
    constexpr std::uint32_t kMeasuredFrames = 300u;

    GraphicsRuntimeConfig cfg{};
    cfg.device.enable_debug_layer = false;
    cfg.device.enable_gpu_based_validation = false;
    cfg.device.allow_software_warp_fallback = false;
    cfg.budget = MemoryBudgetConfig::series_x_pressure_profile();
    cfg.memory.default_placed_heap_size_bytes = 64ULL * 1024ULL * 1024ULL;
    cfg.memory.upload_ring_capacity_bytes = 64ULL * 1024ULL * 1024ULL;
    cfg.descriptors.cpu_cbv_srv_uav_capacity = 8192u;
    cfg.descriptors.gpu_cbv_srv_uav_persistent_capacity = 16384u;
    cfg.descriptors.gpu_cbv_srv_uav_ring_capacity = 65536u;

    auto rt_r = GraphicsRuntime::create(cfg);
    if (!rt_r.has_value()) {
        std::cerr << "[FAIL] Bench E GraphicsRuntime::create: " << rt_r.error().message << "\n";
        return false;
    }
    auto& rt = **rt_r;
    (void)rt.command_pool().prewarm_contexts(GpuQueueType::Direct, 16u);
    (void)rt.command_pool().prewarm_contexts(GpuQueueType::Compute, 6u);
    (void)rt.command_pool().prewarm_contexts(GpuQueueType::Copy, 6u);

    auto pso_cache_r = PipelineCache::create(rt.device(), rt.retirement(), 2);
    auto direct_ts_r = GpuTimestampProfiler::create(rt.device(), rt.direct_queue(), 64);
    auto compute_ts_r = GpuTimestampProfiler::create(rt.device(), rt.compute_queue(), 64);
    auto streamer_r = AssetStreamer::create(
        rt.device(), rt.gpu_memory(), rt.descriptors(),
        rt.copy_queue(), rt.direct_queue(), rt.command_pool(), rt.retirement(),
        nullptr, nullptr, nullptr,
        AssetStreamerConfig{.max_staging_bytes = 16ULL * 1024ULL * 1024ULL, .max_uploads_per_pump = 4u});
    auto input_r = InputService::create(InputServiceConfig{
        .backend = InputBackendMode::SyntheticScripted,
        .enable_procedural_synthetic_curve = true,
    });
    auto audio_r = AudioService::create(AudioServiceConfig{
        .backend = AudioBackendMode::NullDeterministic,
        .quantum_frames = 480u,
        .voice_ring_frames = 4800u,
        .master_gain = 0.85f,
    });

    if (!pso_cache_r.has_value() || !direct_ts_r.has_value() || !compute_ts_r.has_value() ||
        !streamer_r.has_value() || !input_r.has_value() || !audio_r.has_value()) {
        std::cerr << "[FAIL] Bench E subsystem initialization failed\n";
        return false;
    }
    auto& pso_cache = **pso_cache_r;
    auto& direct_ts = **direct_ts_r;
    auto& compute_ts = **compute_ts_r;
    auto& streamer = **streamer_r;
    auto& input = **input_r;
    auto& audio = **audio_r;

    // Create graphics & async compute pipelines
    auto gfx_rs = *pso_cache.create_root_signature(heavy_scene_root_sig_desc());
    auto cmp_rs = *pso_cache.create_root_signature(async_sim_root_sig_desc());

    GraphicsPipelineDesc gfx_pso_d{};
    gfx_pso_d.root_signature = gfx_rs;
    gfx_pso_d.vs_dxil = as_bytes(kM7HeavySceneVsDxil, sizeof(kM7HeavySceneVsDxil));
    gfx_pso_d.ps_dxil = as_bytes(kM7HeavyScenePsDxil, sizeof(kM7HeavyScenePsDxil));
    gfx_pso_d.input_layout = heavy_scene_input_layout();
    gfx_pso_d.dsv_format = 40u;
    gfx_pso_d.depth_enable = true;
    gfx_pso_d.depth_write = true;
    auto gfx_pso = *pso_cache.get_or_create_graphics(gfx_pso_d);

    ComputePipelineDesc cmp_pso_d{};
    cmp_pso_d.root_signature = cmp_rs;
    cmp_pso_d.cs_dxil = as_bytes(kM7AsyncParticleSimCsDxil, sizeof(kM7AsyncParticleSimCsDxil));
    auto cmp_pso = *pso_cache.get_or_create_compute(cmp_pso_d);

    // Geometry + Particle Seeds + Double-Buffered SimulatedInstance UAV/SRV buffers
    std::vector<HeavyVertex> verts;
    std::vector<std::uint32_t> indices;
    build_cube_mesh(verts, indices);
    const auto seeds = build_particle_seeds(kInstances);

    auto vb_id = *rt.gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{verts.size() * sizeof(HeavyVertex)}, .use_placed_suballocation = true});
    auto ib_id = *rt.gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{indices.size() * sizeof(std::uint32_t)}, .use_placed_suballocation = true});
    auto seed_id = *rt.gpu_memory().create_buffer(GpuBufferDesc{.size = ByteSize{seeds.size() * sizeof(ParticleSeed)}, .use_placed_suballocation = true});
    (void)upload_buffer_sync(rt, vb_id, verts.data(), verts.size() * sizeof(HeavyVertex), GpuResourceState::GenericRead);
    (void)upload_buffer_sync(rt, ib_id, indices.data(), indices.size() * sizeof(std::uint32_t), GpuResourceState::GenericRead);
    (void)upload_buffer_sync(rt, seed_id, seeds.data(), seeds.size() * sizeof(ParticleSeed), GpuResourceState::NonPixelShaderResource);

    std::array<GpuResourceId, 3> sim_bufs{GpuResourceId{0}, GpuResourceId{0}, GpuResourceId{0}};
    std::array<GpuDescriptorTableHandle, 3> sim_uav_gpu{};
    std::array<GpuDescriptorTableHandle, 3> sim_srv_gpu{};
    for (std::uint32_t b = 0; b < 3u; ++b) {
        sim_bufs[b] = *rt.gpu_memory().create_buffer(GpuBufferDesc{
            .size = ByteSize{kInstances * sizeof(SimulatedInstance)},
            .allow_uav = true,
            .use_placed_suballocation = true,
        });
        auto uav_cpu = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        auto srv_cpu = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Format = DXGI_FORMAT_UNKNOWN;
        ud.Buffer.NumElements = kInstances;
        ud.Buffer.StructureByteStride = sizeof(SimulatedInstance);
        (void)rt.descriptors().create_buffer_uav(uav_cpu, rt.gpu_memory().native_resource(sim_bufs[b]), ud);

        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.Buffer.NumElements = kInstances;
        sd.Buffer.StructureByteStride = sizeof(SimulatedInstance);
        (void)rt.descriptors().create_buffer_srv(srv_cpu, rt.gpu_memory().native_resource(sim_bufs[b]), sd);

        sim_uav_gpu[b] = *rt.descriptors().allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, 1);
        sim_srv_gpu[b] = *rt.descriptors().allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, 1);
        (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, sim_uav_gpu[b], 0, uav_cpu);
        (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, sim_srv_gpu[b], 0, srv_cpu);
    }

    auto seed_cpu = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
    auto seed_gpu = *rt.descriptors().allocate_persistent_gpu_range(DescriptorHeapKind::CbvSrvUav, 1);
    D3D12_SHADER_RESOURCE_VIEW_DESC seed_sd{};
    seed_sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    seed_sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    seed_sd.Format = DXGI_FORMAT_UNKNOWN;
    seed_sd.Buffer.NumElements = kInstances;
    seed_sd.Buffer.StructureByteStride = sizeof(ParticleSeed);
    (void)rt.descriptors().create_buffer_srv(seed_cpu, rt.gpu_memory().native_resource(seed_id), seed_sd);
    (void)rt.descriptors().copy_to_persistent_gpu_slot(DescriptorHeapKind::CbvSrvUav, seed_gpu, 0, seed_cpu);

    auto rtv_tex = *rt.gpu_memory().create_texture_2d(GpuTexture2DDesc{.width = kWidth, .height = kHeight, .dxgi_format = 28u, .allow_render_target = true});
    auto dsv_tex = *rt.gpu_memory().create_texture_2d(GpuTexture2DDesc{.width = kWidth, .height = kHeight, .dxgi_format = 40u, .allow_depth_stencil = true});
    auto rtv_h = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Rtv);
    auto dsv_h = *rt.descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Dsv);
    (void)rt.descriptors().create_rtv(rtv_h, rt.gpu_memory().native_resource(rtv_tex));
    (void)rt.descriptors().create_dsv(dsv_h, rt.gpu_memory().native_resource(dsv_tex));
    const auto rtv_cpu = *rt.descriptors().resolve_cpu_handle(rtv_h);
    const auto dsv_cpu = *rt.descriptors().resolve_cpu_handle(dsv_h);

    {
        auto init_l = *rt.command_pool().acquire_context(GpuQueueType::Direct);
        init_l.recorder().transition_resource(rt.gpu_memory().native_resource(rtv_tex), GpuResourceState::Common, GpuResourceState::RenderTarget);
        auto tk = *rt.command_pool().submit_and_recycle(std::move(init_l), rt.direct_queue());
        (void)rt.direct_queue().wait_for_epoch_cpu(tk.epoch);
    }

    // Build validated 2,048-draw stream (each drawing 2 instances = 4,096 simulated objects)
    GuestCommandStreamBuilder builder;
    for (std::uint32_t d = 0; d < kDrawsPerFrame; ++d) {
        const HeavyDrawConstants dcb{
            .base_instance_index = d * 2u,
            .material_flags = ((d & 3u) == 0u) ? 5u : 1u,  // sample streamed texture + periodic emissive pulse
            .uv_scale = 1.0f,
            .roughness = 0.2f + 0.6f * static_cast<float>(d & 7u) / 7.0f,
        };
        std::array<std::uint32_t, 4> words{};
        std::memcpy(words.data(), &dcb, sizeof(dcb));
        builder.append_set_root_constants(false, 1u, words, 0u);
        builder.append_draw_indexed_instanced(static_cast<std::uint32_t>(indices.size()), 2u, 0u, 0, 0u);
    }
    GuestCommandValidator validator;
    auto vstream = *validator.validate_stream(builder.data(), GpuQueueType::Direct, pso_cache, rt.gpu_memory(), nullptr);
    std::array<ParallelStreamSlice, kThreads> slices{};
    const std::size_t per_slice = vstream.commands.size() / kThreads;
    for (std::uint32_t s = 0; s < kThreads; ++s) {
        slices[s].begin_index = s * per_slice;
        slices[s].end_index = (s + 1u == kThreads) ? vstream.commands.size() : (s + 1u) * per_slice;
    }

    // Pre-generate 32-voice stereo audio buffers & procedural streamed texture payload
    std::vector<float> voice_pcm(480u * 2u);
    for (std::uint32_t i = 0; i < 480u; ++i) {
        const float v = 0.03f * std::sin(static_cast<float>(i) * 0.08f);
        voice_pcm[i * 2u + 0u] = v;
        voice_pcm[i * 2u + 1u] = v * 0.9f;
    }
    std::vector<float> mix_out(480u * 2u);
    const auto tex_payload = build_procedural_mip_texture(128u, 4u, 7u);

    // Launch 2 background CPU worker contention threads
    std::atomic<bool> stop_cpu_workers{false};
    std::atomic<std::uint64_t> cpu_worker_iters{0};
    std::array<std::thread, 2> cpu_workers;
    for (std::uint32_t w = 0; w < 2u; ++w) {
        cpu_workers[w] = std::thread([&stop_cpu_workers, &cpu_worker_iters, w]() noexcept {
            double acc = 1.0 + static_cast<double>(w);
            std::uint64_t local_iters = 0;
            while (!stop_cpu_workers.load(std::memory_order_acquire)) {
                for (int k = 0; k < 2048; ++k) {
                    acc = std::sin(acc * 0.9997 + static_cast<double>(k) * 0.001) + 1.0001;
                }
                ++local_iters;
            }
            cpu_worker_iters.fetch_add(local_iters, std::memory_order_relaxed);
            do_not_optimize(static_cast<std::uint64_t>(acc * 1000.0));
        });
    }

    const auto vb_info = *rt.gpu_memory().query_resource(vb_id);
    const auto ib_info = *rt.gpu_memory().query_resource(ib_id);
    const D3D12_VERTEX_BUFFER_VIEW vbv{vb_info.gpu_va, static_cast<UINT>(verts.size() * sizeof(HeavyVertex)), sizeof(HeavyVertex)};
    const D3D12_INDEX_BUFFER_VIEW ibv{ib_info.gpu_va, static_cast<UINT>(indices.size() * sizeof(std::uint32_t)), DXGI_FORMAT_R32_UINT};
    const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight)};
    const float clear_rgba[4] = {0.04f, 0.06f, 0.10f, 1.0f};

    std::vector<double> frame_total_ns;
    std::vector<double> cpu_sub_ns;
    std::vector<double> sync_stall_ns_vec;
    std::vector<double> services_ns;
    std::vector<double> gpu_direct_ns;
    std::vector<double> gpu_compute_ns;
    frame_total_ns.reserve(kMeasuredFrames);
    cpu_sub_ns.reserve(kMeasuredFrames);
    sync_stall_ns_vec.reserve(kMeasuredFrames);
    services_ns.reserve(kMeasuredFrames);
    gpu_direct_ns.reserve(kMeasuredFrames);
    gpu_compute_ns.reserve(kMeasuredFrames);

    std::array<std::uint64_t, 3> direct_epochs{};
    std::array<std::uint64_t, 3> compute_epochs{};
    StreamAssetId active_stream{};
    std::uint32_t stream_churn_count = 0;

    auto t_prev_frame = MonotonicClock::now();
    for (std::uint32_t f = 0; f < kWarmupFrames + kMeasuredFrames; ++f) {
        const std::uint32_t slot = f % 3u;

        // 1. Sync wait only on frame N-3 ring slot (sync_stall_ns measured separately!)
        const auto t_sync0 = MonotonicClock::now();
        if (direct_epochs[slot] != 0) {
            (void)rt.direct_queue().wait_for_epoch_cpu(direct_epochs[slot]);
        }
        if (compute_epochs[slot] != 0) {
            (void)rt.compute_queue().wait_for_epoch_cpu(compute_epochs[slot]);
        }
        (void)rt.poll_and_reclaim();
        const auto t_sync1 = MonotonicClock::now();

        if (f >= kWarmupFrames + 3u) {
            auto dg = direct_ts.read_elapsed_ns(slot * 2u, slot * 2u + 1u);
            auto cg = compute_ts.read_elapsed_ns(slot * 2u, slot * 2u + 1u);
            if (dg.has_value()) {
                gpu_direct_ns.push_back(*dg);
            }
            if (cg.has_value()) {
                gpu_compute_ns.push_back(*cg);
            }
        }

        // 2. Services: InputService (4 ports + procedural camera) + AudioService (32 voices -> 480-frame quantum)
        const auto t_svc0 = MonotonicClock::now();
        const double elapsed_sec = static_cast<double>(f) * (1.0 / 60.0);
        input.advance_synthetic_clock(elapsed_sec);
        GamepadSnapshot pad0{};
        for (std::uint32_t p = 0; p < kMaxGamepadPorts; ++p) {
            auto pr = input.poll_port(p);
            if (p == 0u && pr.has_value()) {
                pad0 = *pr;
            }
        }
        for (std::uint32_t v = 0; v < kMaxAudioVoices; ++v) {
            const float pan = -1.0f + 2.0f * static_cast<float>(v) / static_cast<float>(kMaxAudioVoices - 1u);
            (void)audio.submit_voice_f32(v, voice_pcm, AudioVoiceParams{.gain = 0.03f, .pan = pan});
        }
        (void)audio.mix_next_quantum(mix_out);
        do_not_optimize(static_cast<std::uint64_t>(std::fabs(mix_out[0]) * 1e6f));
        const auto t_svc1 = MonotonicClock::now();

        // 3. Copy-queue AssetStreamer churn every 15 frames
        if (f % 15u == 0u) {
            if (active_stream.is_valid()) {
                const FenceDependency dep{rt.direct_queue().domain_id(), rt.direct_queue().last_submitted_epoch()};
                (void)streamer.evict_asset(active_stream, std::span<const FenceDependency>{&dep, 1});
            }
            StreamTextureDesc td{};
            td.width = 128u;
            td.height = 128u;
            td.dxgi_format = 28u;
            td.mip_levels = 4u;
            td.array_size = 1u;
            td.inline_payload = tex_payload;
            auto req = streamer.request_texture_stream(std::move(td));
            if (req.has_value()) {
                active_stream = *req;
                ++stream_churn_count;
            }
        }
        (void)streamer.pump();
        const auto tex_srv_gpu = active_stream.is_valid()
                                     ? streamer.get_descriptor_or_fallback(active_stream)
                                     : streamer.fallback_gpu_descriptor();

        // 4. Async Compute pass (m7_async_particle_sim_cs updating 4,096 instances on Compute queue)
        const auto t_sub0 = MonotonicClock::now();
        auto sim_cb = *rt.gpu_memory().allocate_upload_slice(sizeof(SimConstants), 256);
        SimConstants scb{};
        scb.object_count = kInstances;
        scb.time_sec = static_cast<float>(elapsed_sec);
        scb.delta_time = 1.0f / 60.0f;
        scb.orbit_scale = 1.0f + 0.12f * pad0.thumb_lx;
        scb.camera_pos_and_spread[3] = 1.4f + 0.3f * pad0.thumb_ly;
        std::memcpy(sim_cb.mapped_cpu_ptr, &scb, sizeof(scb));

        auto cmp_lease = *rt.command_pool().acquire_context(GpuQueueType::Compute);
        {
            auto& crec = cmp_lease.recorder();
            (void)compute_ts.write_timestamp(crec.native_command_list(), slot * 2u);
            ID3D12DescriptorHeap* heaps[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
            crec.set_descriptor_heaps(heaps);
            crec.set_compute_pipeline(pso_cache.native_root_signature(cmp_rs), pso_cache.native_pipeline(cmp_pso));
            crec.set_compute_root_cbv(0, sim_cb.gpu_va);
            crec.set_compute_root_descriptor_table(1, D3D12_GPU_DESCRIPTOR_HANDLE{seed_gpu.gpu_handle_ptr});
            crec.set_compute_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{sim_uav_gpu[slot].gpu_handle_ptr});
            crec.dispatch((kInstances + 127u) / 128u, 1u, 1u);
            crec.uav_barrier(rt.gpu_memory().native_resource(sim_bufs[slot]));
            (void)compute_ts.write_timestamp(crec.native_command_list(), slot * 2u + 1u);
            (void)compute_ts.resolve_queries(crec.native_command_list(), slot * 2u, 2u);
        }
        auto cmp_tk = *rt.command_pool().submit_and_recycle(std::move(cmp_lease), rt.compute_queue());
        const FenceDependency cmp_dep{rt.compute_queue().domain_id(), cmp_tk.epoch};
        rt.gpu_memory().seal_upload_slice(sim_cb.slice_token, std::span<const FenceDependency>{&cmp_dep, 1});
        compute_epochs[slot] = cmp_tk.epoch;

        // GPU-side Compute -> Direct fence wait (ZERO CPU stall between Compute and Direct!)
        (void)rt.direct_queue().wait_for_queue(rt.compute_queue(), cmp_tk.epoch);

        // 5. Direct Queue 4-thread parallel recording (2,048 draws = 4,096 simulated instances)
        auto gfx_cb = *rt.gpu_memory().allocate_upload_slice(sizeof(HeavyFrameConstants), 256);
        HeavyFrameConstants fcb{};
        const float cam_angle = static_cast<float>(elapsed_sec) * 0.35f + pad0.thumb_rx * 0.5f;
        build_camera_view_proj(fcb.view_proj, static_cast<float>(kWidth) / static_cast<float>(kHeight), cam_angle, 28.0f, 9.5f + pad0.thumb_ry * 2.0f);
        fcb.light_dir_ambient[0] = 0.45f;
        fcb.light_dir_ambient[1] = 0.80f;
        fcb.light_dir_ambient[2] = 0.35f;
        fcb.light_dir_ambient[3] = 0.25f;
        fcb.camera_pos_time[0] = std::cos(cam_angle) * 28.0f;
        fcb.camera_pos_time[1] = 9.5f;
        fcb.camera_pos_time[2] = std::sin(cam_angle) * 28.0f;
        fcb.camera_pos_time[3] = static_cast<float>(elapsed_sec);
        fcb.fog_color_density[0] = 0.04f;
        fcb.fog_color_density[1] = 0.06f;
        fcb.fog_color_density[2] = 0.10f;
        fcb.fog_color_density[3] = 0.009f;
        std::memcpy(gfx_cb.mapped_cpu_ptr, &fcb, sizeof(fcb));

        std::vector<CommandContextLease> leases;
        leases.reserve(kThreads);
        for (std::uint32_t s = 0; s < kThreads; ++s) {
            leases.push_back(*rt.command_pool().acquire_context(GpuQueueType::Direct, false, false));
        }
        (void)direct_ts.write_timestamp(leases[0].native_command_list(), slot * 2u);
        auto prelude = [&](ICommandRecorder& rec, std::size_t s_idx) {
            ID3D12DescriptorHeap* heaps[1] = {rt.descriptors().native_shader_visible_cbv_srv_uav_heap()};
            rec.set_descriptor_heaps(heaps);
            if (s_idx == 0u) {
                rec.clear_render_target(rtv_cpu, clear_rgba);
                rec.clear_depth_stencil(dsv_cpu, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0);
            }
            rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_cpu, 1}, &dsv_cpu);
            rec.set_viewport_and_scissor(vp, scissor);
            rec.set_graphics_pipeline(pso_cache.native_root_signature(gfx_rs), pso_cache.native_pipeline(gfx_pso));
            rec.set_graphics_root_cbv(0, gfx_cb.gpu_va);
            rec.set_graphics_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{sim_srv_gpu[slot].gpu_handle_ptr});
            rec.set_graphics_root_descriptor_table(3, D3D12_GPU_DESCRIPTOR_HANDLE{tex_srv_gpu.gpu_handle_ptr});
            rec.set_vertex_buffers(0, std::span<const D3D12_VERTEX_BUFFER_VIEW>{&vbv, 1});
            rec.set_index_buffer(&ibv);
        };
        (void)validator.lower_stream_parallel(vstream, leases, slices, prelude, nullptr);
        (void)direct_ts.write_timestamp(leases.back().native_command_list(), slot * 2u + 1u);
        (void)direct_ts.resolve_queries(leases.back().native_command_list(), slot * 2u, 2u);

        auto dir_tk = *rt.command_pool().submit_batch_and_recycle(leases, rt.direct_queue());
        const FenceDependency dir_dep{rt.direct_queue().domain_id(), dir_tk.epoch};
        rt.gpu_memory().seal_upload_slice(gfx_cb.slice_token, std::span<const FenceDependency>{&dir_dep, 1});
        direct_epochs[slot] = dir_tk.epoch;
        const auto t_sub1 = MonotonicClock::now();

        const auto t_now = MonotonicClock::now();
        if (f >= kWarmupFrames) {
            frame_total_ns.push_back(static_cast<double>(elapsed_between(t_prev_frame, t_now).nanoseconds));
            cpu_sub_ns.push_back(static_cast<double>(elapsed_between(t_sub0, t_sub1).nanoseconds));
            sync_stall_ns_vec.push_back(static_cast<double>(elapsed_between(t_sync0, t_sync1).nanoseconds));
            services_ns.push_back(static_cast<double>(elapsed_between(t_svc0, t_svc1).nanoseconds));
        }
        t_prev_frame = t_now;
    }

    stop_cpu_workers.store(true, std::memory_order_release);
    for (auto& w : cpu_workers) {
        if (w.joinable()) {
            w.join();
        }
    }
    (void)rt.wait_for_gpu_idle();
    (void)rt.poll_and_reclaim();

    const auto frm_st = compute_dist(frame_total_ns);
    const auto cpu_st = compute_dist(cpu_sub_ns);
    const auto sync_st = compute_dist(sync_stall_ns_vec);
    const auto svc_st = compute_dist(services_ns);
    const auto dir_st = compute_dist(gpu_direct_ns);
    const auto cmp_st = compute_dist(gpu_compute_ns);
    const auto am = audio.metrics();
    const auto im = input.metrics();
    const auto sm = streamer.metrics();
    const auto dxgi = rt.device().query_dxgi_memory_budget().value_or(DxgiMemoryBudgetInfo{});
    const auto pm = query_proc_mem();

    print_us_row("Mixed Loop: Total Frame Time", frm_st);
    print_us_row("Mixed Loop: CPU Record+Submit (4T+Cmp)", cpu_st);
    print_us_row("Mixed Loop: CPU Sync Stall (ring N-3)", sync_st);
    print_us_row("Mixed Loop: Services (Input+Audio 32v)", svc_st);
    print_us_row("Mixed Loop: GPU Direct Execution", dir_st);
    print_us_row("Mixed Loop: GPU Async Compute Sim", cmp_st);

    const double p50_ms = frm_st.p50 / 1e6;
    const double p95_ms = frm_st.p95 / 1e6;
    const double p99_ms = frm_st.p99 / 1e6;
    const double p999_ms = frm_st.p999 / 1e6;
    const double low1_p99_fps = p99_ms > 0.0 ? (1000.0 / p99_ms) : 0.0;
    const double low1_mean_fps = frm_st.slowest_1pct_mean > 0.0 ? (1e9 / frm_st.slowest_1pct_mean) : 0.0;
    const double low01_p999_fps = p999_ms > 0.0 ? (1000.0 / p999_ms) : 0.0;
    const double low01_mean_fps = frm_st.slowest_01pct_mean > 0.0 ? (1e9 / frm_st.slowest_01pct_mean) : 0.0;

    std::cout << "\nMixed Full-Loop Pacing & Subsystem Counters (300 timed frames, 1080p, 4,096 simulated objects):\n"
              << std::fixed << std::setprecision(3)
              << "  Frame ms : P50=" << p50_ms << " ms | P95=" << p95_ms << " ms | P99=" << p99_ms
              << " ms | P99.9=" << p999_ms << " ms | Max=" << (frm_st.max_val / 1e6) << " ms\n"
              << std::setprecision(1)
              << "  Synth FPS: Median=" << (p50_ms > 0.0 ? 1000.0 / p50_ms : 0.0)
              << " | 1% low(P99)=" << low1_p99_fps << " / 1% low(mean)=" << low1_mean_fps
              << " | 0.1% low(P99.9)=" << low01_p999_fps << " / 0.1% low(mean)=" << low01_mean_fps
              << " (synthetic workload — NOT retail Xbox game FPS!)\n"
              << "  Audio    : quanta=" << am.quanta_mixed << ", frames=" << am.frames_mixed
              << ", underruns=" << am.buffer_underruns << ", overruns=" << am.buffer_overruns
              << ", peak=" << std::setprecision(4) << am.peak_abs_sample << "\n"
              << "  Input    : polls=" << im.total_polls << ", connected_ports=" << im.connected_ports << "\n"
              << "  Streamer : churn_requests=" << stream_churn_count << ", published=" << sm.total_published
              << ", uploaded_KiB=" << (sm.total_bytes_uploaded / 1024ULL) << "\n"
              << "  CPU Load : 2 background contention threads completed " << cpu_worker_iters.load() << " work batches\n"
              << "  Memory   : WS=" << pm.ws_mib << " MiB, PrivateCommit=" << pm.commit_mib
              << " MiB, DXGI_VRAM=" << (dxgi.local_current_usage_bytes / (1024ULL * 1024ULL)) << " MiB\n";

    (void)streamer.shutdown();
    audio.shutdown();
    pso_cache.shutdown();
    (void)rt.shutdown();
    return true;
}

}  // namespace

int main() {
    const auto& cpu = cpu_features();
    const auto& plat = platform_capabilities();

    std::cout << "Project Zero — Milestone 7 Scale, Residency, Async PSO & Contention Benchmarks\n";
    std::cout << "========================================================================================================\n";
    std::cout << "NOTE: Synthetic Project Zero workload benchmarks (DebugLayer=OFF, GBV=OFF, Release).\n";
    std::cout << "      Synthetic FPS and P99/P99.9 figures are NOT retail Xbox game performance!\n";
    std::cout << "CPU : " << cpu.brand << " (" << plat.logical_processor_count << " logical cores, AVX2="
              << (cpu.avx2 ? "yes" : "no") << ", AVX512F=" << (cpu.avx512f ? "yes" : "no") << ")\n";
    std::cout << "OS  : Windows " << plat.windows_major << "." << plat.windows_minor
              << " (Build " << plat.windows_build << "), QPC=" << MonotonicClock::frequency_hz() << " Hz\n";

    {
        D3d12DeviceConfig probe_cfg{};
        probe_cfg.enable_debug_layer = false;
        probe_cfg.enable_gpu_based_validation = false;
        probe_cfg.allow_software_warp_fallback = false;
        auto dev_r = D3d12DeviceContext::create(probe_cfg);
        if (!dev_r.has_value()) {
            std::cerr << "[FATAL] D3D12 hardware adapter unavailable: " << dev_r.error().message << "\n";
            return 1;
        }
        const auto& c = (*dev_r)->capabilities();
        std::cout << "GPU : " << c.adapter_name
                  << " (VID=0x" << std::hex << c.vendor_id << " DID=0x" << c.device_id << std::dec
                  << ", VRAM=" << (c.dedicated_vram_bytes / (1024ULL * 1024ULL)) << " MiB"
                  << ", GPU_UPLOAD=" << (c.gpu_upload_heap_supported ? "yes" : "no")
                  << ", EnhancedBarriers=" << (c.enhanced_barriers_supported ? "yes" : "no") << ")\n";
    }

    if (!run_benchmark_a_m6_parity()) {
        return 1;
    }
    if (!run_benchmark_b_high_scale_4096()) {
        return 1;
    }
    if (!run_benchmark_c_residency_and_profiles()) {
        return 1;
    }
    if (!run_benchmark_d_pso_storm()) {
        return 1;
    }
    if (!run_benchmark_e_mixed_full_loop()) {
        return 1;
    }

    std::cout << "\n[OK] All Milestone 7 scale, residency, PSO storm, and mixed contention benchmarks completed (sink="
              << g_dce_sink << ").\n";
    return 0;
}
