// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

#include "pz/app/m10_integrated_app.hpp"

int main(int argc, char** argv) {
    pz::app::M10FlagshipConfig cfg{};
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        auto next_val = [&](std::string& out) {
            if (i + 1 < argc) out = argv[++i];
        };
        auto next_u64 = [&](std::uint64_t& out) {
            if (i + 1 < argc) out = std::strtoull(argv[++i], nullptr, 10);
        };
        auto next_u32 = [&](std::uint32_t& out) {
            if (i + 1 < argc) out = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        };

        if (arg == "--profile") next_val(cfg.profile);
        else if (arg == "--width") next_u32(cfg.width);
        else if (arg == "--height") next_u32(cfg.height);
        else if (arg == "--memory-target-mib") next_u64(cfg.memory_target_mib);
        else if (arg == "--residency-cap-mib") next_u64(cfg.residency_cap_mib);
        else if (arg == "--headless-frames") next_u64(cfg.headless_frames);
        else if (arg == "--stress-seconds") next_u64(cfg.stress_seconds);
        else if (arg == "--debug-layer") {
            std::uint32_t v = 0;
            next_u32(v);
            cfg.enable_debug_layer = (v != 0u);
        } else if (arg == "--gbv") {
            std::uint32_t v = 0;
            next_u32(v);
            cfg.enable_gpu_validation = (v != 0u);
        } else if (arg == "--screenshot-out") {
            std::string p;
            next_val(p);
            cfg.screenshot_out = p;
        } else if (arg == "--diff-screenshot-out") {
            std::string p;
            next_val(p);
            cfg.diff_screenshot_out = p;
        } else if (arg == "--telemetry-json") {
            std::string p;
            next_val(p);
            cfg.telemetry_json_out = p;
        }
    }

    const auto summary = pz::app::M10IntegratedApp::run(cfg);
    std::cout << "passed=" << (summary.passed ? "true" : "false")
              << " frames=" << summary.total_frames
              << " fps=" << summary.mean_fps
              << " tlas_updates=" << summary.raytracing_metrics.tlas_updates
              << " blas_compactions=" << summary.raytracing_metrics.blas_compactions
              << " dispatch_rays=" << summary.raytracing_metrics.dispatch_rays_calls
              << " fallbacks=" << summary.fallback_pso_substitutions
              << " d3d12_errors=" << summary.d3d12_info_queue_errors
              << " detail=" << summary.detail << "\n";
    return summary.passed ? 0 : 1;
}
