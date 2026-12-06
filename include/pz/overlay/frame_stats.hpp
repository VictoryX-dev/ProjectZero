// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pz::overlay {

// Monotonic nanosecond clock (QueryPerformanceCounter based) for callers that need timestamps
// for FrameStats::record().
[[nodiscard]] std::uint64_t monotonic_now_ns() noexcept;

enum class FrameKind : std::uint8_t {
    Rendered = 0,   // produced by the application (counts towards base FPS)
    Generated = 1,  // produced by a frame generator (counts towards output FPS only)
};

struct FrameStatsConfig {
    // Ring capacity in presented frames, rounded up to a power of two (minimum 64).
    std::uint32_t ring_capacity{8192};
    // Window for the FPS and average frame-time figures.
    std::uint64_t fps_window_ns{1'000'000'000ULL};
    // Window for the 1% / 0.1% lows (bounded additionally by ring_capacity).
    std::uint64_t lows_window_ns{30'000'000'000ULL};
    // Number of most recent frame times returned for the graph.
    std::uint32_t history_points{240};
};

struct FrameLows {
    std::uint32_t sample_count{0};
    // Definition (same as the "mean of the slowest" figures of ADR-030 FrameDistributionStats):
    // low_X = 1000 / mean(slowest ceil(sample_count * X) frame times in ms), at least one sample.
    double low_1pct_fps{0.0};
    double low_0_1pct_fps{0.0};
    // A low is only meaningful with enough samples: 1% needs >= 100, 0.1% needs >= 1000 samples.
    bool valid_1pct{false};
    bool valid_0_1pct{false};
};

struct FrameStatsSnapshot {
    bool has_data{false};  // false when fewer than two presented frames fall into the FPS window

    // Base FPS counts frames rendered by the application only. Output FPS counts rendered and
    // generated frames, i.e. what reaches the display.
    double base_fps{0.0};
    double output_fps{0.0};
    // True when at least one generated frame is inside the FPS window. When false, frame
    // generation is "not active" and output_fps equals base_fps.
    bool frame_generation_active{false};

    // Presented-frame (output) intervals: time between consecutive presented frames.
    double last_frame_ms{0.0};
    double avg_frame_ms{0.0};
    // Intervals between consecutive application-rendered frames.
    double last_base_frame_ms{0.0};
    double avg_base_frame_ms{0.0};

    // Lows of the presented-frame intervals within the lows window.
    FrameLows lows{};

    std::uint64_t total_rendered_frames{0};
    std::uint64_t total_generated_frames{0};

    // Most recent presented-frame intervals in ms, oldest first (bounded by history_points).
    std::vector<float> history_frame_ms{};
};

// Single-writer frame recorder. record() is allocation-free, lock-free and O(1); it must be called
// from one thread (the presenting thread). snapshot() allocates (it builds the history and sorts
// for the lows) and must be called from the same thread as record(), at a low rate (the overlay
// does it at 10 Hz).
class FrameStats {
public:
    explicit FrameStats(const FrameStatsConfig& config = {});

    FrameStats(const FrameStats&) = delete;
    FrameStats& operator=(const FrameStats&) = delete;

    // timestamp_ns must come from a monotonic clock (e.g. monotonic_now_ns()). A timestamp that
    // is older than the previous one is clamped to the previous one.
    void record(std::uint64_t timestamp_ns, FrameKind kind) noexcept;

    // now_ns defines the end of the FPS window; frames older than now_ns - fps_window_ns are not
    // counted, so a stalled application reports has_data == false instead of a stale rate.
    [[nodiscard]] FrameStatsSnapshot snapshot(std::uint64_t now_ns) const;

    void reset() noexcept;

    [[nodiscard]] const FrameStatsConfig& config() const noexcept { return config_; }

private:
    struct Entry {
        std::uint64_t timestamp_ns;
        std::uint8_t kind;
    };

    FrameStatsConfig config_;
    std::vector<Entry> ring_;
    std::size_t mask_{0};
    std::uint64_t count_{0};  // total frames recorded since reset; the writer owns it
    std::uint64_t rendered_total_{0};
    std::uint64_t generated_total_{0};
};

}  // namespace pz::overlay
