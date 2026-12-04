// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "pz/graphics/advanced_graphics.hpp"
#include "pz/graphics/differential_validator.hpp"
#include "pz/graphics/frame_telemetry.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/raytracing.hpp"
#include "pz/memory/memory_budget.hpp"

namespace pz::app {

struct M10FlagshipConfig {
    std::string profile{"series_x"};
    std::uint32_t width{2560};
    std::uint32_t height{1440};
    std::uint64_t memory_target_mib{6144};
    std::uint64_t residency_cap_mib{2560};
    std::uint64_t headless_frames{60};
    std::uint64_t stress_seconds{0};
    bool enable_debug_layer{false};
    bool enable_gpu_validation{false};
    std::filesystem::path external_shader_dir{};
    std::filesystem::path screenshot_out{};
    std::filesystem::path diff_screenshot_out{};
    std::filesystem::path telemetry_json_out{};
};

struct M10MinuteSample {
    std::uint32_t minute{0};
    double elapsed_sec{0.0};
    double fps{0.0};
    double p99_ms{0.0};
    std::uint64_t committed_bytes{0};
    std::uint64_t actively_accessed_bytes{0};
    std::uint64_t resident_bytes{0};
    std::uint64_t dxgi_local_bytes{0};
    std::uint64_t working_set_bytes{0};
    std::uint64_t active_blas_count{0};
    std::uint64_t active_tlas_count{0};
    std::uint64_t blas_bytes{0};
    std::uint64_t tlas_bytes{0};
    std::uint64_t scratch_in_flight_bytes{0};
    std::uint64_t tlas_updates{0};
    std::uint64_t blas_compactions{0};
    std::uint64_t dispatch_rays_calls{0};
    std::uint64_t audio_underruns{0};
};

struct M10FlagshipSummary {
    bool passed{false};
    std::string profile{};
    std::uint64_t total_frames{0};
    double wall_clock_elapsed_sec{0.0};
    double mean_fps{0.0};
    double p95_ms{0.0};
    double p99_ms{0.0};
    double p99_9_ms{0.0};

    std::uint64_t fallback_pso_substitutions{0};
    std::uint64_t compatibility_diagnostic_count{0};
    std::uint64_t d3d12_info_queue_errors{0};
    std::uint64_t device_lost_count{0};

    std::uint64_t save_commits{0};
    std::uint64_t save_verifications{0};
    std::uint64_t audio_quanta_mixed{0};
    std::uint64_t audio_underruns{0};

    std::uint64_t first_frame_non_black_pixels{0};
    std::uint64_t first_frame_checksum{0};
    std::uint64_t residency_evictions{0};
    std::uint64_t residency_make_residents{0};

    bool differential_suite_passed{false};
    std::uint32_t differential_pass_count{0};
    std::uint64_t differential_max_diff{0};

    graphics::RaytracingMetrics raytracing_metrics{};
    graphics::AdvancedGraphicsMetrics advanced_metrics{};
    memory::MemoryFootprintSnapshot memory_footprint{};
    graphics::ResidencyOverheadBreakdown residency_overhead{};
    std::vector<M10MinuteSample> minute_series{};
    std::string detail{};
};

class M10IntegratedApp {
public:
    [[nodiscard]] static M10FlagshipSummary run(const M10FlagshipConfig& config) noexcept;
    [[nodiscard]] static bool export_summary_json(
        const M10FlagshipSummary& summary,
        const std::filesystem::path& json_path) noexcept;
};

}  // namespace pz::app
