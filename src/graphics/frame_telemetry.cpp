// SPDX-License-Identifier: GPL-3.0-or-later
#include <pz/graphics/frame_telemetry.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4127 4201 4324)
#endif
#include <TraceLoggingProvider.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "pz/memory/os_memory_interface.hpp"

namespace {

// Process-wide ETW TraceLogging provider for Project Zero graphics telemetry (ADR-031).
// {7A4E3B11-9C28-4F71-A83B-62194E805C22}
TRACELOGGING_DEFINE_PROVIDER(
    g_pz_graphics_etw_provider,
    "ProjectZero.Graphics.Telemetry",
    (0x7a4e3b11, 0x9c28, 0x4f71, 0xa8, 0x3b, 0x62, 0x19, 0x4e, 0x80, 0x5c, 0x22));

std::mutex g_etw_reg_mutex;
std::uint32_t g_etw_ref_count = 0;

bool acquire_etw_provider() noexcept {
    try {
        std::lock_guard lock(g_etw_reg_mutex);
        if (g_etw_ref_count == 0) {
            const HRESULT hr = TraceLoggingRegister(g_pz_graphics_etw_provider);
            if (FAILED(hr)) {
                return false;
            }
        }
        ++g_etw_ref_count;
        return true;
    } catch (...) {
        return false;
    }
}

void release_etw_provider() noexcept {
    try {
        std::lock_guard lock(g_etw_reg_mutex);
        if (g_etw_ref_count == 0) {
            return;
        }
        --g_etw_ref_count;
        if (g_etw_ref_count == 0) {
            TraceLoggingUnregister(g_pz_graphics_etw_provider);
        }
    } catch (...) {
    }
}

}  // namespace

