// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <d3d12.h>
#include <Psapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "hud_overlay_ps.hpp"
#include "hud_overlay_vs.hpp"
#include "m7_async_particle_sim_cs.hpp"
#include "m7_heavy_scene_ps.hpp"
#include "m7_heavy_scene_vs.hpp"
#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/static_tls.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/graphics/asset_streamer.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/frame_pacer.hpp"
#include "pz/graphics/frame_telemetry.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/gpu_residency.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/guest_command_stream.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/subresource_state.hpp"
#include "pz/graphics/swapchain_presenter.hpp"
#include "pz/kernel/guest_thread.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/services/audio_service.hpp"
#include "pz/services/input_service.hpp"

namespace {

using namespace pz;
using namespace pz::graphics;

struct Vec3 { float x{0}, y{0}, z{0}; };
struct SceneVertex { float px, py, pz, nx, ny, nz, u, v; };
struct alignas(16) Mat4 { std::array<float, 16> m{}; };

struct alignas(16) HeavyFrameConstants {
    Mat4 view_proj{};
    std::array<float, 4> light_dir_and_ambient{};
    std::array<float, 4> camera_pos_and_time{};
    std::array<float, 4> fog_color_and_density{};
};

struct alignas(16) ParticleSeed {
    std::array<float, 4> orbit_and_scale{};
    std::array<float, 4> color_tint{};
};

struct alignas(16) SimulatedInstance {
    Mat4 world{};
    std::array<float, 4> color_tint{};
};

struct alignas(16) SimConstants {
    std::uint32_t object_count{0};
    float time_sec{0.0f};
    float delta_time{0.016f};
    float orbit_scale{1.0f};
    std::array<float, 4> camera_pos_and_spread{};
};

struct alignas(16) HudConstants {
    std::uint32_t screen_width{2560};
    std::uint32_t screen_height{1440};
    std::uint32_t line_count{10};
    std::uint32_t chars_per_line{64};
    std::uint32_t graph_sample_count{120};
    float graph_max_ms{25.0f};
    float panel_alpha{0.84f};
    std::uint32_t char_scale{2};
};

[[nodiscard]] Vec3 norm_v3(Vec3 v) noexcept {
    const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    return (l > 1e-6f) ? Vec3{v.x / l, v.y / l, v.z / l} : Vec3{0, 1, 0};
}
[[nodiscard]] Vec3 cross_v3(Vec3 a, Vec3 b) noexcept {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
[[nodiscard]] float dot_v3(Vec3 a, Vec3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }

[[nodiscard]] Mat4 mul_mat4(const Mat4& a, const Mat4& b) noexcept {
    Mat4 r{};
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 4; ++col) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) {
                s += a.m[static_cast<std::size_t>(row * 4 + k)] *
                     b.m[static_cast<std::size_t>(k * 4 + col)];
            }
            r.m[static_cast<std::size_t>(row * 4 + col)] = s;
        }
    }
    return r;
}

[[nodiscard]] Mat4 make_look_at_lh(Vec3 eye, Vec3 target, Vec3 up) noexcept {
    const Vec3 f = norm_v3({target.x - eye.x, target.y - eye.y, target.z - eye.z});
    const Vec3 r = norm_v3(cross_v3(up, f));
    const Vec3 u = cross_v3(f, r);
    return Mat4{{
        r.x, r.y, r.z, -dot_v3(r, eye),
        u.x, u.y, u.z, -dot_v3(u, eye),
        f.x, f.y, f.z, -dot_v3(f, eye),
        0, 0, 0, 1,
    }};
}

[[nodiscard]] Mat4 make_perspective_lh(float fov_y, float aspect, float zn, float zf) noexcept {
    const float ys = 1.0f / std::tan(fov_y * 0.5f);
    const float xs = ys / (std::max)(aspect, 0.1f);
    const float q = zf / (zf - zn);
    return Mat4{{xs, 0, 0, 0, 0, ys, 0, 0, 0, 0, q, -q * zn, 0, 0, 1, 0}};
}

struct HeavyGeom {
    std::vector<SceneVertex> vertices{};
    std::vector<std::uint32_t> indices{};
    std::uint32_t floor_idx_count{0};
    std::uint32_t crystal_idx_start{0};
    std::uint32_t crystal_idx_count{0};
};

