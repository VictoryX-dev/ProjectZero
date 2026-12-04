// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/graphics/frame_pacer.hpp"

namespace pz::graphics {

// All 13 mandatory runtime telemetry stages (ADR-031).
enum class TelemetryStage : std::uint8_t {
    FrameTotal = 0,
    PacingWait = 1,
    GuestCommandBuildAndValidate = 2,
    CommandRecording = 3,
    DescriptorPublication = 4,
    CoherencySync = 5,
    AssetStreamerPump = 6,
    PipelineCacheOps = 7,
    QueueSubmit = 8,
    GpuComputePass = 9,
    GpuDirectPass = 10,
    PresentCall = 11,
    DxgiFrameStats = 12,
    Count = 13,
};

[[nodiscard]] constexpr std::string_view telemetry_stage_name(TelemetryStage stage) noexcept {
    switch (stage) {
        case TelemetryStage::FrameTotal: return "frame_total";
        case TelemetryStage::PacingWait: return "pacing_wait";
        case TelemetryStage::GuestCommandBuildAndValidate: return "guest_cmd_build_validate";
        case TelemetryStage::CommandRecording: return "command_recording";
        case TelemetryStage::DescriptorPublication: return "descriptor_publication";
        case TelemetryStage::CoherencySync: return "coherency_sync";
        case TelemetryStage::AssetStreamerPump: return "asset_streamer_pump";
        case TelemetryStage::PipelineCacheOps: return "pipeline_cache_ops";
        case TelemetryStage::QueueSubmit: return "queue_submit";
        case TelemetryStage::GpuComputePass: return "gpu_compute_pass";
        case TelemetryStage::GpuDirectPass: return "gpu_direct_pass";
        case TelemetryStage::PresentCall: return "present_call";
        case TelemetryStage::DxgiFrameStats: return "dxgi_frame_stats";
        default: return "unknown";
    }
}

struct FrameTelemetrySample {
    std::uint64_t frame_index{0};
    std::uint64_t qpc_timestamp_ns{0};
    std::array<std::uint64_t, static_cast<std::size_t>(TelemetryStage::Count)> stage_ns{};

    std::uint32_t render_width{0};
    std::uint32_t render_height{0};
    std::uint32_t draw_calls{0};
    std::uint32_t indirect_draw_calls{0};
    std::uint32_t dispatch_calls{0};
    std::uint32_t pso_cache_hits{0};
    std::uint32_t pso_cache_misses{0};

    std::uint32_t streaming_active{0};
    std::uint32_t streaming_published{0};
    std::uint64_t streaming_staging_bytes{0};

    std::uint64_t coherency_upload_bytes{0};
    std::uint64_t coherency_vp_calls{0};
    std::uint64_t coherency_faults{0};

    std::uint64_t dxgi_vram_usage_bytes{0};
    std::uint64_t dxgi_vram_budget_bytes{0};
    std::uint64_t process_working_set_bytes{0};
    std::uint64_t process_private_commit_bytes{0};
    std::uint64_t active_gpu_resources{0};
    std::uint64_t active_descriptors{0};

    bool used_command_ir{false};
    bool occluded{false};

    // Milestone 7 high-scale, residency pressure, async PSO & services counters (ADR-033..036)
    std::uint64_t sync_stall_ns{0};
    std::uint64_t residency_make_resident_ns{0};
    std::uint64_t residency_evict_ns{0};
    std::uint32_t residency_make_resident_ops{0};
    std::uint32_t residency_evict_ops{0};
    std::uint64_t resident_heap_bytes{0};
    std::uint64_t evicted_heap_bytes{0};
    std::uint32_t async_pso_pending{0};
    std::uint32_t fallback_pso_draws{0};
    std::uint32_t parallel_command_lists{1};
    std::uint32_t audio_quanta_mixed{0};
    std::uint32_t audio_underruns{0};