namespace pz::graphics {

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct FrameTelemetryCollector::Impl {
    FrameTelemetryConfig config{};
    std::atomic<bool> enabled{true};
    bool etw_active{false};

    mutable memory::ContentionMutex mutex{};  // Level 5.5 leaf
    std::vector<FrameTelemetrySample> ring{};
    std::size_t write_cursor{0};
    std::size_t valid_count{0};
    std::uint64_t total_recorded{0};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void FrameTelemetryCollector::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

FrameTelemetryCollector::FrameTelemetryCollector(const FrameTelemetryConfig& config) noexcept {
    try {
        std::unique_ptr<Impl, ImplDeleter> impl(new Impl());
        impl->config = config;
        if (impl->config.ring_capacity == 0) {
            impl->config.ring_capacity = 1;
        }
        impl->enabled.store(config.enabled, std::memory_order_release);
        impl->ring.resize(impl->config.ring_capacity);
        if (config.enable_etw_tracelogging) {
            impl->etw_active = acquire_etw_provider();
        }
        impl_ = std::move(impl);
    } catch (...) {
        impl_.reset();
    }
}

FrameTelemetryCollector::~FrameTelemetryCollector() noexcept {
    if (impl_ && impl_->etw_active) {
        release_etw_provider();
        impl_->etw_active = false;
    }
}

void FrameTelemetryCollector::set_enabled(bool enabled) noexcept {
    if (impl_) {
        impl_->enabled.store(enabled, std::memory_order_release);
    }
}

bool FrameTelemetryCollector::is_enabled() const noexcept {
    return impl_ && impl_->enabled.load(std::memory_order_relaxed);
}

bool FrameTelemetryCollector::etw_registered() const noexcept {
    return impl_ && impl_->etw_active;
}

void FrameTelemetryCollector::record_frame(const FrameTelemetrySample& sample) noexcept {
    if (!impl_ || !impl_->enabled.load(std::memory_order_relaxed)) {
        return;
    }

    {
        std::lock_guard lock(impl_->mutex);  // Level 5.5
        impl_->ring[impl_->write_cursor] = sample;
        impl_->write_cursor = (impl_->write_cursor + 1u) % impl_->ring.size();
        if (impl_->valid_count < impl_->ring.size()) {
            ++impl_->valid_count;
        }
        ++impl_->total_recorded;
    }

    if (impl_->etw_active) {
        TraceLoggingWrite(
            g_pz_graphics_etw_provider,
            "FrameTelemetry",
            TraceLoggingUInt64(sample.frame_index, "FrameIndex"),
            TraceLoggingUInt64(sample.stage_ns[static_cast<std::size_t>(TelemetryStage::FrameTotal)], "FrameTotalNs"),
            TraceLoggingUInt64(sample.stage_ns[static_cast<std::size_t>(TelemetryStage::GpuDirectPass)], "GpuDirectNs"),
            TraceLoggingUInt64(sample.stage_ns[static_cast<std::size_t>(TelemetryStage::PresentCall)], "PresentCallNs"),
            TraceLoggingUInt32(sample.draw_calls, "DrawCalls"),
            TraceLoggingUInt32(sample.indirect_draw_calls, "IndirectDrawCalls"),
            TraceLoggingUInt64(sample.dxgi_vram_usage_bytes, "DxgiVramUsageBytes"),
            TraceLoggingUInt64(sample.process_working_set_bytes, "WorkingSetBytes"));
    }
}

void FrameTelemetryCollector::emit_cpu_marker_begin(std::string_view name) noexcept {
    if (!impl_ || !impl_->enabled.load(std::memory_order_relaxed)) {
        return;
    }
    if (impl_->config.profiler_hooks.zone_begin != nullptr) {
        char buf[128]{};
        const std::size_t n = (std::min)(name.size(), sizeof(buf) - 1u);
        std::memcpy(buf, name.data(), n);
        buf[n] = '\0';
        impl_->config.profiler_hooks.zone_begin(buf);
    }
    if (impl_->etw_active) {
        TraceLoggingWrite(
            g_pz_graphics_etw_provider,
            "CpuMarkerBegin",
            TraceLoggingCountedString(name.data(), static_cast<ULONG>(name.size()), "Name"));
    }
}

void FrameTelemetryCollector::emit_cpu_marker_end() noexcept {
    if (!impl_ || !impl_->enabled.load(std::memory_order_relaxed)) {
        return;
    }
    if (impl_->config.profiler_hooks.zone_end != nullptr) {
        impl_->config.profiler_hooks.zone_end();
    }
    if (impl_->etw_active) {
        TraceLoggingWrite(g_pz_graphics_etw_provider, "CpuMarkerEnd");
    }
}

void FrameTelemetryCollector::emit_frame_mark(std::string_view name) noexcept {
    if (!impl_ || !impl_->enabled.load(std::memory_order_relaxed)) {
        return;
    }
    if (impl_->config.profiler_hooks.frame_mark != nullptr) {
        char buf[128]{};
        const std::size_t n = (std::min)(name.size(), sizeof(buf) - 1u);
        std::memcpy(buf, name.data(), n);
        buf[n] = '\0';
        impl_->config.profiler_hooks.frame_mark(buf);
    }
    if (impl_->etw_active) {
        TraceLoggingWrite(
            g_pz_graphics_etw_provider,
            "FrameMark",
            TraceLoggingCountedString(name.data(), static_cast<ULONG>(name.size()), "Name"));
    }
}

std::optional<FrameTelemetrySample> FrameTelemetryCollector::latest_sample() const noexcept {
    if (!impl_) {
        return std::nullopt;
    }
    std::lock_guard lock(impl_->mutex);
    if (impl_->valid_count == 0) {
        return std::nullopt;
    }
    const std::size_t idx =
        (impl_->write_cursor + impl_->ring.size() - 1u) % impl_->ring.size();
    return impl_->ring[idx];
}

std::vector<FrameTelemetrySample> FrameTelemetryCollector::snapshot_recent(
    std::size_t max_count) const {
    std::vector<FrameTelemetrySample> out;
    if (!impl_ || max_count == 0) {
        return out;
    }
    std::lock_guard lock(impl_->mutex);
    const std::size_t take = (std::min)(max_count, impl_->valid_count);
    out.reserve(take);
    const std::size_t cap = impl_->ring.size();
    const std::size_t start = (impl_->write_cursor + cap - take) % cap;
    for (std::size_t i = 0; i < take; ++i) {
        out.push_back(impl_->ring[(start + i) % cap]);
    }
    return out;
}

std::uint64_t FrameTelemetryCollector::total_recorded_frames() const noexcept {
    if (!impl_) {
        return 0;
    }
    std::lock_guard lock(impl_->mutex);
    return impl_->total_recorded;
}

std::uint32_t FrameTelemetryCollector::ring_capacity() const noexcept {
    return impl_ ? impl_->config.ring_capacity : 0;
}

core::Status FrameTelemetryCollector::export_json(
    std::string_view file_path,
    const FrameDistributionStats* steady_stats,
    std::string_view extra_json_fields) const noexcept {
    if (!impl_ || file_path.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid file_path for FrameTelemetryCollector::export_json"));
    }
    try {
        const std::filesystem::path out_path(file_path);
        if (out_path.has_parent_path()) {
            std::error_code ec;
            std::filesystem::create_directories(out_path.parent_path(), ec);
        }

        const auto recent = snapshot_recent(impl_->config.ring_capacity);
        const std::uint64_t total_frames = total_recorded_frames();

        std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "failed to open telemetry JSON output file"));
        }

