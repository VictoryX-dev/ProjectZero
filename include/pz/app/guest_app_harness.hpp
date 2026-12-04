// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/error.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/memory/memory_budget.hpp"

namespace pz::app {

enum class GateStage : std::uint8_t {
    ExecutableValidationAndLoad = 1,
    NativeEntryPointExecution = 2,
    ImportResolutionAndServicesInit = 3,
    GuestDrivenGraphicsInit = 4,
    FirstValidRenderedFrame = 5,
    InteractiveMultiSubsystemLoop = 6,
};

struct GateResultRecord {
    GateStage stage{GateStage::ExecutableValidationAndLoad};
    std::string name{};
    bool passed{false};
    double duration_ms{0.0};
    std::string detail{};
};

struct GuestAppHarnessConfig {
    std::filesystem::path payload_dir{};
    std::filesystem::path save_root{};
    std::filesystem::path asset_root{};
    std::string engine_dll_name{"payload_m8_engine_lib.dll"};
    std::string app_exe_name{"payload_m8_complex_app.exe"};

    memory::ConsoleMemoryProfile memory_profile{memory::ConsoleMemoryProfile::SeriesX_13_5GB};
    std::uint32_t width{1280u};
    std::uint32_t height{720u};
    std::uint32_t object_count{1024u};
    std::uint64_t memory_target_mib{512ULL};
    std::uint64_t residency_cap_mib{256ULL};
    std::uint64_t loop_frames{60ULL};
    std::uint32_t stress_seconds{0u};
    bool enable_debug_layer{false};
    bool enable_gpu_validation{false};
    std::filesystem::path screenshot_out{};
    std::filesystem::path telemetry_json_out{};
};

struct M8MinuteSample {
    std::uint32_t minute{0};
    double elapsed_sec{0.0};
    std::uint64_t frames{0};
    double fps{0.0};
    double p99_ms{0.0};
    std::uint64_t working_set_bytes{0};
    std::uint64_t dxgi_vram_bytes{0};
    std::uint64_t reserved_bytes{0};
    std::uint64_t committed_bytes{0};
    std::uint64_t resident_bytes{0};
    std::uint64_t mapped_bytes{0};
    std::uint64_t actively_accessed_bytes{0};
    std::uint64_t resident_heap_bytes{0};
    std::uint64_t evictions{0};
    std::uint64_t make_residents{0};
    std::uint64_t active_resources{0};
    std::uint64_t save_commits{0};
    std::uint64_t guest_thread_ticks{0};
    std::uint64_t audio_quanta{0};
    std::uint64_t audio_underruns{0};
    std::uint64_t fallback_psos{0};
};

struct GuestAppHarnessSummary {
    bool all_six_gates_passed{false};
    std::array<GateResultRecord, 6> gates{};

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
    std::uint64_t guest_thread_ticks{0};
    std::uint64_t first_frame_non_black_pixels{0};
    std::uint64_t first_frame_checksum{0};

    memory::MemoryFootprintSnapshot memory_footprint{};
    graphics::GpuHeapFragmentationStats heap_fragmentation{};
    std::uint64_t residency_evictions{0};
    std::uint64_t residency_make_residents{0};
    std::vector<M8MinuteSample> minute_series{};
};

// 6-Stage Progressive Guest Application Compatibility Gate Harness (ADR-042).
class GuestApplicationHarness {
public:
    [[nodiscard]] static core::Result<GuestAppHarnessSummary> run(
        const GuestAppHarnessConfig& config) noexcept;
};

}  // namespace pz::app