    // Milestone 8 5-category memory, placed-heap fragmentation & compatibility diagnostics (ADR-041)
    std::uint64_t mem_reserved_bytes{0};
    std::uint64_t mem_committed_bytes{0};
    std::uint64_t mem_resident_bytes{0};
    std::uint64_t mem_mapped_bytes{0};
    std::uint64_t mem_actively_accessed_bytes{0};
    std::uint64_t heap_free_bytes{0};
    std::uint64_t heap_largest_free_block_bytes{0};
    double heap_external_fragmentation_ratio{0.0};
    std::uint64_t compat_diagnostic_count{0};

    // Milestone 9 ResidencyOverheadBreakdown (ADR-047): logical placed-heap vs DXGI/WDDM delta
    std::uint64_t logical_resident_placed_heap_bytes{0};
    std::uint64_t non_placed_committed_gpu_bytes{0};
    std::uint64_t actual_dxgi_local_usage_bytes{0};
    std::uint64_t actual_dxgi_non_local_usage_bytes{0};
    std::uint64_t driver_and_metadata_overhead_bytes{0};

    // Milestone 10 Production DXR Telemetry (ADR-049)
    std::uint64_t dxr_blas_bytes{0};
    std::uint64_t dxr_tlas_bytes{0};
    std::uint64_t dxr_scratch_bytes{0};
    std::uint64_t dxr_compaction_saved_bytes{0};
    std::uint64_t dxr_as_build_ns{0};
    std::uint64_t dxr_dispatch_rays_ns{0};
};

// Optional zero-dependency compile-time Tracy C-API hook seam (ADR-031):
// Project Zero evaluates Tracy as a compile-time optional hook without bundling
// third-party sources. When a host build defines PZ_ENABLE_TRACY_HOOKS and links
// TracyClient, these function pointers can be bound at startup; otherwise zero-cost no-op.
struct ExternalProfilerHooks {
    void (*zone_begin)(const char* name) noexcept {nullptr};
    void (*zone_end)() noexcept {nullptr};
    void (*frame_mark)(const char* name) noexcept {nullptr};
};

struct FrameTelemetryConfig {
    std::uint32_t ring_capacity{2048};  // Fixed bounded ring -> O(1) memory over 30+ min runs
    bool enabled{true};
    bool enable_etw_tracelogging{true};
    bool enable_pix_markers{true};
    ExternalProfilerHooks profiler_hooks{};
};

class FrameTelemetryCollector {
public:
    explicit FrameTelemetryCollector(const FrameTelemetryConfig& config = {}) noexcept;
    ~FrameTelemetryCollector() noexcept;

    FrameTelemetryCollector(const FrameTelemetryCollector&) = delete;
    FrameTelemetryCollector& operator=(const FrameTelemetryCollector&) = delete;

    void set_enabled(bool enabled) noexcept;
    [[nodiscard]] bool is_enabled() const noexcept;
    [[nodiscard]] bool etw_registered() const noexcept;

    void record_frame(const FrameTelemetrySample& sample) noexcept;

    void emit_cpu_marker_begin(std::string_view name) noexcept;
    void emit_cpu_marker_end() noexcept;
    void emit_frame_mark(std::string_view name = "MainFrame") noexcept;

    [[nodiscard]] std::optional<FrameTelemetrySample> latest_sample() const noexcept;
    [[nodiscard]] std::vector<FrameTelemetrySample> snapshot_recent(
        std::size_t max_count = 256) const;
    [[nodiscard]] std::uint64_t total_recorded_frames() const noexcept;
    [[nodiscard]] std::uint32_t ring_capacity() const noexcept;

    // Exports bounded recent ring + optional FrameDistributionStats + custom JSON object
    // into a deterministic UTF-8 JSON file.
    [[nodiscard]] core::Status export_json(
        std::string_view file_path,
        const FrameDistributionStats* steady_stats = nullptr,
        std::string_view extra_json_fields = {}) const noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
