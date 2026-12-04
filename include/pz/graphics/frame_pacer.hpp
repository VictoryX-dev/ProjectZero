// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <memory>

#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/graphics/gpu_queues.hpp"
#include "pz/graphics/swapchain_presenter.hpp"

namespace pz::graphics {

enum class PacingPhase : std::uint8_t {
    Loading = 0,
    Warmup = 1,
    SteadyState = 2,
    Count = 3,
};

struct FramePacerConfig {
    std::uint32_t frames_in_flight{2};  // 1, 2, or 3
    std::uint32_t target_fps{0};        // 0 = Uncapped, 30, 60, 120, or custom
    bool wait_on_dxgi_latency_object{true};
};

// Complete frame-time distribution (ADR-030):
// NEVER excludes slow frames. Reports BOTH percentile-based (1000 / P99, 1000 / P99.9)
// AND mean-of-slowest-1%/0.1% low FPS explicitly.
struct FrameDistributionStats {
    PacingPhase phase{PacingPhase::SteadyState};
    std::uint64_t frame_count{0};
    double total_elapsed_ms{0.0};
    double mean_fps{0.0};
    double mean_ms{0.0};
    double median_ms{0.0};
    double p95_ms{0.0};
    double p99_ms{0.0};
    double p99_9_ms{0.0};
    double min_ms{0.0};
    double max_ms{0.0};
    double variance_ms2{0.0};
    double low_1pct_fps_percentile{0.0};
    double low_1pct_fps_mean_slowest{0.0};
    double low_0_1pct_fps_percentile{0.0};
    double low_0_1pct_fps_mean_slowest{0.0};
    bool used_bounded_histogram{false};
};

struct FramePacerBeginResult {
    std::uint64_t frame_index{0};
    std::uint32_t slot_index{0};
    std::uint64_t pacing_wait_ns{0};
    core::Timestamp frame_start_ts{};
};

class FramePacer {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<FramePacer>> create(
        const FramePacerConfig& config = {}) noexcept;

    ~FramePacer() noexcept;

    FramePacer(const FramePacer&) = delete;
    FramePacer& operator=(const FramePacer&) = delete;

    void set_phase(PacingPhase phase) noexcept;
    [[nodiscard]] PacingPhase phase() const noexcept;

    void set_target_fps(std::uint32_t target_fps) noexcept;
    [[nodiscard]] std::uint32_t target_fps() const noexcept;
    [[nodiscard]] std::uint32_t frames_in_flight() const noexcept;
    [[nodiscard]] bool high_res_timer_supported() const noexcept;

    // Waits strictly on the oldest in-flight slot epoch (frames_in_flight frames ago,
    // NEVER wait_for_gpu_idle()), optionally waits on DXGI frame-latency waitable object,
    // and enforces target_fps using per-handle CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
    // (zero busy-spin loops, zero timeBeginPeriod calls).
    [[nodiscard]] core::Result<FramePacerBeginResult> begin_frame(
        GpuQueueContext& direct_queue,
        SwapchainPresenter* presenter = nullptr) noexcept;

    // Records frame completion (never drops slow frames!) and stamps the slot epoch.
    // Returns measured frame-to-frame duration in milliseconds.
    double end_frame(
        std::uint32_t slot_index,
        std::uint64_t submitted_direct_epoch,
        core::Timestamp frame_start_ts) noexcept;

    // Directly records an externally timed frame duration (ms) into a phase window.
    void record_external_sample_ms(PacingPhase phase, double frame_ms) noexcept;

    [[nodiscard]] FrameDistributionStats compute_stats(PacingPhase phase) const noexcept;
    void reset_phase_stats(PacingPhase phase) noexcept;
    void reset_all_stats() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit FramePacer(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