[[nodiscard]] HeavyGeom build_heavy_geom() {
    HeavyGeom g{};
    auto push_quad = [&](Vec3 p0, Vec3 p1, Vec3 p2, Vec3 p3, Vec3 n) {
        const auto base = static_cast<std::uint32_t>(g.vertices.size());
        g.vertices.push_back({p0.x, p0.y, p0.z, n.x, n.y, n.z, 0, 0});
        g.vertices.push_back({p1.x, p1.y, p1.z, n.x, n.y, n.z, 1, 0});
        g.vertices.push_back({p2.x, p2.y, p2.z, n.x, n.y, n.z, 1, 1});
        g.vertices.push_back({p3.x, p3.y, p3.z, n.x, n.y, n.z, 0, 1});
        g.indices.insert(g.indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
    };
    push_quad({-40, 0, -40}, {-40, 0, 40}, {40, 0, 40}, {40, 0, -40}, {0, 1, 0});
    g.floor_idx_count = 6;

    g.crystal_idx_start = static_cast<std::uint32_t>(g.indices.size());
    const Vec3 top{0, 1.0f, 0}, bot{0, -1.0f, 0};
    const std::array<Vec3, 4> ring{{{0.65f, 0, 0}, {0, 0, 0.65f}, {-0.65f, 0, 0}, {0, 0, -0.65f}}};
    auto add_tri = [&](Vec3 a, Vec3 b, Vec3 c) {
        const Vec3 n = norm_v3(cross_v3({b.x - a.x, b.y - a.y, b.z - a.z}, {c.x - a.x, c.y - a.y, c.z - a.z}));
        const auto base = static_cast<std::uint32_t>(g.vertices.size());
        g.vertices.push_back({a.x, a.y, a.z, n.x, n.y, n.z, 0.5f, 0.0f});
        g.vertices.push_back({b.x, b.y, b.z, n.x, n.y, n.z, 1.0f, 1.0f});
        g.vertices.push_back({c.x, c.y, c.z, n.x, n.y, n.z, 0.0f, 1.0f});
        g.indices.insert(g.indices.end(), {base, base + 1, base + 2});
    };
    for (std::size_t i = 0; i < 4; ++i) {
        add_tri(top, ring[(i + 1) % 4], ring[i]);
        add_tri(bot, ring[i], ring[(i + 1) % 4]);
    }
    g.crystal_idx_count = static_cast<std::uint32_t>(g.indices.size()) - g.crystal_idx_start;
    return g;
}

[[nodiscard]] std::vector<std::byte> make_mip_rgba8(std::uint32_t w, std::uint32_t h, std::uint16_t mips, bool grid) {
    std::size_t total = 0;
    for (std::uint16_t m = 0; m < mips; ++m) {
        total += static_cast<std::size_t>((std::max)(1u, w >> m)) * (std::max)(1u, h >> m) * 4u;
    }
    std::vector<std::byte> out(total);
    std::size_t off = 0;
    for (std::uint16_t m = 0; m < mips; ++m) {
        const std::uint32_t mw = (std::max)(1u, w >> m), mh = (std::max)(1u, h >> m);
        for (std::uint32_t y = 0; y < mh; ++y) {
            for (std::uint32_t x = 0; x < mw; ++x) {
                std::uint8_t r = 160, g = 185, b = 220;
                if (grid) {
                    const bool l = (x % (std::max)(1u, mw / 8u) < 2u) || (y % (std::max)(1u, mh / 8u) < 2u);
                    const bool t = ((x >> 4u) ^ (y >> 4u)) & 1u;
                    r = l ? 55u : (t ? 34u : 46u);
                    g = l ? 205u : (t ? 48u : 62u);
                    b = l ? 245u : (t ? 70u : 86u);
                } else {
                    const bool bnd = ((x >> 3u) ^ (y >> 3u)) & 1u;
                    r = bnd ? static_cast<std::uint8_t>(220u - m * 15u) : 95u;
                    g = bnd ? 175u : static_cast<std::uint8_t>(155u + m * 12u);
                    b = bnd ? 110u : 235u;
                }
                out[off + 0] = static_cast<std::byte>(r);
                out[off + 1] = static_cast<std::byte>(g);
                out[off + 2] = static_cast<std::byte>(b);
                out[off + 3] = std::byte{255};
                off += 4u;
            }
        }
    }
    return out;
}

struct M7AppOpts {
    bool is_series_s{false};
    std::uint32_t width{2560};
    std::uint32_t height{1440};
    bool width_set{false};
    std::uint32_t object_count{4096};
    std::uint32_t residency_cap_mib{256};
    bool cap_set{false};
    std::uint32_t pso_miss_interval{300};
    std::uint32_t stress_seconds{0};
    std::uint32_t headless_frames{60};
    bool debug_layer{false};
    std::string screenshot_out{};
    std::string telemetry_json{};
};

[[nodiscard]] bool parse_u32(std::string_view sv, std::uint32_t& out) noexcept {
    if (sv.empty()) return false;
    std::uint64_t v = 0;
    for (char c : sv) {
        if (c < '0' || c > '9') return false;
        v = v * 10ULL + static_cast<std::uint64_t>(c - '0');
        if (v > 0xFFFFFFFFULL) return false;
    }
    out = static_cast<std::uint32_t>(v);
    return true;
}

[[nodiscard]] M7AppOpts parse_m7_args(int argc, char** argv) {
    M7AppOpts o{};
    for (int i = 1; i < argc; ++i) {
        std::string_view a(argv[i]);
        auto eq = a.find('=');
        std::string_view k = (eq == std::string_view::npos) ? a : a.substr(0, eq);
        std::string_view v = (eq == std::string_view::npos) ? std::string_view{} : a.substr(eq + 1);
        auto next_val = [&]() -> std::string_view {
            if (!v.empty()) return v;
            if (i + 1 < argc) return std::string_view(argv[++i]);
            return {};
        };
        if (k == "--profile") {
            auto p = next_val();
            o.is_series_s = (p == "series_s");
        } else if (k == "--width") {
            o.width_set = parse_u32(next_val(), o.width);
        } else if (k == "--height") {
            o.width_set = parse_u32(next_val(), o.height);
        } else if (k == "--object-count") {
            (void)parse_u32(next_val(), o.object_count);
        } else if (k == "--residency-cap-mib") {
            o.cap_set = parse_u32(next_val(), o.residency_cap_mib);
        } else if (k == "--pso-miss-interval") {
            (void)parse_u32(next_val(), o.pso_miss_interval);
        } else if (k == "--stress-seconds") {
            (void)parse_u32(next_val(), o.stress_seconds);
        } else if (k == "--headless-frames") {
            (void)parse_u32(next_val(), o.headless_frames);
        } else if (k == "--debug-layer") {
            o.debug_layer = (next_val() != "0");
        } else if (k == "--screenshot-out") {
            o.screenshot_out = std::string(next_val());
        } else if (k == "--telemetry-json") {
            o.telemetry_json = std::string(next_val());
        }
    }
    if (!o.width_set && o.is_series_s) {
        o.width = 1920;
        o.height = 1080;
    }
    if (!o.cap_set) {
        o.residency_cap_mib = o.is_series_s ? 96u : 192u;
    }
    o.object_count = std::clamp(o.object_count, 256u, 4096u);
    return o;
}

struct M7MinuteSample {
    std::uint32_t minute{0};
    double elapsed_sec{0.0};
    std::uint64_t frames{0};
    double fps{0.0};
    double p99_ms{0.0};
    std::uint64_t working_set_bytes{0};
    std::uint64_t vram_usage_bytes{0};
    std::uint64_t resident_heap_bytes{0};
    std::uint64_t evicted_heap_bytes{0};
    std::uint64_t evictions{0};
    std::uint64_t make_residents{0};
    std::uint64_t pso_compiles{0};
    std::uint64_t active_resources{0};
    std::uint64_t audio_quanta{0};
};

[[nodiscard]] std::uint64_t query_working_set_bytes() noexcept {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)) != FALSE) {
        return static_cast<std::uint64_t>(pmc.WorkingSetSize);
    }
    return 0ULL;
}

struct M7ServicesBridge {
    services::InputService* input{nullptr};
    services::AudioService* audio{nullptr};
    std::uint64_t guest_ticks{0};
};
M7ServicesBridge* g_m7_bridge = nullptr;

extern "C" std::uint64_t m7_app_poll_gamepad(std::uint32_t port, void* out_snap) {
    if (g_m7_bridge == nullptr || g_m7_bridge->input == nullptr || out_snap == nullptr) return 1ULL;
    auto r = g_m7_bridge->input->poll_port(port);
    if (!r.has_value()) return 2ULL;
    std::memcpy(out_snap, &(*r), sizeof(services::GamepadSnapshot));
    return 0ULL;
}
extern "C" std::uint64_t m7_app_submit_audio(
    std::uint32_t voice_id, const float* samples, std::uint32_t frames, float gain) {
    if (g_m7_bridge == nullptr || g_m7_bridge->audio == nullptr || samples == nullptr) return 1ULL;
    auto r = g_m7_bridge->audio->submit_voice_f32(
        voice_id, std::span<const float>{samples, static_cast<std::size_t>(frames) * 2u},
        services::AudioVoiceParams{.gain = gain, .pan = 0.0f});
    return r.has_value() ? 0ULL : 2ULL;
}
extern "C" void m7_app_report_checksum(std::uint32_t, std::uint64_t, std::uint64_t) {
    if (g_m7_bridge != nullptr) ++g_m7_bridge->guest_ticks;
}

}  // namespace