        ofs << std::fixed << std::setprecision(4);
        ofs << "{\n";
        ofs << "  \"total_recorded_frames\": " << total_frames << ",\n";
        ofs << "  \"ring_capacity\": " << impl_->config.ring_capacity << ",\n";
        ofs << "  \"etw_registered\": " << (impl_->etw_active ? "true" : "false") << ",\n";

        if (steady_stats != nullptr) {
            ofs << "  \"steady_state_distribution\": {\n";
            ofs << "    \"frame_count\": " << steady_stats->frame_count << ",\n";
            ofs << "    \"total_elapsed_ms\": " << steady_stats->total_elapsed_ms << ",\n";
            ofs << "    \"mean_fps\": " << steady_stats->mean_fps << ",\n";
            ofs << "    \"mean_ms\": " << steady_stats->mean_ms << ",\n";
            ofs << "    \"median_ms\": " << steady_stats->median_ms << ",\n";
            ofs << "    \"p95_ms\": " << steady_stats->p95_ms << ",\n";
            ofs << "    \"p99_ms\": " << steady_stats->p99_ms << ",\n";
            ofs << "    \"p99_9_ms\": " << steady_stats->p99_9_ms << ",\n";
            ofs << "    \"min_ms\": " << steady_stats->min_ms << ",\n";
            ofs << "    \"max_ms\": " << steady_stats->max_ms << ",\n";
            ofs << "    \"variance_ms2\": " << steady_stats->variance_ms2 << ",\n";
            ofs << "    \"low_1pct_fps_percentile\": " << steady_stats->low_1pct_fps_percentile << ",\n";
            ofs << "    \"low_1pct_fps_mean_slowest\": " << steady_stats->low_1pct_fps_mean_slowest << ",\n";
            ofs << "    \"low_0_1pct_fps_percentile\": " << steady_stats->low_0_1pct_fps_percentile << ",\n";
            ofs << "    \"low_0_1pct_fps_mean_slowest\": " << steady_stats->low_0_1pct_fps_mean_slowest << "\n";
            ofs << "  },\n";
        }

        if (!extra_json_fields.empty()) {
            ofs << "  " << extra_json_fields << ",\n";
        }

