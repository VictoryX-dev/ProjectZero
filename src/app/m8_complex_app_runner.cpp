// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

#include "pz/app/guest_app_harness.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/differential_validator.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/shader_translation.hpp"
#include "pz/graphics/swapchain_presenter.hpp"
#include "pz/memory/memory_budget.hpp"

namespace {

bool parse_u32(std::string_view s, std::uint32_t& out) noexcept {
    if (s.empty()) return false;
    char* end = nullptr;
    const unsigned long v = std::strtoul(std::string{s}.c_str(), &end, 10);
    if (end == nullptr || *end != '\0') return false;
    out = static_cast<std::uint32_t>(v);
    return true;
}

bool parse_u64(std::string_view s, std::uint64_t& out) noexcept {
    if (s.empty()) return false;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(std::string{s}.c_str(), &end, 10);
    if (end == nullptr || *end != '\0') return false;
    out = static_cast<std::uint64_t>(v);
    return true;
}

struct RunnerOpts {
    pz::app::GuestAppHarnessConfig harness{};
    std::filesystem::path diff_screenshot_out{};
};

RunnerOpts parse_args(int argc, char** argv) {
    RunnerOpts opts{};
    auto& cfg = opts.harness;
    cfg.payload_dir = PZ_PAYLOAD_DIR;
    cfg.width = 1920u;
    cfg.height = 1080u;
    cfg.object_count = 2048u;
    cfg.memory_target_mib = 1024ULL;
    cfg.residency_cap_mib = 512ULL;
    cfg.loop_frames = 120ULL;

    bool width_set = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        auto next_val = [&]() -> std::string_view {
            return (i + 1 < argc) ? std::string_view{argv[++i]} : std::string_view{};
        };
        if (arg == "--profile") {
            const auto p = next_val();
            if (p == "series_s") {
                cfg.memory_profile = pz::memory::ConsoleMemoryProfile::SeriesS_7_6GB;
                if (!width_set) {
                    cfg.width = 1920u;
                    cfg.height = 1080u;
                }
            } else {
                cfg.memory_profile = pz::memory::ConsoleMemoryProfile::SeriesX_13_5GB;
                if (!width_set) {
                    cfg.width = 2560u;
                    cfg.height = 1440u;
                }
            }
        } else if (arg == "--width") {
            width_set = parse_u32(next_val(), cfg.width);
        } else if (arg == "--height") {
            (void)parse_u32(next_val(), cfg.height);
        } else if (arg == "--object-count") {
            (void)parse_u32(next_val(), cfg.object_count);
        } else if (arg == "--memory-target-mib") {
            (void)parse_u64(next_val(), cfg.memory_target_mib);
        } else if (arg == "--residency-cap-mib") {
            (void)parse_u64(next_val(), cfg.residency_cap_mib);
        } else if (arg == "--headless-frames") {
            (void)parse_u64(next_val(), cfg.loop_frames);
        } else if (arg == "--stress-seconds") {
            (void)parse_u32(next_val(), cfg.stress_seconds);
        } else if (arg == "--debug-layer") {
            std::uint32_t v = 0;
            if (parse_u32(next_val(), v)) {
                cfg.enable_debug_layer = (v != 0u);
                cfg.enable_gpu_validation = (v != 0u);
            }
        } else if (arg == "--screenshot-out") {
            cfg.screenshot_out = std::filesystem::path{next_val()};
        } else if (arg == "--diff-screenshot-out") {
            opts.diff_screenshot_out = std::filesystem::path{next_val()};
        } else if (arg == "--telemetry-json") {
            cfg.telemetry_json_out = std::filesystem::path{next_val()};
        } else if (arg == "--payload-dir") {
            cfg.payload_dir = std::filesystem::path{next_val()};
        }
    }
    return opts;
}

