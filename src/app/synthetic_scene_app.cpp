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
#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/exec/execution_engine.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/module_loader.hpp"
#include "pz/exec/unwind_registry.hpp"
#include "pz/graphics/asset_streamer.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/execute_indirect.hpp"
#include "pz/graphics/frame_pacer.hpp"
#include "pz/graphics/frame_telemetry.hpp"
#include "pz/graphics/gpu_coherency.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/guest_command_stream.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/subresource_state.hpp"
#include "pz/graphics/swapchain_presenter.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/physical_memory.hpp"
#include "scene_cull_indirect_cs.hpp"
#include "scene_mesh_ps.hpp"
#include "scene_mesh_vs.hpp"

namespace {

using namespace pz;
using namespace pz::graphics;

struct Vec3 {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
};

struct SceneVertex {
    float px, py, pz;
    float nx, ny, nz;
    float u, v;
};

struct alignas(16) Mat4 {
    std::array<float, 16> m{};
};

struct alignas(16) SceneFrameConstants {
    Mat4 view_proj{};
    std::array<float, 4> light_dir_and_ambient{};
    std::array<float, 4> camera_pos_and_time{};
};

struct alignas(16) InstanceRecord {
    Mat4 world{};
    std::array<float, 4> color_tint{};
};

struct alignas(16) InstanceSeed {
    std::array<float, 4> phase_and_scale{};
    std::array<float, 4> color_tint{};
};

struct alignas(16) CullConstants {
    std::uint32_t instance_count{0};
    std::uint32_t index_count_per_instance{0};
    std::uint32_t start_index_location{0};
    std::int32_t base_vertex_location{0};
    float time_sec{0.0f};
    float orbit_radius{0.0f};
    float cull_max_distance{0.0f};
    std::uint32_t reserved0{0};
    std::array<float, 4> camera_pos{};
};

struct alignas(16) HudConstants {
    std::uint32_t screen_width{1920};
    std::uint32_t screen_height{1080};
    std::uint32_t line_count{10};
    std::uint32_t chars_per_line{64};
    std::uint32_t graph_sample_count{120};
    float graph_max_ms{20.0f};
    float panel_alpha{0.82f};
    std::uint32_t char_scale{2};
};

[[nodiscard]] Vec3 normalize_v3(Vec3 v) noexcept {
    const float len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (len <= 1e-6f) {
        return Vec3{0.0f, 1.0f, 0.0f};
    }
    return Vec3{v.x / len, v.y / len, v.z / len};
}

[[nodiscard]] Vec3 cross_v3(Vec3 a, Vec3 b) noexcept {
    return Vec3{
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x,
    };
}

[[nodiscard]] float dot_v3(Vec3 a, Vec3 b) noexcept {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

[[nodiscard]] Mat4 mul_mat4(const Mat4& a, const Mat4& b) noexcept {
    Mat4 r{};
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 4; ++col) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) {
                sum += a.m[static_cast<std::size_t>(row * 4 + k)] *
                       b.m[static_cast<std::size_t>(k * 4 + col)];
            }
            r.m[static_cast<std::size_t>(row * 4 + col)] = sum;
        }
    }
    return r;
}

[[nodiscard]] Mat4 make_translation_scale(Vec3 pos, Vec3 scale, float rot_y = 0.0f) noexcept {
    const float cy = std::cos(rot_y);
    const float sy = std::sin(rot_y);
    return Mat4{{
        scale.x * cy, 0.0f, scale.z * sy, pos.x,
        0.0f,         scale.y, 0.0f,      pos.y,
       -scale.x * sy, 0.0f, scale.z * cy, pos.z,
        0.0f,         0.0f, 0.0f,         1.0f,
    }};
}

[[nodiscard]] Mat4 make_look_at_lh(Vec3 eye, Vec3 target, Vec3 up) noexcept {
    const Vec3 f = normalize_v3(Vec3{target.x - eye.x, target.y - eye.y, target.z - eye.z});
    const Vec3 r = normalize_v3(cross_v3(up, f));
    const Vec3 u = cross_v3(f, r);
    return Mat4{{
        r.x, r.y, r.z, -dot_v3(r, eye),
        u.x, u.y, u.z, -dot_v3(u, eye),
        f.x, f.y, f.z, -dot_v3(f, eye),
        0.0f, 0.0f, 0.0f, 1.0f,
    }};
}

[[nodiscard]] Mat4 make_perspective_lh(float fov_y_rad, float aspect, float zn, float zf) noexcept {
    const float ys = 1.0f / std::tan(fov_y_rad * 0.5f);
    const float xs = ys / (std::max)(aspect, 0.1f);
    const float q = zf / (zf - zn);
    return Mat4{{
        xs,   0.0f, 0.0f,    0.0f,
        0.0f, ys,   0.0f,    0.0f,
        0.0f, 0.0f, q,      -q * zn,
        0.0f, 0.0f, 1.0f,    0.0f,
    }};
}

struct MeshRange {
    std::uint32_t index_count{0};
    std::uint32_t start_index{0};
    std::int32_t base_vertex{0};
};

struct SceneGeometryData {
    std::vector<SceneVertex> vertices{};
    std::vector<std::uint32_t> indices{};
    MeshRange floor_mesh{};
    MeshRange box_mesh{};
    MeshRange crystal_mesh{};
};

void append_quad(
    SceneGeometryData& g,
    Vec3 p0, Vec3 p1, Vec3 p2, Vec3 p3,
    Vec3 normal,
    float u_max = 1.0f,
    float v_max = 1.0f) {
    const std::uint32_t base = static_cast<std::uint32_t>(g.vertices.size());
    g.vertices.push_back({p0.x, p0.y, p0.z, normal.x, normal.y, normal.z, 0.0f, 0.0f});
    g.vertices.push_back({p1.x, p1.y, p1.z, normal.x, normal.y, normal.z, u_max, 0.0f});
    g.vertices.push_back({p2.x, p2.y, p2.z, normal.x, normal.y, normal.z, u_max, v_max});
    g.vertices.push_back({p3.x, p3.y, p3.z, normal.x, normal.y, normal.z, 0.0f, v_max});
    g.indices.push_back(base + 0u);
    g.indices.push_back(base + 1u);
    g.indices.push_back(base + 2u);
    g.indices.push_back(base + 0u);
    g.indices.push_back(base + 2u);
    g.indices.push_back(base + 3u);
}

[[nodiscard]] SceneGeometryData build_scene_geometry() {
    SceneGeometryData g{};

    g.floor_mesh.base_vertex = 0;
    g.floor_mesh.start_index = 0;
    append_quad(
        g,
        Vec3{-24.0f, 0.0f, -24.0f},
        Vec3{-24.0f, 0.0f,  24.0f},
        Vec3{ 24.0f, 0.0f,  24.0f},
        Vec3{ 24.0f, 0.0f, -24.0f},
        Vec3{0.0f, 1.0f, 0.0f},
        1.0f, 1.0f);
    g.floor_mesh.index_count = static_cast<std::uint32_t>(g.indices.size()) - g.floor_mesh.start_index;

    g.box_mesh.base_vertex = 0;
    g.box_mesh.start_index = static_cast<std::uint32_t>(g.indices.size());
    append_quad(g, {-0.5f, -0.5f,  0.5f}, { 0.5f, -0.5f,  0.5f}, { 0.5f,  0.5f,  0.5f}, {-0.5f,  0.5f,  0.5f}, { 0,  0,  1});
    append_quad(g, { 0.5f, -0.5f, -0.5f}, {-0.5f, -0.5f, -0.5f}, {-0.5f,  0.5f, -0.5f}, { 0.5f,  0.5f, -0.5f}, { 0,  0, -1});
    append_quad(g, { 0.5f, -0.5f,  0.5f}, { 0.5f, -0.5f, -0.5f}, { 0.5f,  0.5f, -0.5f}, { 0.5f,  0.5f,  0.5f}, { 1,  0,  0});
    append_quad(g, {-0.5f, -0.5f, -0.5f}, {-0.5f, -0.5f,  0.5f}, {-0.5f,  0.5f,  0.5f}, {-0.5f,  0.5f, -0.5f}, {-1,  0,  0});
    append_quad(g, {-0.5f,  0.5f,  0.5f}, { 0.5f,  0.5f,  0.5f}, { 0.5f,  0.5f, -0.5f}, {-0.5f,  0.5f, -0.5f}, { 0,  1,  0});
    append_quad(g, {-0.5f, -0.5f, -0.5f}, { 0.5f, -0.5f, -0.5f}, { 0.5f, -0.5f,  0.5f}, {-0.5f, -0.5f,  0.5f}, { 0, -1,  0});
    g.box_mesh.index_count = static_cast<std::uint32_t>(g.indices.size()) - g.box_mesh.start_index;

    g.crystal_mesh.base_vertex = 0;
    g.crystal_mesh.start_index = static_cast<std::uint32_t>(g.indices.size());
    const Vec3 top{0.0f, 1.0f, 0.0f};
    const Vec3 bot{0.0f, -1.0f, 0.0f};
    const std::array<Vec3, 4> ring{{
        { 0.65f, 0.0f,  0.0f},
        { 0.0f,  0.0f,  0.65f},
        {-0.65f, 0.0f,  0.0f},
        { 0.0f,  0.0f, -0.65f},
    }};
    auto add_tri = [&](Vec3 a, Vec3 b, Vec3 c) {
        const Vec3 e1{b.x - a.x, b.y - a.y, b.z - a.z};
        const Vec3 e2{c.x - a.x, c.y - a.y, c.z - a.z};
        const Vec3 n = normalize_v3(cross_v3(e1, e2));
        const std::uint32_t base = static_cast<std::uint32_t>(g.vertices.size());
        g.vertices.push_back({a.x, a.y, a.z, n.x, n.y, n.z, 0.5f, 0.0f});
        g.vertices.push_back({b.x, b.y, b.z, n.x, n.y, n.z, 1.0f, 1.0f});
        g.vertices.push_back({c.x, c.y, c.z, n.x, n.y, n.z, 0.0f, 1.0f});
        g.indices.push_back(base + 0u);
        g.indices.push_back(base + 1u);
        g.indices.push_back(base + 2u);
    };
    for (std::size_t i = 0; i < 4; ++i) {
        const Vec3 a = ring[i];
        const Vec3 b = ring[(i + 1) % 4];
        add_tri(top, b, a);
        add_tri(bot, a, b);
    }
    g.crystal_mesh.index_count = static_cast<std::uint32_t>(g.indices.size()) - g.crystal_mesh.start_index;

    return g;
}