int main(int argc, char** argv) {
    const M7AppOpts opts = parse_m7_args(argc, argv);
    exec::StaticTlsSlotBank::instance().set_donor_search_directory(PZ_TLS_DONOR_DIR);

    const auto sandbox_root = std::filesystem::temp_directory_path() / "pz_m7_heavy_app_sandbox";
    std::error_code ec;
    std::filesystem::remove_all(sandbox_root, ec);
    std::filesystem::create_directories(sandbox_root, ec);

    const auto floor_tex = make_mip_rgba8(256, 256, 5, true);
    const auto crystal_tex = make_mip_rgba8(256, 256, 5, false);

    const auto budget_cfg = opts.is_series_s
        ? memory::MemoryBudgetConfig::series_s_pressure_profile()
        : memory::MemoryBudgetConfig::series_x_pressure_profile();
    memory::MemoryBudgetTracker kbudget{budget_cfg};
    memory::PhysicalMemoryManager kphys{kbudget};
    memory::GuestVaConfig kva_cfg{};
    kva_cfg.aperture_size = memory::binary_mib(64);
    kva_cfg.mode = memory::AddressingMode::DirectIdentity;
    kva_cfg.partition_count = 4;
    auto kva = *memory::GuestVaManager::create(kva_cfg, kbudget, kphys);
    exec::UnwindRegistry kunwind{};
    exec::ModuleLoader kloader{*kva, kphys, kunwind};
    exec::ExecutionEngine kengine{kloader, *kva};

    kernel::KernelRuntimeConfig kcfg{};
    kcfg.sandbox_root = sandbox_root;
    auto krt = *kernel::KernelRuntime::create(kcfg, *kva, kloader, kengine);

    auto input_svc = *services::InputService::create(services::InputServiceConfig{
        .backend = services::InputBackendMode::SyntheticScripted,
    });
    auto audio_svc = *services::AudioService::create(services::AudioServiceConfig{
        .backend = services::AudioBackendMode::NullDeterministic,
        .quantum_frames = 256,
    });
    M7ServicesBridge svc_bridge{input_svc.get(), audio_svc.get(), 0ULL};
    g_m7_bridge = &svc_bridge;

    GraphicsRuntimeConfig gcfg{};
    gcfg.device.enable_debug_layer = opts.debug_layer;
    gcfg.device.enable_gpu_based_validation = opts.debug_layer;
    gcfg.memory.default_placed_heap_size_bytes = 16ULL * 1024ULL * 1024ULL;
    gcfg.descriptors.cpu_cbv_srv_uav_capacity = 16384u;
    gcfg.descriptors.gpu_cbv_srv_uav_ring_capacity = 16384u;
    auto rt = *GraphicsRuntime::create(gcfg);
    (void)rt->command_pool().prewarm_contexts(GpuQueueType::Direct, 4);

    auto cache = *PipelineCache::create(rt->device(), rt->retirement(), 2);

    // Multi-heap residency setup
    std::vector<GpuResourceId> scale_dummy_bufs;
    scale_dummy_bufs.reserve(opts.object_count);
    for (std::uint32_t i = 0; i < opts.object_count; ++i) {
        const std::uint64_t sz = (i < 10) ? (4ULL * 1024ULL * 1024ULL) : 256ULL;
        scale_dummy_bufs.push_back(*rt->gpu_memory().create_buffer(GpuBufferDesc{
            .size = core::ByteSize{sz},
            .use_placed_suballocation = true,
        }));
    }

    auto res_mgr = *GpuResidencyManager::create(
        rt->device(), rt->gpu_memory(), rt->timelines(),
        GpuResidencyConfig{.soft_residency_budget_bytes = static_cast<std::uint64_t>(opts.residency_cap_mib) * 1024ULL * 1024ULL});
    const auto all_heaps = rt->gpu_memory().active_placed_heaps();
    for (std::size_t i = 0; i < all_heaps.size(); ++i) {
        const auto prio = (i == 0) ? ResidencyPriority::CriticalPinned : ResidencyPriority::Low;
        (void)res_mgr->register_heap(all_heaps[i], 16ULL * 1024ULL * 1024ULL, prio);
    }

    auto streamer = *AssetStreamer::create(
        rt->device(), rt->gpu_memory(), rt->descriptors(),
        rt->copy_queue(), rt->direct_queue(), rt->command_pool(), rt->retirement(),
        &krt->async_io(), kva.get(), &kphys,
        AssetStreamerConfig{.max_staging_bytes = 8ULL * 1024ULL * 1024ULL, .max_uploads_per_pump = 4});

    auto swapchain = *SwapchainPresenter::create(
        rt->device(), rt->direct_queue(), rt->descriptors(),
        SwapchainConfig{
            .width = opts.width, .height = opts.height, .buffer_count = 3,
            .max_frame_latency = 2, .vsync = false, .create_visible_window = false,
        });
    auto pacer = *FramePacer::create(FramePacerConfig{.frames_in_flight = 2, .target_fps = 0});
    FrameTelemetryCollector telemetry(FrameTelemetryConfig{.ring_capacity = 2048, .enabled = true});

    // Load freestanding static-TLS guest payload
    exec::HostImportRegistry imports{};
    (void)imports.register_typed("pz_guest_imports.dll", "pz_guest_poll_gamepad", &m7_app_poll_gamepad);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_guest_submit_audio_frames", &m7_app_submit_audio);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_k_report_checksum", &m7_app_report_checksum);
    exec::ModuleHandle guest_mod{};
    core::GuestVirtAddr guest_entry{0};
    memory::PhysicalAllocationId guest_backing{};
    memory::VaHandle guest_va{};
    void* guest_mem = nullptr;
    const auto payload_path = std::filesystem::path(PZ_PAYLOAD_DIR) / "payload_m7_heavy_workload.dll";
    if (std::filesystem::exists(payload_path)) {
        std::ifstream mf(payload_path, std::ios::binary | std::ios::ate);
        std::vector<std::byte> bytes(static_cast<std::size_t>(mf.tellg()));
        mf.seekg(0);
        mf.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (auto mr = kloader.load_module(bytes, imports); mr.has_value()) {
            guest_mod = *mr;
            guest_entry = *kloader.resolve_export(guest_mod, "pz_m7_heavy_worker_tick");
            guest_backing = *kphys.allocate({.size = memory::binary_kib(64), .max_access = platform::vm::PageAccess::ReadWrite});
            guest_va = *kva->reserve({memory::binary_kib(64), core::GuestVirtAddr{0}, 0});
            (void)kva->map_physical(guest_va, core::ByteSize{0}, memory::binary_kib(64), guest_backing, core::ByteSize{0}, platform::vm::PageAccess::ReadWrite);
            guest_mem = kva->query_allocation(guest_va)->host_base.as_ptr();
        }
    }

    // Build Root Signatures & PSOs
    RootSignatureDesc sim_rs_desc{};
    sim_rs_desc.allow_input_assembler = false;
    sim_rs_desc.params.push_back({.kind = RootParamKind::Constants32Bit, .shader_register = 0, .count = 8});
    sim_rs_desc.params.push_back({.kind = RootParamKind::DescriptorTableSrv, .shader_register = 0, .count = 1});
    sim_rs_desc.params.push_back({.kind = RootParamKind::DescriptorTableUav, .shader_register = 0, .count = 1});
    const auto sim_rs = *cache->create_root_signature(sim_rs_desc);
    const auto sim_pso = *cache->get_or_create_compute({
        .root_signature = sim_rs, .cs_dxil = std::as_bytes(std::span{kM7AsyncParticleSimCsDxil}),
    });

    RootSignatureDesc scene_rs_desc{};
    scene_rs_desc.allow_input_assembler = true;
    scene_rs_desc.params.push_back({.kind = RootParamKind::Cbv, .shader_register = 0});
    scene_rs_desc.params.push_back({.kind = RootParamKind::Constants32Bit, .shader_register = 1, .count = 4});
    scene_rs_desc.params.push_back({.kind = RootParamKind::DescriptorTableSrv, .shader_register = 0, .count = 1});
    scene_rs_desc.params.push_back({.kind = RootParamKind::DescriptorTableSrv, .shader_register = 1, .count = 1});
    scene_rs_desc.static_samplers.push_back({.shader_register = 0, .linear_filter = true, .anisotropic = true, .max_anisotropy = 8});
    const auto scene_rs = *cache->create_root_signature(scene_rs_desc);

    GraphicsPipelineDesc scene_pso_desc{};
    scene_pso_desc.root_signature = scene_rs;
    scene_pso_desc.vs_dxil = std::as_bytes(std::span{kM7HeavySceneVsDxil});
    scene_pso_desc.ps_dxil = std::as_bytes(std::span{kM7HeavyScenePsDxil});
    scene_pso_desc.input_layout = {
        {"POSITION", 0, 6u, 0, 0u}, {"NORMAL", 0, 6u, 0, 12u}, {"TEXCOORD", 0, 16u, 0, 24u},
    };
    scene_pso_desc.num_render_targets = 1;
    scene_pso_desc.rtv_formats[0] = 28u;
    scene_pso_desc.dsv_format = 40u;
    scene_pso_desc.depth_enable = true;
    scene_pso_desc.depth_write = true;
    const auto fallback_pso = *cache->get_or_create_graphics(scene_pso_desc);

    RootSignatureDesc hud_rs_desc{};
    hud_rs_desc.allow_input_assembler = false;
    hud_rs_desc.params.push_back({.kind = RootParamKind::Constants32Bit, .shader_register = 0, .count = 8});
    hud_rs_desc.params.push_back({.kind = RootParamKind::DescriptorTableSrv, .shader_register = 0, .count = 1});
    hud_rs_desc.params.push_back({.kind = RootParamKind::DescriptorTableSrv, .shader_register = 1, .count = 1});
    const auto hud_rs = *cache->create_root_signature(hud_rs_desc);
    const auto hud_pso = *cache->get_or_create_graphics({
        .root_signature = hud_rs,
        .vs_dxil = std::as_bytes(std::span{kHudOverlayVsDxil}),
        .ps_dxil = std::as_bytes(std::span{kHudOverlayPsDxil}),
        .rtv_formats = {28u, 0, 0, 0, 0, 0, 0, 0},
        .num_render_targets = 1,
        .dsv_format = 0u,
        .depth_enable = false,
        .depth_write = false,
        .blend_enable = true,
        .cull_mode = 1u,
    });

    const HeavyGeom geom = build_heavy_geom();
    const std::uint64_t vb_bytes = geom.vertices.size() * sizeof(SceneVertex);
    const std::uint64_t ib_bytes = geom.indices.size() * sizeof(std::uint32_t);
    auto vb_res = *rt->gpu_memory().create_buffer({.size = core::ByteSize{vb_bytes}, .use_placed_suballocation = false});
    auto ib_res = *rt->gpu_memory().create_buffer({.size = core::ByteSize{ib_bytes}, .use_placed_suballocation = false});
    auto seeds_buf = *rt->gpu_memory().create_buffer({.size = core::ByteSize{opts.object_count * sizeof(ParticleSeed)}, .use_placed_suballocation = false});
    auto sim_inst_buf = *rt->gpu_memory().create_buffer({
        .size = core::ByteSize{(opts.object_count + 1u) * sizeof(SimulatedInstance)},
        .allow_uav = true,
        .use_placed_suballocation = false,
    });
    auto floor_inst_buf = *rt->gpu_memory().create_buffer({
        .size = core::ByteSize{sizeof(SimulatedInstance)},
        .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false,
    });
    auto frame_cb_upload = *rt->gpu_memory().create_buffer({
        .size = core::ByteSize{256ULL * 4ULL},
        .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false,
    });
    auto hud_text_upload = *rt->gpu_memory().create_buffer({
        .size = core::ByteSize{1024}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false,
    });
    auto hud_graph_upload = *rt->gpu_memory().create_buffer({
        .size = core::ByteSize{512}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false,
    });

    {
        std::vector<ParticleSeed> seeds(opts.object_count);
        for (std::uint32_t i = 0; i < opts.object_count; ++i) {
            const float f = static_cast<float>(i) / static_cast<float>(opts.object_count);
            seeds[i].orbit_and_scale = {f * 6.2831853f * 12.0f, 1.2f + static_cast<float>(i % 9u) * 0.45f, 0.25f + (i % 7u) * 0.05f, 0.22f + (i % 4u) * 0.06f};
            seeds[i].color_tint = {0.3f + 0.6f * std::sin(f * 12.0f), 0.5f + 0.4f * std::cos(f * 8.0f), 0.92f, f};
        }
        auto vb_up = *rt->gpu_memory().create_buffer({.size = core::ByteSize{vb_bytes}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false});
        auto ib_up = *rt->gpu_memory().create_buffer({.size = core::ByteSize{ib_bytes}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false});
        auto sd_up = *rt->gpu_memory().create_buffer({.size = core::ByteSize{opts.object_count * sizeof(ParticleSeed)}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false});
        std::memcpy(rt->gpu_memory().query_resource(vb_up)->mapped_cpu_ptr, geom.vertices.data(), vb_bytes);
        std::memcpy(rt->gpu_memory().query_resource(ib_up)->mapped_cpu_ptr, geom.indices.data(), ib_bytes);
        std::memcpy(rt->gpu_memory().query_resource(sd_up)->mapped_cpu_ptr, seeds.data(), opts.object_count * sizeof(ParticleSeed));
        auto lease = *rt->command_pool().acquire_context(GpuQueueType::Copy);
        lease.recorder().copy_buffer_region(rt->gpu_memory().native_resource(vb_res), 0, rt->gpu_memory().native_resource(vb_up), 0, vb_bytes);
        lease.recorder().copy_buffer_region(rt->gpu_memory().native_resource(ib_res), 0, rt->gpu_memory().native_resource(ib_up), 0, ib_bytes);
        lease.recorder().copy_buffer_region(rt->gpu_memory().native_resource(seeds_buf), 0, rt->gpu_memory().native_resource(sd_up), 0, opts.object_count * sizeof(ParticleSeed));
        auto tk = *rt->command_pool().submit_and_recycle(std::move(lease), rt->copy_queue());
        (void)rt->copy_queue().wait_for_epoch_cpu(tk.epoch);
        const std::array<memory::FenceDependency, 1> d{{rt->copy_queue().domain_id(), tk.epoch}};
        (void)rt->gpu_memory().retire_resource(vb_up, d);
        (void)rt->gpu_memory().retire_resource(ib_up, d);
        (void)rt->gpu_memory().retire_resource(sd_up, d);
    }

    auto scene_rt = *rt->gpu_memory().create_texture_2d({.width = opts.width, .height = opts.height, .dxgi_format = 28u, .allow_render_target = true});
    auto scene_dsv_tex = *rt->gpu_memory().create_texture_2d({.width = opts.width, .height = opts.height, .dxgi_format = 40u, .allow_depth_stencil = true});
    const auto scene_rtv = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Rtv);
    (void)rt->descriptors().create_rtv(scene_rtv, rt->gpu_memory().native_resource(scene_rt));
    const auto scene_dsv = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Dsv);
    (void)rt->descriptors().create_dsv(scene_dsv, rt->gpu_memory().native_resource(scene_dsv_tex));

    auto make_srv = [&](GpuResourceId r, UINT cnt, UINT stride) {
        auto h = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Buffer = {.NumElements = cnt, .StructureByteStride = stride};
        (void)rt->descriptors().create_buffer_srv(h, rt->gpu_memory().native_resource(r), d);
        return h;
    };
    auto make_uav = [&](GpuResourceId r, UINT cnt, UINT stride) {
        auto h = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        d.Buffer = {.NumElements = cnt, .StructureByteStride = stride};
        (void)rt->descriptors().create_buffer_uav(h, rt->gpu_memory().native_resource(r), d);
        return h;
    };

    const auto seeds_srv = make_srv(seeds_buf, opts.object_count, sizeof(ParticleSeed));
    const auto sim_inst_srv = make_srv(sim_inst_buf, opts.object_count, sizeof(SimulatedInstance));
    const auto sim_inst_uav = make_uav(sim_inst_buf, opts.object_count, sizeof(SimulatedInstance));
    const auto floor_inst_srv = make_srv(floor_inst_buf, 1u, sizeof(SimulatedInstance));
    const auto hud_text_srv = make_srv(hud_text_upload, 256u, 4u);
    const auto hud_graph_srv = make_srv(hud_graph_upload, 120u, 4u);

    auto floor_asset = *streamer->request_texture_stream({
        .width = 256, .height = 256, .mip_levels = 5, .priority = StreamPriority::High, .inline_payload = floor_tex,
    });
    auto crystal_asset = *streamer->request_texture_stream({
        .width = 256, .height = 256, .mip_levels = 5, .priority = StreamPriority::Normal, .inline_payload = crystal_tex,
    });

    const auto vb_info = *rt->gpu_memory().query_resource(vb_res);
    const auto ib_info = *rt->gpu_memory().query_resource(ib_res);
    const auto fcb_info = *rt->gpu_memory().query_resource(frame_cb_upload);
    const auto floor_inst_info = *rt->gpu_memory().query_resource(floor_inst_buf);
    const auto hud_text_info = *rt->gpu_memory().query_resource(hud_text_upload);
    const auto hud_graph_info = *rt->gpu_memory().query_resource(hud_graph_upload);

    std::array<float, 120> ft_ring{};
    std::vector<float> audio_mix_buf(256u * 2u, 0.0f);
    std::uint64_t prev_dir_epoch = 0;
    std::vector<std::uint64_t> pending_pso_jobs{};
    PipelineHandle active_pso = fallback_pso;
    std::uint64_t frame_idx = 0, error_count = 0, device_lost_count = 0;
    const auto start_wall = std::chrono::steady_clock::now();
    auto last_min_wall = start_wall;
    auto last_guest_wall = start_wall;
    std::uint32_t next_min = 1;
    std::vector<M7MinuteSample> minute_series{};

    minute_series.push_back({0, 0.0, 0, 0.0, 0.0, query_working_set_bytes(),
        rt->device().query_dxgi_memory_budget()->local_current_usage_bytes,
        res_mgr->metrics().resident_heap_bytes, res_mgr->metrics().evicted_heap_bytes,
        0, 0, 0, rt->gpu_memory().active_resource_count(), 0});

    FrameDistributionStats cached_stats{};
    PipelineCacheMetrics cached_pm{};
    AssetStreamerMetrics cached_sm{};
    GpuResidencyMetrics cached_rm{};
    services::AudioServiceMetrics cached_am{};
    DxgiMemoryBudgetInfo cached_vram{};
    std::uint64_t cached_ws = 0;
    bool screenshot_saved = false;

    while (swapchain->pump_window_messages()) {
        const auto now_wall = std::chrono::steady_clock::now();
        const double elapsed_sec = std::chrono::duration<double>(now_wall - start_wall).count();
        if (opts.stress_seconds > 0) {
            if (elapsed_sec >= static_cast<double>(opts.stress_seconds)) break;
        } else if (frame_idx >= opts.headless_frames) {
            break;
        }

        if (frame_idx == 0) pacer->set_phase(PacingPhase::Loading);
        else if (frame_idx == 10) pacer->set_phase(PacingPhase::Warmup);
        else if (frame_idx == 30) pacer->set_phase(PacingPhase::SteadyState);

        input_svc->advance_synthetic_clock(elapsed_sec);
        const auto snap = *input_svc->poll_port(0);

        // Periodic residency LRU churn + streaming churn
        if (all_heaps.size() >= 2) {
            const std::size_t active_heap_idx = 1u + (static_cast<std::size_t>(frame_idx / 120ULL) % (all_heaps.size() - 1u));
            const std::array<GpuHeapId, 2> req{all_heaps[0], all_heaps[active_heap_idx]};
            (void)res_mgr->ensure_resident(req, frame_idx);
        }
        if (opts.stress_seconds > 0 && frame_idx > 0 && (frame_idx % 600ULL) == 0ULL) {
            (void)streamer->evict_asset(crystal_asset);
            if (auto r = streamer->request_texture_stream({.width = 256, .height = 256, .mip_levels = 5, .inline_payload = crystal_tex}); r.has_value()) {
                crystal_asset = *r;
            }
        }

        // Periodic async PSO permutation wave (64 distinct PSOs)
        if (opts.pso_miss_interval > 0 && frame_idx > 0 && (frame_idx % opts.pso_miss_interval) == 0ULL && pending_pso_jobs.empty()) {
            for (int p = 0; p < 64; ++p) {
                GraphicsPipelineDesc pd = scene_pso_desc;
                pd.wireframe = ((p & 1) != 0);
                pd.blend_enable = ((p & 2) != 0);
                pd.depth_enable = ((p & 4) != 0);
                pd.depth_write = ((p & 8) != 0);
                pd.dsv_format = pd.depth_enable ? 40u : 0u;
                pd.cull_mode = static_cast<std::uint32_t>(1 + ((p >> 4) % 3));
                pd.rtv_formats[0] = ((p >> 4) == 3) ? 29u : 28u;
                if (auto j = cache->compile_graphics_async(pd); j.has_value()) {
                    pending_pso_jobs.push_back(*j);
                }
            }
        }
        std::uint32_t fallback_draws = 0;
        if (!pending_pso_jobs.empty()) {
            std::vector<std::uint64_t> still;
            for (const auto jid : pending_pso_jobs) {
                PipelineHandle h{};
                if (cache->poll_async_compile(jid, h) == AsyncCompileStatus::Pending) {
                    still.push_back(jid);
                }
            }
            if (!still.empty()) {
                cache->record_fallback_substitution();
                fallback_draws = 1;
            }
            pending_pso_jobs = std::move(still);
        }

        const auto begin_res = pacer->begin_frame(rt->direct_queue(), swapchain.get());
        if (!begin_res.has_value()) {
            std::cerr << "[m7_app] begin_frame failed: " << begin_res.error().message << "\n";
            ++error_count;
            break;
        }
        (void)rt->compute_queue().poll_completed_epoch();
        (void)rt->retirement().poll();
        if (prev_dir_epoch > 0) {
            (void)rt->compute_queue().wait_for_queue(rt->direct_queue(), prev_dir_epoch);
        }
        (void)streamer->pump();

        // Throttled static-TLS guest worker + audio quantum mix
        if ((frame_idx == 0 || std::chrono::duration<double>(now_wall - last_guest_wall).count() >= 1.0) &&
            guest_mod.is_valid() && guest_mem != nullptr) {
            last_guest_wall = now_wall;
            struct PzM7Args { std::uint32_t w, f, af, sa; std::uint64_t gp; };
            auto* ga = static_cast<PzM7Args*>(guest_mem);
            *ga = {static_cast<std::uint32_t>(frame_idx & 3ULL), static_cast<std::uint32_t>(frame_idx), 256u, 1u,
                   reinterpret_cast<std::uintptr_t>(static_cast<std::byte*>(guest_mem) + 1024u)};
            kernel::GuestThreadDesc td{.module = guest_mod, .entry_point = guest_entry, .arg0 = reinterpret_cast<std::uintptr_t>(ga)};
            if (auto thr = krt->threads().create_thread(td); thr.has_value()) {
                (void)krt->threads().join_thread(thr->first, core::Duration{5'000'000'000ULL});
                (void)krt->handles().close(thr->first);
            }
            (void)audio_svc->mix_next_quantum(audio_mix_buf);
        }

        // Async Compute Queue Simulation
        const float t_sec = static_cast<float>(frame_idx) * 0.016f;
        const float orbit_a = t_sec * 0.30f + snap.thumb_lx * 0.4f;
        const Vec3 eye{std::cos(orbit_a) * 26.0f, 11.0f + 2.0f * std::sin(t_sec * 0.4f), std::sin(orbit_a) * 26.0f};
        const std::array<memory::FenceDependency, 1> dep_cmp{{rt->compute_queue().domain_id(), rt->compute_queue().last_submitted_epoch() + 1ULL}};

        auto cmp_lease_res = rt->command_pool().acquire_context(GpuQueueType::Compute);
        if (!cmp_lease_res.has_value()) {
            std::cerr << "[m7_app] acquire Compute context failed: " << cmp_lease_res.error().message << "\n";
            ++error_count;
            break;
        }
        auto cmp_lease = std::move(*cmp_lease_res);
        auto& crec = cmp_lease.recorder();
        ID3D12DescriptorHeap* heap_ptr = rt->descriptors().native_shader_visible_cbv_srv_uav_heap();
        crec.set_descriptor_heaps({&heap_ptr, 1});
        crec.transition_resource(rt->gpu_memory().native_resource(sim_inst_buf), GpuResourceState::Common, GpuResourceState::UnorderedAccess);
        const auto sim_srv_tbl_res = rt->descriptors().publish_transient_table(DescriptorHeapKind::CbvSrvUav, {&seeds_srv, 1}, dep_cmp);
        const auto sim_uav_tbl_res = rt->descriptors().publish_transient_table(DescriptorHeapKind::CbvSrvUav, {&sim_inst_uav, 1}, dep_cmp);
        if (!sim_srv_tbl_res.has_value() || !sim_uav_tbl_res.has_value()) {
            std::cerr << "[m7_app] Compute publish_transient_table failed\n";
            ++error_count;
            break;
        }
        const auto sim_srv_tbl = *sim_srv_tbl_res;
        const auto sim_uav_tbl = *sim_uav_tbl_res;
        crec.set_compute_pipeline(cache->native_root_signature(sim_rs), cache->native_pipeline(sim_pso));
        SimConstants scb{opts.object_count, t_sec, 0.016f, 1.0f, {eye.x, eye.y, eye.z, 1.8f}};
        crec.set_compute_root_32bit_constants(0, 8, &scb);
        crec.set_compute_root_descriptor_table(1, D3D12_GPU_DESCRIPTOR_HANDLE{sim_srv_tbl.gpu_handle_ptr});
        crec.set_compute_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{sim_uav_tbl.gpu_handle_ptr});
        crec.dispatch((opts.object_count + 127u) / 128u, 1u, 1u);
        crec.transition_resource(rt->gpu_memory().native_resource(sim_inst_buf), GpuResourceState::UnorderedAccess, GpuResourceState::Common);
        const auto cmp_ticket_res = rt->command_pool().submit_and_recycle(std::move(cmp_lease), rt->compute_queue());
        if (!cmp_ticket_res.has_value()) {
            std::cerr << "[m7_app] Compute submit failed: " << cmp_ticket_res.error().message << "\n";
            ++error_count;
            break;
        }
        (void)rt->direct_queue().wait_for_queue(rt->compute_queue(), cmp_ticket_res->epoch);

        // Update HUD cache periodically (and on every minute-series boundary)
        const bool minute_due = std::chrono::duration<double>(now_wall - last_min_wall).count() >= 60.0;
        if (frame_idx == 0 || (frame_idx % 30ULL) == 0ULL || minute_due || (!screenshot_saved && !opts.screenshot_out.empty() && frame_idx >= 40)) {
            cached_stats = pacer->compute_stats(PacingPhase::SteadyState);
            cached_pm = cache->metrics();
            cached_sm = streamer->metrics();
            cached_rm = res_mgr->metrics();
            cached_am = audio_svc->metrics();
            cached_vram = *rt->device().query_dxgi_memory_budget();
            cached_ws = query_working_set_bytes();

            std::array<std::string, 10> lines{};
            char buf[128]{};
            std::snprintf(buf, sizeof(buf), "PROJECT ZERO v0.7.0 - M7 SCALE (%s)", opts.is_series_s ? "SERIES S 7.6GB" : "SERIES X 13.5GB");
            lines[0] = buf;
            std::snprintf(buf, sizeof(buf), "RES: %ux%u | Objects: %u | Cap: %u MiB", opts.width, opts.height, opts.object_count, opts.residency_cap_mib);
            lines[1] = buf;
            std::snprintf(buf, sizeof(buf), "FPS: %.1f | Frame: %.2f ms (N=%llu)", cached_stats.mean_fps, cached_stats.mean_ms, static_cast<unsigned long long>(frame_idx + 1));
            lines[2] = buf;
            std::snprintf(buf, sizeof(buf), "P95: %.2f | P99: %.2f | P99.9: %.2f ms", cached_stats.p95_ms, cached_stats.p99_ms, cached_stats.p99_9_ms);
            lines[3] = buf;
            std::snprintf(buf, sizeof(buf), "1%% Low: %.1f | 0.1%% Low: %.1f FPS", cached_stats.low_1pct_fps_percentile, cached_stats.low_0_1pct_fps_percentile);
            lines[4] = buf;
            std::snprintf(buf, sizeof(buf), "Residency: %llu MiB | Evict: %llu | MakeRes: %llu",
                static_cast<unsigned long long>(cached_rm.resident_heap_bytes / (1024ULL * 1024ULL)),
                static_cast<unsigned long long>(cached_rm.eviction_count),
                static_cast<unsigned long long>(cached_rm.make_resident_count));
            lines[5] = buf;
            std::snprintf(buf, sizeof(buf), "PSO Async Done: %llu | Pending: %llu | Fallback: %llu",
                static_cast<unsigned long long>(cached_pm.async_jobs_completed),
                static_cast<unsigned long long>(cached_pm.async_jobs_pending),
                static_cast<unsigned long long>(cached_pm.fallback_substitutions));
            lines[6] = buf;
            std::snprintf(buf, sizeof(buf), "Stream Pub: %llu | Evict: %llu | ActiveRes: %zu",
                static_cast<unsigned long long>(cached_sm.total_published),
                static_cast<unsigned long long>(cached_sm.total_evicted),
                rt->gpu_memory().active_resource_count());
            lines[7] = buf;
            std::snprintf(buf, sizeof(buf), "Audio Quanta: %llu | GuestTicks: %llu | InPolls: %llu",
                static_cast<unsigned long long>(cached_am.quanta_mixed),
                static_cast<unsigned long long>(svc_bridge.guest_ticks),
                static_cast<unsigned long long>(input_svc->metrics().total_polls));
            lines[8] = buf;
            std::snprintf(buf, sizeof(buf), "VRAM: %llu/%llu MiB | WS: %llu MiB",
                static_cast<unsigned long long>(cached_vram.local_current_usage_bytes / (1024ULL * 1024ULL)),
                static_cast<unsigned long long>(cached_vram.local_budget_bytes / (1024ULL * 1024ULL)),
                static_cast<unsigned long long>(cached_ws / (1024ULL * 1024ULL)));
            lines[9] = buf;
            auto* hc = reinterpret_cast<std::uint8_t*>(hud_text_info.mapped_cpu_ptr);
            std::memset(hc, ' ', 640);
            for (std::size_t li = 0; li < 10; ++li) {
                std::memcpy(hc + li * 64, lines[li].data(), (std::min)(lines[li].size(), std::size_t{64}));
            }
        }
        std::memcpy(hud_graph_info.mapped_cpu_ptr, ft_ring.data(), ft_ring.size() * sizeof(float));

        // Direct Queue Rasterization + HUD + Present
        HeavyFrameConstants fcb{};
        fcb.view_proj = mul_mat4(make_perspective_lh(0.95f, static_cast<float>(opts.width) / static_cast<float>(opts.height), 0.1f, 200.0f),
            make_look_at_lh(eye, {0, 2.5f, 0}, {0, 1, 0}));
        fcb.light_dir_and_ambient = {0.5f, 0.8f, 0.35f, 0.45f};
        fcb.camera_pos_and_time = {eye.x, eye.y, eye.z, t_sec};
        fcb.fog_color_and_density = {0.04f, 0.06f, 0.12f, 0.012f};
        const std::size_t cb_slot = static_cast<std::size_t>(frame_idx % 4ULL);
        std::memcpy(fcb_info.mapped_cpu_ptr + cb_slot * 256ULL, &fcb, sizeof(fcb));
        auto* fl_inst = reinterpret_cast<SimulatedInstance*>(floor_inst_info.mapped_cpu_ptr);
        fl_inst->world = Mat4{{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}};
        fl_inst->color_tint = {0.85f, 0.92f, 1.0f, 1.0f};

        const auto bb_res = swapchain->acquire_back_buffer();
        auto dir_lease_res = rt->command_pool().acquire_context(GpuQueueType::Direct, true, true);
        if (!bb_res.has_value() || !dir_lease_res.has_value()) {
            std::cerr << "[m7_app] acquire_back_buffer / acquire Direct context failed\n";
            ++error_count;
            break;
        }
        const auto bb = *bb_res;
        auto dir_lease = std::move(*dir_lease_res);
        auto& rec = dir_lease.recorder();
        rec.set_descriptor_heaps({&heap_ptr, 1});
        rec.transition_resource(rt->gpu_memory().native_resource(sim_inst_buf), GpuResourceState::Common, GpuResourceState::NonPixelShaderResource);

        const auto rtv_d3d = *rt->descriptors().resolve_cpu_handle(scene_rtv);
        const auto dsv_d3d = *rt->descriptors().resolve_cpu_handle(scene_dsv);
        const std::array<float, 4> clear_col{0.04f, 0.06f, 0.12f, 1.0f};
        rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_d3d, 1}, &dsv_d3d);
        rec.clear_render_target(rtv_d3d, clear_col.data());
        rec.clear_depth_stencil(dsv_d3d, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0);
        rec.set_viewport_and_scissor({0, 0, static_cast<float>(opts.width), static_cast<float>(opts.height), 0, 1},
            {0, 0, static_cast<LONG>(opts.width), static_cast<LONG>(opts.height)});

        D3D12_VERTEX_BUFFER_VIEW vbv{vb_info.gpu_va, static_cast<UINT>(vb_bytes), sizeof(SceneVertex)};
        D3D12_INDEX_BUFFER_VIEW ibv{ib_info.gpu_va, static_cast<UINT>(ib_bytes), DXGI_FORMAT_R32_UINT};
        rec.set_vertex_buffers(0, std::span<const D3D12_VERTEX_BUFFER_VIEW>{&vbv, 1});
        rec.set_index_buffer(&ibv);

        const PipelineHandle pso_to_bind = (fallback_draws > 0) ? fallback_pso : active_pso;
        rec.set_graphics_pipeline(cache->native_root_signature(scene_rs), cache->native_pipeline(pso_to_bind));
        rec.set_graphics_root_cbv(0, fcb_info.gpu_va + cb_slot * 256ULL);

        const std::array<memory::FenceDependency, 1> dep_dir{{rt->direct_queue().domain_id(), rt->direct_queue().last_submitted_epoch() + 1ULL}};
        const auto fl_srv_tbl_res = rt->descriptors().publish_transient_table(DescriptorHeapKind::CbvSrvUav, {&floor_inst_srv, 1}, dep_dir);
        const auto sim_gfx_tbl_res = rt->descriptors().publish_transient_table(DescriptorHeapKind::CbvSrvUav, {&sim_inst_srv, 1}, dep_dir);
        if (!fl_srv_tbl_res.has_value() || !sim_gfx_tbl_res.has_value()) {
            std::cerr << "[m7_app] Direct publish_transient_table (scene) failed\n";
            ++error_count;
            break;
        }
        const auto fl_srv_tbl = *fl_srv_tbl_res;
        const auto sim_gfx_tbl = *sim_gfx_tbl_res;
        const auto floor_tex_gpu = streamer->get_descriptor_or_fallback(floor_asset);
        const auto crystal_tex_gpu = streamer->get_descriptor_or_fallback(crystal_asset);

        struct DrawConst { std::uint32_t base_idx, flags; float uv_scale, rough; };
        DrawConst dc{0u, 1u, 1.0f, 0.65f};
        rec.set_graphics_root_32bit_constants(1, 4, &dc);
        rec.set_graphics_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{fl_srv_tbl.gpu_handle_ptr});
        rec.set_graphics_root_descriptor_table(3, D3D12_GPU_DESCRIPTOR_HANDLE{floor_tex_gpu.gpu_handle_ptr});
        rec.draw_indexed_instanced(geom.floor_idx_count, 1, 0, 0, 0);

        dc = {0u, static_cast<std::uint32_t>(fallback_draws > 0 ? 7u : 5u), 1.0f, 0.25f};
        rec.set_graphics_root_32bit_constants(1, 4, &dc);
        rec.set_graphics_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{sim_gfx_tbl.gpu_handle_ptr});
        rec.set_graphics_root_descriptor_table(3, D3D12_GPU_DESCRIPTOR_HANDLE{crystal_tex_gpu.gpu_handle_ptr});
        rec.draw_indexed_instanced(geom.crystal_idx_count, opts.object_count, geom.crystal_idx_start, 0, 0);

        rec.transition_resource(rt->gpu_memory().native_resource(sim_inst_buf), GpuResourceState::NonPixelShaderResource, GpuResourceState::Common);

        // HUD Overlay
        const auto hud_t_tbl_res = rt->descriptors().publish_transient_table(DescriptorHeapKind::CbvSrvUav, {&hud_text_srv, 1}, dep_dir);
        const auto hud_g_tbl_res = rt->descriptors().publish_transient_table(DescriptorHeapKind::CbvSrvUav, {&hud_graph_srv, 1}, dep_dir);
        if (!hud_t_tbl_res.has_value() || !hud_g_tbl_res.has_value()) {
            std::cerr << "[m7_app] Direct publish_transient_table (HUD) failed\n";
            ++error_count;
            break;
        }
        const auto hud_t_tbl = *hud_t_tbl_res;
        const auto hud_g_tbl = *hud_g_tbl_res;
        rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_d3d, 1}, nullptr);
        rec.set_graphics_pipeline(cache->native_root_signature(hud_rs), cache->native_pipeline(hud_pso));
        const HudConstants hcb{opts.width, opts.height, 10u, 64u, 120u, 25.0f, 0.84f, (opts.width >= 1920u) ? 2u : 1u};
        rec.set_graphics_root_32bit_constants(0, 8, &hcb);
        rec.set_graphics_root_descriptor_table(1, D3D12_GPU_DESCRIPTOR_HANDLE{hud_t_tbl.gpu_handle_ptr});
        rec.set_graphics_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{hud_g_tbl.gpu_handle_ptr});
        rec.draw_instanced(3, 1, 0, 0);

        rec.transition_resource(rt->gpu_memory().native_resource(scene_rt), GpuResourceState::RenderTarget, GpuResourceState::CopySource);
        rec.transition_resource(bb.resource, GpuResourceState::Common, GpuResourceState::CopyDest);
        D3D12_TEXTURE_COPY_LOCATION bb_dst{.pResource = bb.resource, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
        D3D12_TEXTURE_COPY_LOCATION rt_src{.pResource = rt->gpu_memory().native_resource(scene_rt), .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
        rec.copy_texture_region(bb_dst, 0, 0, 0, rt_src);
        rec.transition_resource(bb.resource, GpuResourceState::CopyDest, GpuResourceState::Common);
        rec.transition_resource(rt->gpu_memory().native_resource(scene_rt), GpuResourceState::CopySource, GpuResourceState::RenderTarget);

        const auto dir_ticket_res = rt->command_pool().submit_and_recycle(std::move(dir_lease), rt->direct_queue());
        if (!dir_ticket_res.has_value()) {
            std::cerr << "[m7_app] Direct submit failed: " << dir_ticket_res.error().message << "\n";
            ++error_count;
            break;
        }
        const auto dir_ticket = *dir_ticket_res;
        prev_dir_epoch = dir_ticket.epoch;
        if (all_heaps.size() >= 2u) {
            const std::size_t active_heap_idx = 1u + (static_cast<std::size_t>(frame_idx / 120ULL) % (all_heaps.size() - 1u));
            const std::array<GpuHeapId, 2> req{all_heaps[0], all_heaps[active_heap_idx]};
            res_mgr->record_queue_submission(req, GpuQueueType::Direct, dir_ticket.epoch);
        }
        const auto pres_res = swapchain->present(dir_ticket.epoch);
        if (!pres_res.has_value() || pres_res->device_lost) {
            std::cerr << "[m7_app] present failed or device_lost\n";
            ++error_count;
            ++device_lost_count;
            break;
        }
        const double frame_ms = pacer->end_frame(begin_res->slot_index, dir_ticket.epoch, begin_res->frame_start_ts);
        ft_ring[static_cast<std::size_t>(frame_idx % ft_ring.size())] = static_cast<float>(frame_ms);

        {
            const auto res_deltas = res_mgr->consume_frame_deltas();
            const auto cur_rm = res_mgr->metrics();
            const auto cur_am = audio_svc->metrics();
            FrameTelemetrySample sample{};
            sample.frame_index = frame_idx;
            sample.qpc_timestamp_ns = core::MonotonicClock::now().nanoseconds;
            sample.stage_ns[static_cast<std::size_t>(TelemetryStage::FrameTotal)] =
                static_cast<std::uint64_t>(frame_ms * 1'000'000.0);
            sample.render_width = opts.width;
            sample.render_height = opts.height;
            sample.draw_calls = 3u;
            sample.dispatch_calls = 1u;
            sample.dxgi_vram_usage_bytes = cached_vram.local_current_usage_bytes;
            sample.dxgi_vram_budget_bytes = cached_vram.local_budget_bytes;
            sample.process_working_set_bytes = cached_ws;
            sample.active_gpu_resources = rt->gpu_memory().active_resource_count();
            sample.residency_make_resident_ns = res_deltas.make_resident_ns;
            sample.residency_evict_ns = res_deltas.evict_ns;
            sample.residency_make_resident_ops = static_cast<std::uint32_t>(res_deltas.make_resident_ops);
            sample.residency_evict_ops = static_cast<std::uint32_t>(res_deltas.evict_ops);
            sample.resident_heap_bytes = cur_rm.resident_heap_bytes;
            sample.evicted_heap_bytes = cur_rm.evicted_heap_bytes;
            sample.async_pso_pending = static_cast<std::uint32_t>(pending_pso_jobs.size());
            sample.fallback_pso_draws = fallback_draws;
            sample.audio_quanta_mixed = static_cast<std::uint32_t>(cur_am.quanta_mixed);
            sample.audio_underruns = static_cast<std::uint32_t>(cur_am.buffer_underruns);
            telemetry.record_frame(sample);
        }

        if (!screenshot_saved && !opts.screenshot_out.empty() && frame_idx >= 40 && cached_sm.published_assets >= 2) {
            (void)rt->direct_queue().wait_for_epoch_cpu(dir_ticket.epoch);
            (void)SwapchainPresenter::capture_resource_to_png(
                rt->device(), rt->gpu_memory(), rt->direct_queue(), rt->command_pool(),
                rt->gpu_memory().native_resource(scene_rt), opts.width, opts.height, GpuResourceState::RenderTarget, opts.screenshot_out);
            screenshot_saved = true;
        }

        if (std::chrono::duration<double>(now_wall - last_min_wall).count() >= 60.0) {
            last_min_wall = now_wall;
            minute_series.push_back({next_min++, elapsed_sec, frame_idx + 1, cached_stats.mean_fps, cached_stats.p99_ms,
                cached_ws, cached_vram.local_current_usage_bytes, cached_rm.resident_heap_bytes, cached_rm.evicted_heap_bytes,
                cached_rm.eviction_count, cached_rm.make_resident_count, cached_pm.async_jobs_completed,
                rt->gpu_memory().active_resource_count(), cached_am.quanta_mixed});
        }

        ++frame_idx;
    }

    (void)rt->direct_queue().wait_for_idle_cpu();
    (void)rt->compute_queue().wait_for_idle_cpu();
    (void)rt->copy_queue().wait_for_idle_cpu();

    if (!opts.telemetry_json.empty()) {
        const auto final_stats = pacer->compute_stats(PacingPhase::SteadyState);
        const double total_elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_wall).count();
        std::ostringstream extra;
        extra << "\"wall_clock_elapsed_sec\": " << total_elapsed << ",\n"
              << "  \"profile\": \"" << (opts.is_series_s ? "series_s" : "series_x") << "\",\n"
              << "  \"object_count\": " << opts.object_count << ",\n"
              << "  \"residency_cap_mib\": " << opts.residency_cap_mib << ",\n"
              << "  \"total_frames\": " << frame_idx << ",\n"
              << "  \"errors\": " << error_count << ",\n"
              << "  \"device_lost\": " << device_lost_count << ",\n"
              << "  \"guest_ticks\": " << svc_bridge.guest_ticks << ",\n"
              << "  \"minute_series\": [\n";
        for (std::size_t i = 0; i < minute_series.size(); ++i) {
            const auto& m = minute_series[i];
            extra << "    {\"minute\": " << m.minute << ", \"elapsed_sec\": " << m.elapsed_sec
                  << ", \"frames\": " << m.frames << ", \"fps\": " << m.fps << ", \"p99_ms\": " << m.p99_ms
                  << ", \"working_set_bytes\": " << m.working_set_bytes << ", \"vram_usage_bytes\": " << m.vram_usage_bytes
                  << ", \"resident_heap_bytes\": " << m.resident_heap_bytes << ", \"evicted_heap_bytes\": " << m.evicted_heap_bytes
                  << ", \"evictions\": " << m.evictions << ", \"make_residents\": " << m.make_residents
                  << ", \"pso_compiles\": " << m.pso_compiles << ", \"active_resources\": " << m.active_resources
                  << ", \"audio_quanta\": " << m.audio_quanta << "}" << (i + 1 < minute_series.size() ? "," : "") << "\n";
        }
        extra << "  ]";
        (void)telemetry.export_json(opts.telemetry_json, &final_stats, extra.str());
    }

    if (guest_mod.is_valid()) {
        (void)kloader.unload_module(guest_mod);
        (void)kva->release(guest_va);
        (void)kphys.release(guest_backing);
    }
    g_m7_bridge = nullptr;
    for (const auto h : all_heaps) res_mgr->unregister_heap(h);
    (void)streamer->shutdown();
    (void)swapchain->shutdown();
    cache->shutdown();
    for (const auto id : scale_dummy_bufs) (void)rt->gpu_memory().retire_resource(id, {});
    for (const auto id : {vb_res, ib_res, seeds_buf, sim_inst_buf, floor_inst_buf, frame_cb_upload, hud_text_upload, hud_graph_upload, scene_rt, scene_dsv_tex}) {
        (void)rt->gpu_memory().retire_resource(id, {});
    }
    for (const auto ch : {scene_rtv, scene_dsv, seeds_srv, sim_inst_srv, sim_inst_uav, floor_inst_srv, hud_text_srv, hud_graph_srv}) {
        (void)rt->descriptors().free_cpu_descriptor(ch);
    }
    (void)krt->shutdown();
    audio_svc->shutdown();
    std::filesystem::remove_all(sandbox_root, ec);

    const std::uint64_t iq_err = rt->device().info_queue_error_count();
    (void)rt->shutdown();
    return (opts.debug_layer && iq_err > 0) ? 2 : 0;
}