bool save_differential_triptych_png(const std::filesystem::path& out_path) {
    auto rt_res = pz::graphics::GraphicsRuntime::create({});
    auto tr_res = pz::graphics::ShaderTranslator::create();
    if (!rt_res.has_value() || !tr_res.has_value()) return false;
    auto rt = std::move(*rt_res);
    auto tr = std::move(*tr_res);

    const auto rep_res = pz::graphics::DifferentialRenderValidator::run_full_suite(
        *rt, *tr, 256u, 256u, true);
    if (!rep_res.has_value() || !rep_res->all_passed) return false;
    const auto& rep = *rep_res;
    const std::uint32_t w = rep.image_width;
    const std::uint32_t h = rep.image_height;
    if (w == 0u || h == 0u || rep.guest_rgba_image.size() < static_cast<std::size_t>(w) * h * 4u) {
        return false;
    }

    const std::uint32_t out_w = w * 3u;
    const std::uint32_t row_pitch = ((out_w * 4u) + 255u) & ~255u;
    auto tex = *rt->gpu_memory().create_texture_2d({
        .width = out_w, .height = h, .dxgi_format = 28u,
        .use_placed_suballocation = false, .mip_levels = 1,
    });
    auto up = *rt->gpu_memory().allocate_upload_slice(static_cast<std::uint64_t>(row_pitch) * h, 512u);
    auto* dst_base = reinterpret_cast<std::uint8_t*>(up.mapped_cpu_ptr);
    for (std::uint32_t y = 0; y < h; ++y) {
        std::uint8_t* dst_row = dst_base + static_cast<std::size_t>(y) * row_pitch;
        const std::size_t src_off = static_cast<std::size_t>(y) * w * 4u;
        std::memcpy(dst_row + 0u * w * 4u, rep.guest_rgba_image.data() + src_off, w * 4u);
        std::memcpy(dst_row + 1u * w * 4u, rep.native_rgba_image.data() + src_off, w * 4u);
        std::memcpy(dst_row + 2u * w * 4u, rep.diff_heatmap_rgba.data() + src_off, w * 4u);
    }

    auto cpy = *rt->command_pool().acquire_context(pz::graphics::GpuQueueType::Copy);
    D3D12_TEXTURE_COPY_LOCATION dst_loc{.pResource = rt->gpu_memory().native_resource(tex),
        .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = 0};
    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = up.upload_resource;
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src_loc.PlacedFootprint.Offset = up.offset;
    src_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, out_w, h, 1u, row_pitch};
    cpy.recorder().copy_texture_region(dst_loc, 0, 0, 0, src_loc);
    const auto tkt = *rt->command_pool().submit_and_recycle(std::move(cpy), rt->copy_queue());
    rt->gpu_memory().seal_upload_slice(up.slice_token, {{{rt->copy_queue().domain_id(), tkt.epoch}}});
    (void)rt->copy_queue().wait_for_epoch_cpu(tkt.epoch);

    const std::string out_path_str = out_path.string();
    const bool saved = pz::graphics::SwapchainPresenter::capture_resource_to_png(
        rt->device(), rt->gpu_memory(), rt->direct_queue(), rt->command_pool(),
        rt->gpu_memory().native_resource(tex), out_w, h,
        pz::graphics::GpuResourceState::Common, out_path_str).has_value();

    (void)rt->gpu_memory().retire_resource(tex, {});
    (void)rt->shutdown();
    return saved;
}

}  // namespace