[[nodiscard]] std::vector<std::byte> generate_mip_texture_payload(
    std::uint32_t w,
    std::uint32_t h,
    std::uint16_t mips,
    bool is_floor_grid) {
    std::size_t total = 0;
    for (std::uint16_t m = 0; m < mips; ++m) {
        const std::uint32_t mw = (std::max)(1u, w >> m);
        const std::uint32_t mh = (std::max)(1u, h >> m);
        total += static_cast<std::size_t>(mw) * mh * 4u;
    }
    std::vector<std::byte> out(total);
    std::size_t off = 0;
    for (std::uint16_t m = 0; m < mips; ++m) {
        const std::uint32_t mw = (std::max)(1u, w >> m);
        const std::uint32_t mh = (std::max)(1u, h >> m);
        for (std::uint32_t y = 0; y < mh; ++y) {
            for (std::uint32_t x = 0; x < mw; ++x) {
                std::uint8_t r = 180;
                std::uint8_t g = 190;
                std::uint8_t b = 210;
                if (is_floor_grid) {
                    const bool line = (x % (std::max)(1u, mw / 8u) < 2u) ||
                                      (y % (std::max)(1u, mh / 8u) < 2u);
                    const bool tile = ((x >> 4u) ^ (y >> 4u)) & 1u;
                    r = line ? 65u : (tile ? 42u : 56u);
                    g = line ? 185u : (tile ? 52u : 68u);
                    b = line ? 235u : (tile ? 70u : 88u);
                } else {
                    const bool band = ((x >> 3u) ^ (y >> 3u)) & 1u;
                    r = band ? static_cast<std::uint8_t>(210u - m * 15u) : 115u;
                    g = band ? 185u : static_cast<std::uint8_t>(145u + m * 15u);
                    b = band ? 120u : 220u;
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

struct AppOptions {
    std::uint32_t width{1920};
    std::uint32_t height{1080};
    std::uint32_t frames{120};
    std::uint32_t stress_duration_sec{0};
    std::uint32_t frames_in_flight{2};
    std::uint32_t target_fps{0};
    bool vsync{false};
    bool use_command_ir{true};
    bool visible_window{false};
    bool debug_layer{false};
    bool capture_screenshots{false};
    std::string screenshot_out{};
    std::string json_out{};
};

[[nodiscard]] bool parse_u32(std::string_view sv, std::uint32_t& out) noexcept {
    if (sv.empty()) {
        return false;
    }
    std::uint64_t val = 0;
    for (const char c : sv) {
        if (c < '0' || c > '9') {
            return false;
        }
        val = val * 10ULL + static_cast<std::uint64_t>(c - '0');
        if (val > 0xFFFFFFFFULL) {
            return false;
        }
    }
    out = static_cast<std::uint32_t>(val);
    return true;
}

[[nodiscard]] AppOptions parse_args(int argc, char** argv) {
    AppOptions opts{};
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        auto eq = arg.find('=');
        const std::string_view key = (eq == std::string_view::npos) ? arg : arg.substr(0, eq);
        const std::string_view val = (eq == std::string_view::npos) ? std::string_view{} : arg.substr(eq + 1);
        if (key == "--width") {
            (void)parse_u32(val, opts.width);
        } else if (key == "--height") {
            (void)parse_u32(val, opts.height);
        } else if (key == "--frames") {
            (void)parse_u32(val, opts.frames);
        } else if (key == "--stress-duration-sec") {
            (void)parse_u32(val, opts.stress_duration_sec);
        } else if (key == "--frames-in-flight") {
            (void)parse_u32(val, opts.frames_in_flight);
        } else if (key == "--target-fps") {
            (void)parse_u32(val, opts.target_fps);
        } else if (key == "--vsync") {
            opts.vsync = (val != "0");
        } else if (key == "--command-ir") {
            opts.use_command_ir = (val != "0");
        } else if (key == "--visible-window") {
            opts.visible_window = (val != "0");
        } else if (key == "--debug-layer") {
            opts.debug_layer = (val != "0");
        } else if (key == "--capture-screenshots") {
            opts.capture_screenshots = true;
        } else if (key == "--screenshot-out") {
            opts.screenshot_out = std::string(val);
        } else if (key == "--json-out") {
            opts.json_out = std::string(val);
        }
    }
    opts.frames_in_flight = std::clamp(opts.frames_in_flight, 1u, 3u);
    return opts;
}

struct MinuteSample {
    std::uint32_t minute_index{0};
    double elapsed_sec{0.0};
    std::uint64_t frames{0};
    double fps{0.0};
    double p99_ms{0.0};
    std::uint64_t working_set_bytes{0};
    std::uint64_t vram_usage_bytes{0};
    std::uint64_t active_resources{0};
    std::uint64_t active_descriptors{0};
    std::uint64_t stream_published{0};
    std::uint64_t stream_evicted{0};
};

struct ProcessMemSnapshot {
    std::uint64_t working_set_bytes{0};
    std::uint64_t private_bytes{0};
};

[[nodiscard]] ProcessMemSnapshot query_process_mem() noexcept {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)) != FALSE) {
        return ProcessMemSnapshot{
            .working_set_bytes = static_cast<std::uint64_t>(pmc.WorkingSetSize),
            .private_bytes = static_cast<std::uint64_t>(pmc.PrivateUsage),
        };
    }
    return {};
}

struct SceneGuestBridge {
    std::uint64_t ticks_executed{0};
};
SceneGuestBridge* g_scene_bridge = nullptr;

extern "C" std::uint64_t pz_host_scene_k_async_read(
    std::uint64_t, std::uint64_t, std::uint64_t, void*) {
    return 0ULL;
}
extern "C" void* pz_host_scene_k_shared_buf(std::uint32_t) {
    return nullptr;
}
extern "C" void pz_host_scene_k_report(std::uint32_t, std::uint64_t, std::uint64_t) {}

extern "C" std::uint64_t pz_host_scene_submit(
    const void* guest_cmd_stream,
    std::uint32_t stream_bytes,
    std::uint32_t frame_index) {
    (void)guest_cmd_stream;
    (void)stream_bytes;
    (void)frame_index;
    return 0ULL;
}

extern "C" std::uint64_t pz_host_scene_present(
    std::uint64_t frame_index,
    std::uint64_t asset_handle) {
    (void)frame_index;
    (void)asset_handle;
    if (g_scene_bridge != nullptr) {
        ++g_scene_bridge->ticks_executed;
    }
    return 0ULL;
}

[[nodiscard]] int run_scene_session(
    const AppOptions& opts,
    bool force_fallback_only,
    const std::string& screenshot_path,
    const std::string& json_out_path) {
    const auto sandbox_root = std::filesystem::temp_directory_path() / "pz_m6_scene_app_sandbox";
    std::error_code ec;
    std::filesystem::remove_all(sandbox_root, ec);
    std::filesystem::create_directories(sandbox_root, ec);

    const auto floor_tex_bytes = generate_mip_texture_payload(256, 256, 5, true);
    const auto crystal_tex_bytes = generate_mip_texture_payload(256, 256, 5, false);
    {
        std::ofstream f1(sandbox_root / "floor_grid.bin", std::ios::binary | std::ios::trunc);
        f1.write(reinterpret_cast<const char*>(floor_tex_bytes.data()),
            static_cast<std::streamsize>(floor_tex_bytes.size()));
        std::ofstream f2(sandbox_root / "crystal_albedo.bin", std::ios::binary | std::ios::trunc);
        f2.write(reinterpret_cast<const char*>(crystal_tex_bytes.data()),
            static_cast<std::streamsize>(crystal_tex_bytes.size()));
    }

    memory::MemoryBudgetTracker kbudget{memory::MemoryBudgetConfig::series_x_configurable()};
    memory::PhysicalMemoryManager kphys{kbudget};
    memory::GuestVaConfig kva_cfg{};
    kva_cfg.aperture_size = memory::binary_mib(16);
    kva_cfg.mode = memory::AddressingMode::DirectIdentity;
    kva_cfg.partition_count = 4;
    auto kva = *memory::GuestVaManager::create(kva_cfg, kbudget, kphys);
    exec::UnwindRegistry kunwind{};
    exec::ModuleLoader kloader{*kva, kphys, kunwind};
    exec::ExecutionEngine kengine{kloader, *kva};

    kernel::KernelRuntimeConfig kcfg{};
    kcfg.sandbox_root = sandbox_root;
    auto krt_res = kernel::KernelRuntime::create(kcfg, *kva, kloader, kengine);
    if (!krt_res.has_value()) {
        std::cerr << "KernelRuntime::create failed: " << krt_res.error().message << "\n";
        return 1;
    }
    auto krt = std::move(*krt_res);

    GraphicsRuntimeConfig gcfg{};
    gcfg.device.enable_debug_layer = opts.debug_layer;
    gcfg.device.enable_gpu_based_validation = opts.debug_layer;
    auto rt_res = GraphicsRuntime::create(gcfg);
    if (!rt_res.has_value()) {
        std::cerr << "GraphicsRuntime::create failed: " << rt_res.error().message << "\n";
        (void)krt->shutdown();
        return 1;
    }
    auto rt = std::move(*rt_res);

    auto cache_res = PipelineCache::create(rt->device(), rt->retirement(), 2);
    if (!cache_res.has_value()) {
        std::cerr << "PipelineCache::create failed\n";
        (void)rt->shutdown();
        (void)krt->shutdown();
        return 1;
    }
    auto cache = std::move(*cache_res);

    auto indirect_res = IndirectExecutionManager::create(
        rt->device(), rt->gpu_memory(), *cache, rt->retirement());
    if (!indirect_res.has_value()) {
        std::cerr << "IndirectExecutionManager::create failed\n";
        cache->shutdown();
        (void)rt->shutdown();
        (void)krt->shutdown();
        return 1;
    }
    auto indirect = std::move(*indirect_res);

    AssetStreamerConfig scfg{};
    scfg.max_staging_bytes = 8ULL * 1024ULL * 1024ULL;
    scfg.max_uploads_per_pump = 4;
    scfg.fallback_texture_size = 64;
    auto streamer_res = AssetStreamer::create(
        rt->device(), rt->gpu_memory(), rt->descriptors(),
        rt->copy_queue(), rt->direct_queue(), rt->command_pool(), rt->retirement(),
        &krt->async_io(), kva.get(), &kphys, scfg);
    if (!streamer_res.has_value()) {
        std::cerr << "AssetStreamer::create failed\n";
        return 1;
    }
    auto streamer = std::move(*streamer_res);

    SwapchainConfig sw_cfg{};
    sw_cfg.width = opts.width;
    sw_cfg.height = opts.height;
    sw_cfg.buffer_count = 3;
    sw_cfg.max_frame_latency = opts.frames_in_flight;
    sw_cfg.vsync = opts.vsync;
    sw_cfg.allow_tearing = true;
    sw_cfg.create_visible_window = opts.visible_window;
    sw_cfg.headless_offscreen_fallback = false;
    auto sw_res = SwapchainPresenter::create(rt->device(), rt->direct_queue(), rt->descriptors(), sw_cfg);
    if (!sw_res.has_value()) {
        std::cerr << "SwapchainPresenter::create failed: " << sw_res.error().message << "\n";
        return 1;
    }
    auto swapchain = std::move(*sw_res);

    auto pacer_res = FramePacer::create(FramePacerConfig{
        .frames_in_flight = opts.frames_in_flight,
        .target_fps = opts.target_fps,
        .wait_on_dxgi_latency_object = true,
    });
    if (!pacer_res.has_value()) {
        std::cerr << "FramePacer::create failed\n";
        return 1;
    }
    auto pacer = std::move(*pacer_res);
    FrameTelemetryCollector telemetry(FrameTelemetryConfig{
        .ring_capacity = 2048,
        .enabled = true,
        .enable_etw_tracelogging = true,
        .enable_pix_markers = true,
    });

    // Optional guest payload execution tick via pz_exec + pz_kernel
    SceneGuestBridge guest_bridge{};
    g_scene_bridge = &guest_bridge;
    exec::HostImportRegistry imports{};
    (void)imports.register_typed("pz_guest_imports.dll", "pz_k_async_read_and_wait", &pz_host_scene_k_async_read);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_k_get_shared_buffer", &pz_host_scene_k_shared_buf);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_k_report_checksum", &pz_host_scene_k_report);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_g_m6_submit_scene_frame", &pz_host_scene_submit);
    (void)imports.register_typed("pz_guest_imports.dll", "pz_g_m6_pump_and_present", &pz_host_scene_present);

    exec::ModuleHandle guest_mod{};
    core::GuestVirtAddr guest_entry{0};
    memory::PhysicalAllocationId guest_backing{};
    memory::VaHandle guest_va_h{};
    void* guest_args_ptr = nullptr;

    const auto payload_path = std::filesystem::path(PZ_PAYLOAD_DIR) / "payload_m6_scene_app.dll";
    if (std::filesystem::exists(payload_path)) {
        std::ifstream mfile(payload_path, std::ios::binary | std::ios::ate);
        if (mfile.is_open()) {
            std::vector<std::byte> mod_bytes(static_cast<std::size_t>(mfile.tellg()));
            mfile.seekg(0, std::ios::beg);
            mfile.read(reinterpret_cast<char*>(mod_bytes.data()), static_cast<std::streamsize>(mod_bytes.size()));
            auto mod_res = kloader.load_module(mod_bytes, imports);
            if (mod_res.has_value()) {
                auto entry_res = kloader.resolve_export(*mod_res, "pz_m6_scene_entry");
                if (entry_res.has_value()) {
                    guest_mod = *mod_res;
                    guest_entry = *entry_res;
                    guest_backing = *kphys.allocate(memory::PhysicalBackingDesc{
                        .size = memory::binary_kib(64),
                        .max_access = platform::vm::PageAccess::ReadWrite,
                    });
                    guest_va_h = *kva->reserve(memory::VaReserveParams{
                        memory::binary_kib(64), core::GuestVirtAddr{0}, 0});
                    (void)kva->map_physical(guest_va_h, core::ByteSize{0}, memory::binary_kib(64),
                        guest_backing, core::ByteSize{0}, platform::vm::PageAccess::ReadWrite);
                    guest_args_ptr = kva->query_allocation(guest_va_h)->host_base.as_ptr();
                }
            }
        }
    }

    // Root Signatures & PSOs
    RootSignatureDesc scene_rs_desc{};
    scene_rs_desc.allow_input_assembler = true;
    scene_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::Cbv, .shader_register = 0});
    scene_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::Constants32Bit, .shader_register = 1, .count = 4});
    scene_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::DescriptorTableSrv, .shader_register = 0, .count = 1});
    scene_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::DescriptorTableSrv, .shader_register = 1, .count = 1});
    scene_rs_desc.static_samplers.push_back(StaticSamplerDesc{
        .shader_register = 0,
        .linear_filter = true,
        .anisotropic = true,
        .max_anisotropy = 8,
    });
    const RootSignatureHandle scene_rs = *cache->create_root_signature(scene_rs_desc);

    GraphicsPipelineDesc scene_pso_desc{};
    scene_pso_desc.root_signature = scene_rs;
    scene_pso_desc.vs_dxil = std::as_bytes(std::span{kSceneMeshVsDxil});
    scene_pso_desc.ps_dxil = std::as_bytes(std::span{kSceneMeshPsDxil});
    scene_pso_desc.input_layout = {
        InputElementDesc{.semantic_name = "POSITION", .dxgi_format = 6u, .aligned_byte_offset = 0u},
        InputElementDesc{.semantic_name = "NORMAL", .dxgi_format = 6u, .aligned_byte_offset = 12u},
        InputElementDesc{.semantic_name = "TEXCOORD", .dxgi_format = 16u, .aligned_byte_offset = 24u},
    };
    scene_pso_desc.num_render_targets = 1;
    scene_pso_desc.rtv_formats[0] = 28u;
    scene_pso_desc.dsv_format = 40u;
    scene_pso_desc.depth_enable = true;
    scene_pso_desc.depth_write = true;
    scene_pso_desc.cull_mode = 3u;
    const PipelineHandle scene_pso = *cache->get_or_create_graphics(scene_pso_desc);

    RootSignatureDesc cull_rs_desc{};
    cull_rs_desc.allow_input_assembler = false;
    cull_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::Constants32Bit, .shader_register = 0, .count = 12});
    cull_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::DescriptorTableSrv, .shader_register = 0, .count = 1});
    cull_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::DescriptorTableUav, .shader_register = 0, .count = 3});
    const RootSignatureHandle cull_rs = *cache->create_root_signature(cull_rs_desc);

    ComputePipelineDesc cull_pso_desc{};
    cull_pso_desc.root_signature = cull_rs;
    cull_pso_desc.cs_dxil = std::as_bytes(std::span{kSceneCullIndirectCsDxil});
    const PipelineHandle cull_pso = *cache->get_or_create_compute(cull_pso_desc);

    RootSignatureDesc hud_rs_desc{};
    hud_rs_desc.allow_input_assembler = false;
    hud_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::Constants32Bit, .shader_register = 0, .count = 8});
    hud_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::DescriptorTableSrv, .shader_register = 0, .count = 1});
    hud_rs_desc.params.push_back(RootParamDesc{.kind = RootParamKind::DescriptorTableSrv, .shader_register = 1, .count = 1});
    const RootSignatureHandle hud_rs = *cache->create_root_signature(hud_rs_desc);

    GraphicsPipelineDesc hud_pso_desc{};
    hud_pso_desc.root_signature = hud_rs;
    hud_pso_desc.vs_dxil = std::as_bytes(std::span{kHudOverlayVsDxil});
    hud_pso_desc.ps_dxil = std::as_bytes(std::span{kHudOverlayPsDxil});
    hud_pso_desc.num_render_targets = 1;
    hud_pso_desc.rtv_formats[0] = 28u;
    hud_pso_desc.dsv_format = 0u;
    hud_pso_desc.depth_enable = false;
    hud_pso_desc.depth_write = false;
    hud_pso_desc.blend_enable = true;
    hud_pso_desc.cull_mode = 1u;
    const PipelineHandle hud_pso = *cache->get_or_create_graphics(hud_pso_desc);

    IndirectSignatureDesc indirect_sig_desc{};
    indirect_sig_desc.byte_stride = 20u;
    indirect_sig_desc.args.push_back(IndirectArgDesc{.kind = IndirectArgKind::DrawIndexed});
    const IndirectSignatureHandle indirect_sig = *indirect->create_signature(indirect_sig_desc);

    const SceneGeometryData geom = build_scene_geometry();
    const std::uint64_t vb_bytes = geom.vertices.size() * sizeof(SceneVertex);
    const std::uint64_t ib_bytes = geom.indices.size() * sizeof(std::uint32_t);

    auto vb_res = *rt->gpu_memory().create_buffer(GpuBufferDesc{.size = core::ByteSize{vb_bytes}});
    auto ib_res = *rt->gpu_memory().create_buffer(GpuBufferDesc{.size = core::ByteSize{ib_bytes}});

    constexpr std::uint32_t kCrystalCount = 128;
    constexpr std::uint32_t kStaticInstanceCount = 10;
    std::vector<InstanceSeed> seeds(kCrystalCount);
    for (std::uint32_t i = 0; i < kCrystalCount; ++i) {
        const float frac = static_cast<float>(i) / static_cast<float>(kCrystalCount);
        seeds[i].phase_and_scale = {
            frac * 6.2831853f * 3.0f,
            1.4f + static_cast<float>(i % 5u) * 0.65f,
            0.35f + static_cast<float>(i % 7u) * 0.08f,
            0.32f + static_cast<float>(i % 3u) * 0.12f,
        };
        seeds[i].color_tint = {
            0.35f + 0.55f * std::sin(frac * 6.283f),
            0.55f + 0.35f * std::cos(frac * 6.283f * 2.0f),
            0.90f,
            1.0f,
        };
    }

    auto seeds_buf = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = core::ByteSize{kCrystalCount * sizeof(InstanceSeed)},
    });
    auto static_inst_buf = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = core::ByteSize{kStaticInstanceCount * sizeof(InstanceRecord)},
        .domain = GpuHeapDomain::Upload,
        .use_placed_suballocation = false,
    });
    auto visible_inst_buf = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = core::ByteSize{kCrystalCount * sizeof(InstanceRecord)},
        .allow_uav = true,
    });
    auto indirect_arg_buf = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = core::ByteSize{kCrystalCount * 20ULL},
        .allow_uav = true,
    });
    auto indirect_count_buf = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = core::ByteSize{256},
        .allow_uav = true,
    });
    auto zero_4b_upload = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = core::ByteSize{256},
        .domain = GpuHeapDomain::Upload,
        .use_placed_suballocation = false,
    });
    std::memset(rt->gpu_memory().query_resource(zero_4b_upload)->mapped_cpu_ptr, 0, 256);

    constexpr std::size_t kFrameCbSlotStride = 256u;
    auto frame_cb_upload = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = core::ByteSize{kFrameCbSlotStride * 4ULL},
        .domain = GpuHeapDomain::Upload,
        .use_placed_suballocation = false,
    });
    auto hud_text_upload = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = core::ByteSize{1024},
        .domain = GpuHeapDomain::Upload,
        .use_placed_suballocation = false,
    });
    auto hud_graph_upload = *rt->gpu_memory().create_buffer(GpuBufferDesc{
        .size = core::ByteSize{128 * sizeof(float)},
        .domain = GpuHeapDomain::Upload,
        .use_placed_suballocation = false,
    });

    // Upload VB, IB, Seeds on Copy queue
    {
        auto vb_up = *rt->gpu_memory().create_buffer(GpuBufferDesc{
            .size = core::ByteSize{vb_bytes}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false});
        auto ib_up = *rt->gpu_memory().create_buffer(GpuBufferDesc{
            .size = core::ByteSize{ib_bytes}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false});
        auto sd_up = *rt->gpu_memory().create_buffer(GpuBufferDesc{
            .size = core::ByteSize{kCrystalCount * sizeof(InstanceSeed)}, .domain = GpuHeapDomain::Upload, .use_placed_suballocation = false});
        std::memcpy(rt->gpu_memory().query_resource(vb_up)->mapped_cpu_ptr, geom.vertices.data(), vb_bytes);
        std::memcpy(rt->gpu_memory().query_resource(ib_up)->mapped_cpu_ptr, geom.indices.data(), ib_bytes);
        std::memcpy(rt->gpu_memory().query_resource(sd_up)->mapped_cpu_ptr, seeds.data(), kCrystalCount * sizeof(InstanceSeed));

        auto lease = *rt->command_pool().acquire_context(GpuQueueType::Copy);
        auto& rec = lease.recorder();
        rec.copy_buffer_region(rt->gpu_memory().native_resource(vb_res), 0, rt->gpu_memory().native_resource(vb_up), 0, vb_bytes);
        rec.copy_buffer_region(rt->gpu_memory().native_resource(ib_res), 0, rt->gpu_memory().native_resource(ib_up), 0, ib_bytes);
        rec.copy_buffer_region(rt->gpu_memory().native_resource(seeds_buf), 0, rt->gpu_memory().native_resource(sd_up), 0, kCrystalCount * sizeof(InstanceSeed));
        auto ticket = *rt->command_pool().submit_and_recycle(std::move(lease), rt->copy_queue());
        (void)rt->copy_queue().wait_for_epoch_cpu(ticket.epoch);
        const std::array<memory::FenceDependency, 1> deps{memory::FenceDependency{rt->copy_queue().domain_id(), ticket.epoch}};
        (void)rt->gpu_memory().retire_resource(vb_up, deps);
        (void)rt->gpu_memory().retire_resource(ib_up, deps);
        (void)rt->gpu_memory().retire_resource(sd_up, deps);
    }

    // Create composite RGBA8 RT + D32_FLOAT DSV
    auto scene_rt = *rt->gpu_memory().create_texture_2d(GpuTexture2DDesc{
        .width = opts.width,
        .height = opts.height,
        .dxgi_format = 28u,
        .allow_render_target = true,
    });
    auto scene_dsv_tex = *rt->gpu_memory().create_texture_2d(GpuTexture2DDesc{
        .width = opts.width,
        .height = opts.height,
        .dxgi_format = 40u,
        .allow_depth_stencil = true,
    });
    const CpuDescriptorHandle scene_rtv = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Rtv);
    (void)rt->descriptors().create_rtv(scene_rtv, rt->gpu_memory().native_resource(scene_rt));
    const CpuDescriptorHandle scene_dsv = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::Dsv);
    (void)rt->descriptors().create_dsv(scene_dsv, rt->gpu_memory().native_resource(scene_dsv_tex));

    auto make_struct_srv = [&](GpuResourceId res, UINT count, UINT stride) {
        const CpuDescriptorHandle h = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Buffer.FirstElement = 0;
        d.Buffer.NumElements = count;
        d.Buffer.StructureByteStride = stride;
        (void)rt->descriptors().create_buffer_srv(h, rt->gpu_memory().native_resource(res), d);
        return h;
    };
    auto make_struct_uav = [&](GpuResourceId res, UINT count, UINT stride) {
        const CpuDescriptorHandle h = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = 0;
        d.Buffer.NumElements = count;
        d.Buffer.StructureByteStride = stride;
        (void)rt->descriptors().create_buffer_uav(h, rt->gpu_memory().native_resource(res), d);
        return h;
    };
    auto make_raw_uav = [&](GpuResourceId res, UINT num_u32) {
        const CpuDescriptorHandle h = *rt->descriptors().allocate_cpu_descriptor(DescriptorHeapKind::CbvSrvUav);
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_R32_TYPELESS;
        d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = 0;
        d.Buffer.NumElements = num_u32;
        d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        (void)rt->descriptors().create_buffer_uav(h, rt->gpu_memory().native_resource(res), d);
        return h;
    };

    const CpuDescriptorHandle seeds_srv = make_struct_srv(seeds_buf, kCrystalCount, sizeof(InstanceSeed));
    const CpuDescriptorHandle static_inst_srv = make_struct_srv(static_inst_buf, kStaticInstanceCount, sizeof(InstanceRecord));
    const CpuDescriptorHandle visible_inst_srv = make_struct_srv(visible_inst_buf, kCrystalCount, sizeof(InstanceRecord));

    const CpuDescriptorHandle visible_inst_uav = make_struct_uav(visible_inst_buf, kCrystalCount, sizeof(InstanceRecord));
    const CpuDescriptorHandle indirect_args_uav = make_raw_uav(indirect_arg_buf, kCrystalCount * 5u);
    const CpuDescriptorHandle indirect_count_uav = make_raw_uav(indirect_count_buf, 1u);

    const CpuDescriptorHandle hud_text_srv = make_struct_srv(hud_text_upload, 256u, sizeof(std::uint32_t));
    const CpuDescriptorHandle hud_graph_srv = make_struct_srv(hud_graph_upload, 120u, sizeof(float));

    SubresourceStateTracker tracker{};
    (void)tracker.register_resource(rt->gpu_memory().native_resource(visible_inst_buf), GpuResourceState::Common);
    (void)tracker.register_resource(rt->gpu_memory().native_resource(indirect_arg_buf), GpuResourceState::Common);
    (void)tracker.register_resource(rt->gpu_memory().native_resource(indirect_count_buf), GpuResourceState::Common);

    kernel::GuestHandle floor_fh{};
    kernel::GuestHandle crystal_fh{};
    StreamAssetId floor_asset{};
    StreamAssetId crystal_asset{};
    if (!force_fallback_only) {
        auto f1 = *krt->filesystem()->open_file_read_only("floor_grid.bin");
        auto f2 = *krt->filesystem()->open_file_read_only("crystal_albedo.bin");
        floor_fh = *krt->handles().insert(f1, kernel::kAccessRead);
        crystal_fh = *krt->handles().insert(f2, kernel::kAccessRead);
        floor_asset = *streamer->request_texture_stream(StreamTextureDesc{
            .width = 256, .height = 256, .mip_levels = 5,
            .priority = StreamPriority::High,
            .file_handle = floor_fh, .byte_count = floor_tex_bytes.size(),
            .debug_name = "floor_grid",
        });
        crystal_asset = *streamer->request_texture_stream(StreamTextureDesc{
            .width = 256, .height = 256, .mip_levels = 5,
            .priority = StreamPriority::Normal,
            .file_handle = crystal_fh, .byte_count = crystal_tex_bytes.size(),
            .debug_name = "crystal_albedo",
        });
    }

    const auto vb_info = *rt->gpu_memory().query_resource(vb_res);
    const auto ib_info = *rt->gpu_memory().query_resource(ib_res);
    const auto fcb_info = *rt->gpu_memory().query_resource(frame_cb_upload);
    const auto static_inst_info = *rt->gpu_memory().query_resource(static_inst_buf);
    const auto hud_text_info = *rt->gpu_memory().query_resource(hud_text_upload);
    const auto hud_graph_info = *rt->gpu_memory().query_resource(hud_graph_upload);

    std::array<float, 120> frametime_ring{};
    std::uint64_t frame_idx = 0;
    std::uint64_t error_count = 0;
    std::uint64_t device_lost_count = 0;
    const auto start_wall = std::chrono::steady_clock::now();
    auto last_minute_wall = start_wall;
    auto last_guest_tick_wall = start_wall;
    std::uint32_t next_minute_idx = 1;
    std::vector<MinuteSample> minute_series{};

    // Record minute 0 baseline sample
    {
        const auto vram0 = rt->device().query_dxgi_memory_budget();
        const auto proc0 = query_process_mem();
        minute_series.push_back(MinuteSample{
            .minute_index = 0,
            .elapsed_sec = 0.0,
            .frames = 0,
            .fps = 0.0,
            .p99_ms = 0.0,
            .working_set_bytes = proc0.working_set_bytes,
            .vram_usage_bytes = vram0.has_value() ? vram0->local_current_usage_bytes : 0ULL,
            .active_resources = rt->gpu_memory().active_resource_count(),
            .active_descriptors = rt->descriptors().metrics().cpu_cbv_srv_uav_in_use,
            .stream_published = 0,
            .stream_evicted = 0,
        });
    }

    FrameDistributionStats cached_steady_stats{};
    std::array<std::string, 10> cached_hud_lines{};
    DxgiMemoryBudgetInfo cached_vram_info{};
    ProcessMemSnapshot cached_proc_mem{};
    DescriptorSystemMetrics cached_desc_stats{};
    AssetStreamerMetrics cached_st_metrics{};
    PipelineCacheMetrics cached_pso_metrics{};

    bool screenshot_saved = false;
    while (swapchain->pump_window_messages()) {
        const auto now_wall = std::chrono::steady_clock::now();
        const double elapsed_sec = std::chrono::duration<double>(now_wall - start_wall).count();
        if (opts.stress_duration_sec > 0) {
            if (elapsed_sec >= static_cast<double>(opts.stress_duration_sec)) {
                break;
            }
        } else if (frame_idx >= opts.frames) {
            break;
        }

        // Only call set_phase on actual phase transitions (never per-frame!)
        if (frame_idx == 0) {
            pacer->set_phase(PacingPhase::Loading);
        } else if (frame_idx == 10) {
            pacer->set_phase(PacingPhase::Warmup);
        } else if (frame_idx == 30) {
            pacer->set_phase(PacingPhase::SteadyState);
        }

        if (opts.stress_duration_sec > 0 && !force_fallback_only && frame_idx > 0 && (frame_idx % 600ULL) == 0ULL) {
            if (crystal_asset.is_valid()) {
                (void)streamer->evict_asset(crystal_asset);
                auto req_res = streamer->request_texture_stream(StreamTextureDesc{
                    .width = 256, .height = 256, .mip_levels = 5,
                    .priority = StreamPriority::Normal,
                    .inline_payload = crystal_tex_bytes,
                    .debug_name = "crystal_churn",
                });
                if (req_res.has_value()) {
                    crystal_asset = *req_res;
                } else {
                    ++error_count;
                    crystal_asset = StreamAssetId{};
                }
            }
        }

        const auto begin_res = pacer->begin_frame(rt->direct_queue(), swapchain.get());
        if (!begin_res.has_value()) {
            ++error_count;
            std::cerr << "begin_frame failed: " << begin_res.error().message << "\n";
            break;
        }
        const core::Timestamp t0 = core::MonotonicClock::now();
        (void)streamer->pump();
        const core::Timestamp t_stream = core::MonotonicClock::now();

        // Throttle full-stack guest payload ticks by wall-clock (once/sec in stress, or frame 0)
        const bool due_guest_tick =
            (frame_idx == 0) ||
            (std::chrono::duration<double>(now_wall - last_guest_tick_wall).count() >= 1.0);
        if (due_guest_tick && guest_mod.is_valid() && guest_args_ptr != nullptr) {
            last_guest_tick_wall = now_wall;
            struct PzM6SceneArgs {
                std::uint64_t file_handle;
                std::uint64_t asset_handle;
                std::uint64_t cmd_stream_ptr;
                std::uint32_t cmd_stream_bytes;
                std::uint32_t file_bytes;
                std::uint32_t frame_index;
                std::uint32_t reserved;
            };
            auto* gargs = static_cast<PzM6SceneArgs*>(guest_args_ptr);
            *gargs = PzM6SceneArgs{0, crystal_asset.value(), 0, 0, 0, static_cast<std::uint32_t>(frame_idx), 0};
            kernel::GuestThreadDesc td{};
            td.module = guest_mod;
            td.entry_point = guest_entry;
            td.arg0 = reinterpret_cast<std::uintptr_t>(gargs);
            auto thr = krt->threads().create_thread(td);
            if (thr.has_value()) {
                (void)krt->threads().join_thread(thr->first, core::Duration{5'000'000'000ULL});
                (void)krt->handles().close(thr->first);
            } else {
                ++error_count;
            }
        }

        const float t_sec = static_cast<float>(frame_idx) * 0.016f;
        const float cam_angle = t_sec * 0.35f;
        const Vec3 eye{std::cos(cam_angle) * 16.0f, 7.5f + 1.5f * std::sin(t_sec * 0.5f), std::sin(cam_angle) * 16.0f};
        const Mat4 view = make_look_at_lh(eye, Vec3{0.0f, 2.2f, 0.0f}, Vec3{0.0f, 1.0f, 0.0f});
        const Mat4 proj = make_perspective_lh(0.95f, static_cast<float>(opts.width) / static_cast<float>(opts.height), 0.1f, 120.0f);

        SceneFrameConstants fcb{};
        fcb.view_proj = mul_mat4(proj, view);
        fcb.light_dir_and_ambient = {0.55f, 0.80f, 0.35f, 0.45f};
        fcb.camera_pos_and_time = {eye.x, eye.y, eye.z, t_sec};
        const std::size_t cb_slot = static_cast<std::size_t>(frame_idx % 4ULL);
        std::memcpy(fcb_info.mapped_cpu_ptr + cb_slot * 256ULL, &fcb, sizeof(fcb));
        const D3D12_GPU_VIRTUAL_ADDRESS frame_cb_va = fcb_info.gpu_va + cb_slot * 256ULL;

        auto* static_recs = reinterpret_cast<InstanceRecord*>(static_inst_info.mapped_cpu_ptr);
        static_recs[0] = InstanceRecord{make_translation_scale({0, 0, 0}, {1, 1, 1}), {0.9f, 0.95f, 1.0f, 1.0f}};
        for (int p = 0; p < 8; ++p) {
            const float a = static_cast<float>(p) * (6.2831853f / 8.0f);
            static_recs[1 + p] = InstanceRecord{
                make_translation_scale({std::cos(a) * 9.5f, 2.5f, std::sin(a) * 9.5f}, {0.9f, 5.0f, 0.9f}, a),
                {0.78f, 0.82f, 0.90f, 1.0f},
            };
        }
        static_recs[9] = InstanceRecord{
            make_translation_scale({0.0f, 2.6f, 0.0f}, {1.8f, 2.4f, 1.8f}, t_sec * 0.9f),
            {0.35f, 0.88f, 1.0f, 1.0f},
        };

        const bool due_hud_refresh =
            (frame_idx == 0) ||
            ((frame_idx % 30ULL) == 0ULL) ||
            (!screenshot_saved && !screenshot_path.empty() && frame_idx >= 35) ||
            (std::chrono::duration<double>(now_wall - last_minute_wall).count() >= 60.0);

        if (due_hud_refresh) {
            cached_steady_stats = pacer->compute_stats(PacingPhase::SteadyState);
            cached_pso_metrics = cache->metrics();
            cached_st_metrics = streamer->metrics();
            if (auto vr = rt->device().query_dxgi_memory_budget(); vr.has_value()) {
                cached_vram_info = *vr;
            }
            cached_desc_stats = rt->descriptors().metrics();
            cached_proc_mem = query_process_mem();

            char buf[128]{};
            std::snprintf(buf, sizeof(buf), "PROJECT ZERO v0.6.0 - SYNTHETIC D3D12 WORKLOAD");
            cached_hud_lines[0] = buf;
            std::snprintf(buf, sizeof(buf), "RES: %ux%u | FiF: %u | Mode: %s",
                opts.width, opts.height, opts.frames_in_flight, opts.use_command_ir ? "CommandIR" : "Direct");
            cached_hud_lines[1] = buf;
            std::snprintf(buf, sizeof(buf), "FPS: %.1f | Frame: %.2f ms (N=%llu)",
                cached_steady_stats.mean_fps, cached_steady_stats.mean_ms,
                static_cast<unsigned long long>(frame_idx + 1));
            cached_hud_lines[2] = buf;
            std::snprintf(buf, sizeof(buf), "P95: %.2f ms | P99: %.2f ms | P99.9: %.2f ms",
                cached_steady_stats.p95_ms, cached_steady_stats.p99_ms, cached_steady_stats.p99_9_ms);
            cached_hud_lines[3] = buf;
            std::snprintf(buf, sizeof(buf), "1%% Low: %.1f FPS | 0.1%% Low: %.1f FPS",
                cached_steady_stats.low_1pct_fps_percentile, cached_steady_stats.low_0_1pct_fps_percentile);
            cached_hud_lines[4] = buf;
            std::snprintf(buf, sizeof(buf), "GPU Cull+Draw: Active | Indirect: %u crystals", kCrystalCount);
            cached_hud_lines[5] = buf;
            std::snprintf(buf, sizeof(buf), "Draws: 10 + Indirect | Dispatches: 1");
            cached_hud_lines[6] = buf;
            std::snprintf(buf, sizeof(buf), "PSO Hits: %llu | Miss: %llu",
                static_cast<unsigned long long>(cached_pso_metrics.cache_hits),
                static_cast<unsigned long long>(cached_pso_metrics.cache_misses));
            cached_hud_lines[7] = buf;
            std::snprintf(buf, sizeof(buf), "Stream Pub: %llu | Evict: %llu | Staging: %llu KiB",
                static_cast<unsigned long long>(cached_st_metrics.published_assets),
                static_cast<unsigned long long>(cached_st_metrics.total_evicted),
                static_cast<unsigned long long>(cached_st_metrics.staging_bytes_in_use / 1024ULL));
            cached_hud_lines[8] = buf;
            std::snprintf(buf, sizeof(buf), "VRAM: %llu/%llu MiB | WS: %llu MiB | Res: %zu",
                static_cast<unsigned long long>(cached_vram_info.local_current_usage_bytes / (1024ULL * 1024ULL)),
                static_cast<unsigned long long>(cached_vram_info.local_budget_bytes / (1024ULL * 1024ULL)),
                static_cast<unsigned long long>(cached_proc_mem.working_set_bytes / (1024ULL * 1024ULL)),
                rt->gpu_memory().active_resource_count());
            cached_hud_lines[9] = buf;

            auto* hud_chars = reinterpret_cast<std::uint8_t*>(hud_text_info.mapped_cpu_ptr);
            std::memset(hud_chars, ' ', 10 * 64);
            for (std::size_t li = 0; li < 10; ++li) {
                const std::size_t len = (std::min)(cached_hud_lines[li].size(), std::size_t{64});
                std::memcpy(hud_chars + li * 64, cached_hud_lines[li].data(), len);
            }
        }
        std::memcpy(hud_graph_info.mapped_cpu_ptr, frametime_ring.data(), frametime_ring.size() * sizeof(float));

        const auto bb_res = swapchain->acquire_back_buffer();
        if (!bb_res.has_value()) {
            ++error_count;
            std::cerr << "acquire_back_buffer failed: " << bb_res.error().message << "\n";
            break;
        }
        const auto bb = *bb_res;
        auto lease_res = rt->command_pool().acquire_context(
            GpuQueueType::Direct, opts.use_command_ir, opts.use_command_ir);
        if (!lease_res.has_value()) {
            ++error_count;
            std::cerr << "acquire_context failed: " << lease_res.error().message << "\n";
            break;
        }
        auto lease = std::move(*lease_res);
        auto& rec = lease.recorder();

        ID3D12DescriptorHeap* srv_heap = rt->descriptors().native_shader_visible_cbv_srv_uav_heap();
        rec.set_descriptor_heaps(std::span<ID3D12DescriptorHeap* const>{&srv_heap, 1});

        // Clear indirect args (20 bytes) and count (4 bytes) to 0 via CopyBufferRegion
        (void)tracker.require_state(rt->gpu_memory().native_resource(indirect_count_buf),
            GpuResourceState::CopyDest, GpuQueueType::Direct);
        (void)tracker.require_state(rt->gpu_memory().native_resource(indirect_arg_buf),
            GpuResourceState::CopyDest, GpuQueueType::Direct);
        (void)tracker.require_state(rt->gpu_memory().native_resource(visible_inst_buf),
            GpuResourceState::UnorderedAccess, GpuQueueType::Direct);
        (void)tracker.emit_barriers(rec);

        rec.copy_buffer_region(rt->gpu_memory().native_resource(indirect_arg_buf), 0,
            rt->gpu_memory().native_resource(zero_4b_upload), 0, 20);
        rec.copy_buffer_region(rt->gpu_memory().native_resource(indirect_count_buf), 0,
            rt->gpu_memory().native_resource(zero_4b_upload), 0, 4);

        (void)tracker.require_state(rt->gpu_memory().native_resource(indirect_arg_buf),
            GpuResourceState::UnorderedAccess, GpuQueueType::Direct);
        (void)tracker.require_state(rt->gpu_memory().native_resource(indirect_count_buf),
            GpuResourceState::UnorderedAccess, GpuQueueType::Direct);
        (void)tracker.emit_barriers(rec);

        const std::array<memory::FenceDependency, 1> in_flight_dep{
            memory::FenceDependency{rt->direct_queue().domain_id(), rt->direct_queue().last_submitted_epoch() + 1ULL},
        };
        auto cull_srv_tbl = *rt->descriptors().publish_transient_table(
            DescriptorHeapKind::CbvSrvUav, std::span<const CpuDescriptorHandle>{&seeds_srv, 1}, in_flight_dep);
        const std::array<CpuDescriptorHandle, 3> cull_uavs{visible_inst_uav, indirect_args_uav, indirect_count_uav};
        auto cull_uav_tbl = *rt->descriptors().publish_transient_table(
            DescriptorHeapKind::CbvSrvUav, cull_uavs, in_flight_dep);

        rec.set_compute_pipeline(cache->native_root_signature(cull_rs), cache->native_pipeline(cull_pso));
        CullConstants cull_cb{
            .instance_count = kCrystalCount,
            .index_count_per_instance = geom.crystal_mesh.index_count,
            .start_index_location = geom.crystal_mesh.start_index,
            .base_vertex_location = geom.crystal_mesh.base_vertex,
            .time_sec = t_sec,
            .orbit_radius = 6.5f,
            .cull_max_distance = 100.0f,
            .camera_pos = {eye.x, eye.y, eye.z, 1.0f},
        };
        rec.set_compute_root_32bit_constants(0, 12, &cull_cb);
        rec.set_compute_root_descriptor_table(1, D3D12_GPU_DESCRIPTOR_HANDLE{cull_srv_tbl.gpu_handle_ptr});
        rec.set_compute_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{cull_uav_tbl.gpu_handle_ptr});
        rec.dispatch(1, 1, 1);

        (void)tracker.require_state(rt->gpu_memory().native_resource(visible_inst_buf),
            GpuResourceState::NonPixelShaderResource, GpuQueueType::Direct);
        (void)tracker.require_state(rt->gpu_memory().native_resource(indirect_arg_buf),
            GpuResourceState::IndirectArgument, GpuQueueType::Direct);
        (void)tracker.require_state(rt->gpu_memory().native_resource(indirect_count_buf),
            GpuResourceState::IndirectArgument, GpuQueueType::Direct);
        (void)tracker.emit_barriers(rec);

        const D3D12_CPU_DESCRIPTOR_HANDLE rtv_d3d = *rt->descriptors().resolve_cpu_handle(scene_rtv);
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv_d3d = *rt->descriptors().resolve_cpu_handle(scene_dsv);
        const std::array<float, 4> clear_col{0.05f, 0.08f, 0.14f, 1.0f};
        rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_d3d, 1}, &dsv_d3d);
        rec.clear_render_target(rtv_d3d, clear_col.data());
        rec.clear_depth_stencil(dsv_d3d, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0);

        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(opts.width), static_cast<float>(opts.height), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, static_cast<LONG>(opts.width), static_cast<LONG>(opts.height)};
        rec.set_viewport_and_scissor(vp, sc);

        D3D12_VERTEX_BUFFER_VIEW vbv{vb_info.gpu_va, static_cast<UINT>(vb_bytes), sizeof(SceneVertex)};
        D3D12_INDEX_BUFFER_VIEW ibv{ib_info.gpu_va, static_cast<UINT>(ib_bytes), DXGI_FORMAT_R32_UINT};
        rec.set_vertex_buffers(0, std::span<const D3D12_VERTEX_BUFFER_VIEW>{&vbv, 1});
        rec.set_index_buffer(&ibv);

        rec.set_graphics_pipeline(cache->native_root_signature(scene_rs), cache->native_pipeline(scene_pso));
        rec.set_graphics_root_cbv(0, frame_cb_va);

        const GpuDescriptorTableHandle floor_tex_gpu = streamer->get_descriptor_or_fallback(floor_asset);
        const GpuDescriptorTableHandle crystal_tex_gpu = streamer->get_descriptor_or_fallback(crystal_asset);
        const auto static_inst_gpu = *rt->descriptors().publish_transient_table(
            DescriptorHeapKind::CbvSrvUav, std::span<const CpuDescriptorHandle>{&static_inst_srv, 1}, in_flight_dep);
        const auto visible_inst_gpu = *rt->descriptors().publish_transient_table(
            DescriptorHeapKind::CbvSrvUav, std::span<const CpuDescriptorHandle>{&visible_inst_srv, 1}, in_flight_dep);

        struct DrawConst { std::uint32_t base_idx; std::uint32_t flags; float uv_scale; float spec; };
        DrawConst dc{0u, 1u, 1.0f, 16.0f};
        rec.set_graphics_root_32bit_constants(1, 4, &dc);
        rec.set_graphics_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{floor_tex_gpu.gpu_handle_ptr});
        rec.set_graphics_root_descriptor_table(3, D3D12_GPU_DESCRIPTOR_HANDLE{static_inst_gpu.gpu_handle_ptr});
        rec.draw_indexed_instanced(geom.floor_mesh.index_count, 1, geom.floor_mesh.start_index, geom.floor_mesh.base_vertex, 0);

        dc = {1u, 1u, 1.0f, 32.0f};
        rec.set_graphics_root_32bit_constants(1, 4, &dc);
        rec.set_graphics_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{crystal_tex_gpu.gpu_handle_ptr});
        rec.draw_indexed_instanced(geom.box_mesh.index_count, 8, geom.box_mesh.start_index, geom.box_mesh.base_vertex, 0);

        dc = {9u, 1u, 1.0f, 64.0f};
        rec.set_graphics_root_32bit_constants(1, 4, &dc);
        rec.draw_indexed_instanced(geom.crystal_mesh.index_count, 1, geom.crystal_mesh.start_index, geom.crystal_mesh.base_vertex, 0);

        dc = {0u, 1u, 1.0f, 64.0f};
        rec.set_graphics_root_32bit_constants(1, 4, &dc);
        rec.set_graphics_root_descriptor_table(3, D3D12_GPU_DESCRIPTOR_HANDLE{visible_inst_gpu.gpu_handle_ptr});
        rec.execute_indirect(
            indirect->native_signature(indirect_sig),
            1u,
            rt->gpu_memory().native_resource(indirect_arg_buf), 0,
            rt->gpu_memory().native_resource(indirect_count_buf), 0);

        const auto hud_text_gpu = *rt->descriptors().publish_transient_table(
            DescriptorHeapKind::CbvSrvUav, std::span<const CpuDescriptorHandle>{&hud_text_srv, 1}, in_flight_dep);
        const auto hud_graph_gpu = *rt->descriptors().publish_transient_table(
            DescriptorHeapKind::CbvSrvUav, std::span<const CpuDescriptorHandle>{&hud_graph_srv, 1}, in_flight_dep);
        rec.set_render_targets(std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{&rtv_d3d, 1}, nullptr);
        rec.set_graphics_pipeline(cache->native_root_signature(hud_rs), cache->native_pipeline(hud_pso));
        const HudConstants hcb{
            .screen_width = opts.width,
            .screen_height = opts.height,
            .line_count = 10u,
            .chars_per_line = 64u,
            .graph_sample_count = 120u,
            .graph_max_ms = 20.0f,
            .panel_alpha = 0.82f,
            .char_scale = (opts.width >= 1920u) ? 2u : 1u,
        };
        rec.set_graphics_root_32bit_constants(0, 8, &hcb);
        rec.set_graphics_root_descriptor_table(1, D3D12_GPU_DESCRIPTOR_HANDLE{hud_text_gpu.gpu_handle_ptr});
        rec.set_graphics_root_descriptor_table(2, D3D12_GPU_DESCRIPTOR_HANDLE{hud_graph_gpu.gpu_handle_ptr});
        rec.draw_instanced(3, 1, 0, 0);

        rec.transition_resource(rt->gpu_memory().native_resource(scene_rt), GpuResourceState::RenderTarget, GpuResourceState::CopySource);
        rec.transition_resource(bb.resource, GpuResourceState::Common, GpuResourceState::CopyDest);
        D3D12_TEXTURE_COPY_LOCATION bb_dst{};
        bb_dst.pResource = bb.resource;
        bb_dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        bb_dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION scene_src{};
        scene_src.pResource = rt->gpu_memory().native_resource(scene_rt);
        scene_src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        scene_src.SubresourceIndex = 0;
        rec.copy_texture_region(bb_dst, 0, 0, 0, scene_src);
        rec.transition_resource(bb.resource, GpuResourceState::CopyDest, GpuResourceState::Common);
        rec.transition_resource(rt->gpu_memory().native_resource(scene_rt), GpuResourceState::CopySource, GpuResourceState::RenderTarget);

        const core::Timestamp t_rec = core::MonotonicClock::now();
        const auto ticket_res = rt->command_pool().submit_and_recycle(std::move(lease), rt->direct_queue());
        if (!ticket_res.has_value()) {
            ++error_count;
            std::cerr << "submit_and_recycle failed: " << ticket_res.error().message << "\n";
            break;
        }
        const auto ticket = *ticket_res;
        const auto pres_res = swapchain->present(ticket.epoch);
        if (!pres_res.has_value()) {
            ++error_count;
            if (pres_res.error().category == core::ErrorCategory::InvalidState) {
                ++device_lost_count;
            }
            std::cerr << "present failed: " << pres_res.error().message << "\n";
            break;
        }
        const auto pres = *pres_res;
        if (pres.device_lost) {
            ++device_lost_count;
            ++error_count;
            break;
        }
        const double frame_ms = pacer->end_frame(begin_res->slot_index, ticket.epoch, begin_res->frame_start_ts);
        frametime_ring[static_cast<std::size_t>(frame_idx % frametime_ring.size())] = static_cast<float>(frame_ms);

        if (!screenshot_saved && !screenshot_path.empty()) {
            const bool ready_for_shot = force_fallback_only
                ? (frame_idx >= 35)
                : (frame_idx >= 40 && cached_st_metrics.published_assets >= 2);
            if (ready_for_shot) {
                (void)rt->direct_queue().wait_for_epoch_cpu(ticket.epoch);
                (void)SwapchainPresenter::capture_resource_to_png(
                    rt->device(), rt->gpu_memory(), rt->direct_queue(), rt->command_pool(),
                    rt->gpu_memory().native_resource(scene_rt),
                    opts.width, opts.height, GpuResourceState::RenderTarget, screenshot_path);
                screenshot_saved = true;
            }
        }

        FrameTelemetrySample sample{};
        sample.frame_index = frame_idx;
        sample.qpc_timestamp_ns = core::MonotonicClock::now().nanoseconds;
        sample.stage_ns[static_cast<std::size_t>(TelemetryStage::FrameTotal)] =
            static_cast<std::uint64_t>(frame_ms * 1'000'000.0);
        sample.stage_ns[static_cast<std::size_t>(TelemetryStage::PacingWait)] = begin_res->pacing_wait_ns;
        sample.stage_ns[static_cast<std::size_t>(TelemetryStage::AssetStreamerPump)] =
            core::elapsed_between(t0, t_stream).nanoseconds;
        sample.stage_ns[static_cast<std::size_t>(TelemetryStage::CommandRecording)] =
            core::elapsed_between(t_stream, t_rec).nanoseconds;
        sample.stage_ns[static_cast<std::size_t>(TelemetryStage::PresentCall)] = pres.present_call_ns;
        sample.render_width = opts.width;
        sample.render_height = opts.height;
        sample.draw_calls = 10u;
        sample.indirect_draw_calls = kCrystalCount;
        sample.dispatch_calls = 1u;
        sample.pso_cache_hits = static_cast<std::uint32_t>(cached_pso_metrics.cache_hits);
        sample.pso_cache_misses = static_cast<std::uint32_t>(cached_pso_metrics.cache_misses);
        sample.streaming_active = static_cast<std::uint32_t>(cached_st_metrics.active_assets);
        sample.streaming_published = static_cast<std::uint32_t>(cached_st_metrics.published_assets);
        sample.streaming_staging_bytes = cached_st_metrics.staging_bytes_in_use;
        sample.dxgi_vram_usage_bytes = cached_vram_info.local_current_usage_bytes;
        sample.dxgi_vram_budget_bytes = cached_vram_info.local_budget_bytes;
        sample.process_working_set_bytes = cached_proc_mem.working_set_bytes;
        sample.process_private_commit_bytes = cached_proc_mem.private_bytes;
        sample.active_gpu_resources = rt->gpu_memory().active_resource_count();
        sample.active_descriptors = cached_desc_stats.cpu_cbv_srv_uav_in_use;
        sample.used_command_ir = opts.use_command_ir;
        sample.occluded = pres.occluded;
        telemetry.record_frame(sample);

        if (std::chrono::duration<double>(now_wall - last_minute_wall).count() >= 60.0) {
            last_minute_wall = now_wall;
            minute_series.push_back(MinuteSample{
                .minute_index = next_minute_idx++,
                .elapsed_sec = elapsed_sec,
                .frames = frame_idx + 1,
                .fps = cached_steady_stats.mean_fps,
                .p99_ms = cached_steady_stats.p99_ms,
                .working_set_bytes = cached_proc_mem.working_set_bytes,
                .vram_usage_bytes = cached_vram_info.local_current_usage_bytes,
                .active_resources = rt->gpu_memory().active_resource_count(),
                .active_descriptors = cached_desc_stats.cpu_cbv_srv_uav_in_use,
                .stream_published = cached_st_metrics.total_published,
                .stream_evicted = cached_st_metrics.total_evicted,
            });
        }

        ++frame_idx;
    }

    (void)rt->direct_queue().wait_for_idle_cpu();
    (void)rt->copy_queue().wait_for_idle_cpu();

    if (!json_out_path.empty()) {
        const auto final_stats = pacer->compute_stats(PacingPhase::SteadyState);
        const double total_elapsed_sec = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - start_wall).count();
        std::ostringstream extra;
        extra << "\"wall_clock_elapsed_sec\": " << total_elapsed_sec << ",\n"
              << "  \"total_frames\": " << frame_idx << ",\n"
              << "  \"errors\": " << error_count << ",\n"
              << "  \"device_lost\": " << device_lost_count << ",\n"
              << "  \"guest_payload_ticks\": " << guest_bridge.ticks_executed << ",\n"
              << "  \"minute_series\": [\n";
        for (std::size_t i = 0; i < minute_series.size(); ++i) {
            const auto& ms = minute_series[i];
            extra << "    {\"minute\": " << ms.minute_index
                  << ", \"elapsed_sec\": " << ms.elapsed_sec
                  << ", \"frames\": " << ms.frames
                  << ", \"fps\": " << ms.fps
                  << ", \"p99_ms\": " << ms.p99_ms
                  << ", \"working_set_bytes\": " << ms.working_set_bytes
                  << ", \"vram_usage_bytes\": " << ms.vram_usage_bytes
                  << ", \"active_resources\": " << ms.active_resources
                  << ", \"active_descriptors\": " << ms.active_descriptors
                  << ", \"stream_published\": " << ms.stream_published
                  << ", \"stream_evicted\": " << ms.stream_evicted << "}";
            if (i + 1 < minute_series.size()) {
                extra << ",";
            }
            extra << "\n";
        }
        extra << "  ]";
        (void)telemetry.export_json(json_out_path, &final_stats, extra.str());
    }

    if (guest_mod.is_valid()) {
        (void)kloader.unload_module(guest_mod);
        (void)kva->release(guest_va_h);
        (void)kphys.release(guest_backing);
    }
    g_scene_bridge = nullptr;

    (void)streamer->shutdown();
    (void)swapchain->shutdown();
    (void)indirect->retire_signature(indirect_sig);
    (void)cache->retire_pipeline(scene_pso);
    (void)cache->retire_pipeline(cull_pso);
    (void)cache->retire_pipeline(hud_pso);
    (void)cache->retire_root_signature(scene_rs);
    (void)cache->retire_root_signature(cull_rs);
    (void)cache->retire_root_signature(hud_rs);
    indirect->shutdown();
    cache->shutdown();

    for (const auto id : {vb_res, ib_res, seeds_buf, static_inst_buf, visible_inst_buf,
                          indirect_arg_buf, indirect_count_buf, zero_4b_upload,
                          frame_cb_upload, hud_text_upload, hud_graph_upload,
                          scene_rt, scene_dsv_tex}) {
        (void)rt->gpu_memory().retire_resource(id, {});
    }
    for (const auto ch : {scene_rtv, scene_dsv, seeds_srv, static_inst_srv, visible_inst_srv,
                          visible_inst_uav, indirect_args_uav, indirect_count_uav,
                          hud_text_srv, hud_graph_srv}) {
        (void)rt->descriptors().free_cpu_descriptor(ch);
    }

    if (floor_fh.is_valid()) {
        (void)krt->handles().close(floor_fh);
    }
    if (crystal_fh.is_valid()) {
        (void)krt->handles().close(crystal_fh);
    }
    (void)krt->shutdown();
    std::filesystem::remove_all(sandbox_root, ec);

    const std::uint64_t iq_errors = rt->device().info_queue_error_count();
    if (opts.debug_layer && iq_errors > 0) {
        std::cerr << "ID3D12InfoQueue reported " << iq_errors << " errors!\n";
        for (const auto& msg : rt->device().drain_info_queue_messages()) {
            std::cerr << "  [D3D12] " << msg << "\n";
        }
        (void)rt->shutdown();
        return 2;
    }
    (void)rt->shutdown();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const AppOptions opts = parse_args(argc, argv);
    if (opts.capture_screenshots) {
        std::error_code ec;
        std::filesystem::create_directories("docs/screenshots", ec);

        AppOptions s1 = opts;
        s1.width = 1920;
        s1.height = 1080;
        s1.frames = 60;
        if (run_scene_session(s1, false, "docs/screenshots/m6_synthetic_scene_1080p_steady.png", "") != 0) {
            return 1;
        }

        AppOptions s2 = opts;
        s2.width = 2560;
        s2.height = 1440;
        s2.frames = 60;
        if (run_scene_session(s2, false, "docs/screenshots/m6_synthetic_scene_1440p_indirect.png", "") != 0) {
            return 1;
        }

        AppOptions s3 = opts;
        s3.width = 1920;
        s3.height = 1080;
        s3.frames = 40;
        if (run_scene_session(s3, true, "docs/screenshots/m6_synthetic_scene_streaming_fallback_vs_mip.png", "") != 0) {
            return 1;
        }
        return 0;
    }

    return run_scene_session(opts, false, opts.screenshot_out, opts.json_out);
}