        ofs << "  \"recent_samples\": [\n";
        for (std::size_t i = 0; i < recent.size(); ++i) {
            const auto& s = recent[i];
            ofs << "    {\"frame\": " << s.frame_index
                << ", \"total_ns\": " << s.stage_ns[static_cast<std::size_t>(TelemetryStage::FrameTotal)]
                << ", \"pacing_ns\": " << s.stage_ns[static_cast<std::size_t>(TelemetryStage::PacingWait)]
                << ", \"rec_ns\": " << s.stage_ns[static_cast<std::size_t>(TelemetryStage::CommandRecording)]
                << ", \"gpu_compute_ns\": " << s.stage_ns[static_cast<std::size_t>(TelemetryStage::GpuComputePass)]
                << ", \"gpu_direct_ns\": " << s.stage_ns[static_cast<std::size_t>(TelemetryStage::GpuDirectPass)]
                << ", \"present_ns\": " << s.stage_ns[static_cast<std::size_t>(TelemetryStage::PresentCall)]
                << ", \"draws\": " << s.draw_calls
                << ", \"indirect\": " << s.indirect_draw_calls
                << ", \"vram_bytes\": " << s.dxgi_vram_usage_bytes
                << ", \"ws_bytes\": " << s.process_working_set_bytes
                << ", \"active_res\": " << s.active_gpu_resources
                << ", \"active_desc\": " << s.active_descriptors
                << ", \"sync_stall_ns\": " << s.sync_stall_ns
                << ", \"res_make_res_ns\": " << s.residency_make_resident_ns
                << ", \"res_evict_ns\": " << s.residency_evict_ns
                << ", \"res_make_res_ops\": " << s.residency_make_resident_ops
                << ", \"res_evict_ops\": " << s.residency_evict_ops
                << ", \"resident_heap_bytes\": " << s.resident_heap_bytes
                << ", \"evicted_heap_bytes\": " << s.evicted_heap_bytes
                << ", \"async_pso_pending\": " << s.async_pso_pending
                << ", \"fallback_pso_draws\": " << s.fallback_pso_draws
                << ", \"parallel_cmd_lists\": " << s.parallel_command_lists
                << ", \"audio_quanta\": " << s.audio_quanta_mixed
                << ", \"audio_underruns\": " << s.audio_underruns
                << ", \"mem_reserved_bytes\": " << s.mem_reserved_bytes
                << ", \"mem_committed_bytes\": " << s.mem_committed_bytes
                << ", \"mem_resident_bytes\": " << s.mem_resident_bytes
                << ", \"mem_mapped_bytes\": " << s.mem_mapped_bytes
                << ", \"mem_actively_accessed_bytes\": " << s.mem_actively_accessed_bytes
                << ", \"heap_free_bytes\": " << s.heap_free_bytes
                << ", \"heap_largest_free_block_bytes\": " << s.heap_largest_free_block_bytes
                << ", \"heap_ext_frag_ratio\": " << s.heap_external_fragmentation_ratio
                << ", \"compat_diag_count\": " << s.compat_diagnostic_count
                << ", \"logical_res_placed_bytes\": " << s.logical_resident_placed_heap_bytes
                << ", \"non_placed_committed_bytes\": " << s.non_placed_committed_gpu_bytes
                << ", \"dxgi_local_bytes\": " << s.actual_dxgi_local_usage_bytes
                << ", \"dxgi_non_local_bytes\": " << s.actual_dxgi_non_local_usage_bytes
                << ", \"driver_meta_overhead_bytes\": " << s.driver_and_metadata_overhead_bytes
                << ", \"dxr_blas_bytes\": " << s.dxr_blas_bytes
                << ", \"dxr_tlas_bytes\": " << s.dxr_tlas_bytes
                << ", \"dxr_scratch_bytes\": " << s.dxr_scratch_bytes
                << ", \"dxr_compaction_saved_bytes\": " << s.dxr_compaction_saved_bytes
                << ", \"dxr_as_build_ns\": " << s.dxr_as_build_ns
                << ", \"dxr_dispatch_rays_ns\": " << s.dxr_dispatch_rays_ns
                << "}" << (i + 1u < recent.size() ? "," : "") << "\n";
        }
        ofs << "  ]\n";
        ofs << "}\n";

        if (!ofs.good()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "error writing telemetry JSON file"));
        }
        return {};
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "exception exporting telemetry JSON"));
    }
}

}  // namespace pz::graphics