int main(int argc, char** argv) {
    RunnerOpts opts = parse_args(argc, argv);
    auto& cfg = opts.harness;

    const auto scratch = std::filesystem::temp_directory_path() / "pz_m8_runner_sandbox";
    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
    std::filesystem::create_directories(scratch, ec);
    cfg.save_root = scratch / "saves";
    cfg.asset_root = scratch / "assets";

    const auto res = pz::app::GuestApplicationHarness::run(cfg);
    if (!res.has_value()) {
        std::cerr << "[m8_runner] Harness failed: " << res.error().message << "\n";
        std::filesystem::remove_all(scratch, ec);
        return 1;
    }

    const auto& s = *res;
    if (!cfg.telemetry_json_out.empty()) {
        if (cfg.telemetry_json_out.has_parent_path()) {
            std::filesystem::create_directories(cfg.telemetry_json_out.parent_path(), ec);
        }
        std::ofstream out(cfg.telemetry_json_out, std::ios::trunc);
        if (out.is_open()) {
            out << "{\n"
                << "  \"all_six_gates_passed\": " << (s.all_six_gates_passed ? "true" : "false") << ",\n"
                << "  \"profile\": \"" << (cfg.memory_profile == pz::memory::ConsoleMemoryProfile::SeriesS_7_6GB ? "series_s" : "series_x") << "\",\n"
                << "  \"total_frames\": " << s.total_frames << ",\n"
                << "  \"wall_clock_elapsed_sec\": " << s.wall_clock_elapsed_sec << ",\n"
                << "  \"mean_fps\": " << s.mean_fps << ",\n"
                << "  \"p95_ms\": " << s.p95_ms << ",\n"
                << "  \"p99_ms\": " << s.p99_ms << ",\n"
                << "  \"p99_9_ms\": " << s.p99_9_ms << ",\n"
                << "  \"fallback_pso_substitutions\": " << s.fallback_pso_substitutions << ",\n"
                << "  \"compatibility_diagnostic_count\": " << s.compatibility_diagnostic_count << ",\n"
                << "  \"d3d12_info_queue_errors\": " << s.d3d12_info_queue_errors << ",\n"
                << "  \"device_lost_count\": " << s.device_lost_count << ",\n"
                << "  \"save_commits\": " << s.save_commits << ",\n"
                << "  \"save_verifications\": " << s.save_verifications << ",\n"
                << "  \"audio_quanta_mixed\": " << s.audio_quanta_mixed << ",\n"
                << "  \"audio_underruns\": " << s.audio_underruns << ",\n"
                << "  \"guest_thread_ticks\": " << s.guest_thread_ticks << ",\n"
                << "  \"first_frame_non_black_pixels\": " << s.first_frame_non_black_pixels << ",\n"
                << "  \"first_frame_checksum\": " << s.first_frame_checksum << ",\n"
                << "  \"residency_evictions\": " << s.residency_evictions << ",\n"
                << "  \"residency_make_residents\": " << s.residency_make_residents << ",\n"
                << "  \"memory_footprint\": {\n"
                << "    \"reserved_bytes\": " << s.memory_footprint.reserved_bytes << ",\n"
                << "    \"committed_bytes\": " << s.memory_footprint.committed_bytes << ",\n"
                << "    \"resident_bytes\": " << s.memory_footprint.resident_bytes << ",\n"
                << "    \"mapped_bytes\": " << s.memory_footprint.mapped_bytes << ",\n"
                << "    \"actively_accessed_bytes\": " << s.memory_footprint.actively_accessed_bytes << ",\n"
                << "    \"dxgi_vram_usage_bytes\": " << s.memory_footprint.dxgi_vram_usage_bytes << ",\n"
                << "    \"process_working_set_bytes\": " << s.memory_footprint.process_working_set_bytes << ",\n"
                << "    \"active_cpu_touch_checksum\": " << s.memory_footprint.cpu_touch_checksum << ",\n"
                << "    \"active_gpu_touch_checksum\": " << s.memory_footprint.gpu_touch_checksum << "\n"
                << "  },\n"
                << "  \"heap_fragmentation\": {\n"
                << "    \"total_heap_capacity_bytes\": " << s.heap_fragmentation.total_heap_capacity_bytes << ",\n"
                << "    \"total_in_use_bytes\": " << s.heap_fragmentation.total_in_use_bytes << ",\n"
                << "    \"total_free_bytes\": " << s.heap_fragmentation.total_free_bytes << ",\n"
                << "    \"largest_free_contiguous_bytes\": " << s.heap_fragmentation.largest_free_contiguous_bytes << ",\n"
                << "    \"free_block_count\": " << s.heap_fragmentation.free_block_count << ",\n"
                << "    \"placed_heap_count\": " << s.heap_fragmentation.placed_heap_count << ",\n"
                << "    \"external_fragmentation_ratio\": " << s.heap_fragmentation.external_fragmentation_ratio << "\n"
                << "  },\n"
                << "  \"minute_series\": [\n";
            for (std::size_t i = 0; i < s.minute_series.size(); ++i) {
                const auto& m = s.minute_series[i];
                out << "    {\"minute\": " << m.minute << ", \"elapsed_sec\": " << m.elapsed_sec
                    << ", \"frames\": " << m.frames << ", \"fps\": " << m.fps << ", \"p99_ms\": " << m.p99_ms
                    << ", \"working_set_bytes\": " << m.working_set_bytes << ", \"dxgi_vram_bytes\": " << m.dxgi_vram_bytes
                    << ", \"reserved_bytes\": " << m.reserved_bytes << ", \"committed_bytes\": " << m.committed_bytes
                    << ", \"resident_bytes\": " << m.resident_bytes << ", \"mapped_bytes\": " << m.mapped_bytes
                    << ", \"actively_accessed_bytes\": " << m.actively_accessed_bytes
                    << ", \"resident_heap_bytes\": " << m.resident_heap_bytes
                    << ", \"evictions\": " << m.evictions << ", \"make_residents\": " << m.make_residents
                    << ", \"active_resources\": " << m.active_resources << ", \"save_commits\": " << m.save_commits
                    << ", \"guest_thread_ticks\": " << m.guest_thread_ticks
                    << ", \"audio_quanta\": " << m.audio_quanta << ", \"audio_underruns\": " << m.audio_underruns
                    << ", \"fallback_psos\": " << m.fallback_psos << "}"
                    << (i + 1 < s.minute_series.size() ? "," : "") << "\n";
            }
            out << "  ],\n"
                << "  \"gates\": [\n";
            for (std::size_t i = 0; i < 6; ++i) {
                const auto& g = s.gates[i];
                out << "    {\"stage\": " << static_cast<unsigned>(g.stage)
                    << ", \"name\": \"" << g.name << "\", \"passed\": " << (g.passed ? "true" : "false")
                    << ", \"duration_ms\": " << g.duration_ms << "}"
                    << (i + 1 < 6 ? "," : "") << "\n";
            }
            out << "  ]\n}\n";
        }
    }

    if (!opts.diff_screenshot_out.empty()) {
        if (!save_differential_triptych_png(opts.diff_screenshot_out)) {
            std::cerr << "[m8_runner] Failed to capture differential triptych PNG\n";
            std::filesystem::remove_all(scratch, ec);
            return 3;
        }
    }

    std::filesystem::remove_all(scratch, ec);
    const bool ok = s.all_six_gates_passed
                 && s.fallback_pso_substitutions == 0
                 && s.device_lost_count == 0
                 && (!cfg.enable_debug_layer || s.d3d12_info_queue_errors == 0);
    return ok ? 0 : 2;
}
