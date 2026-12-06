// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/overlay/frame_stats.hpp"

#include <algorithm>
#include <cmath>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace pz::overlay {

std::uint64_t monotonic_now_ns() noexcept {
    static const std::uint64_t freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return static_cast<std::uint64_t>(f.QuadPart);
    }();
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    const auto ticks = static_cast<std::uint64_t>(c.QuadPart);
    // Split to avoid overflow of ticks * 1e9.
    return (ticks / freq) * 1'000'000'000ULL + ((ticks % freq) * 1'000'000'000ULL) / freq;
}

namespace {

std::size_t round_up_pow2(std::uint32_t v) noexcept {
    std::size_t p = 64;
    while (p < v) {
        p <<= 1;
    }
    return p;
}

// intervals_ms is reordered by this function.
FrameLows compute_lows(std::vector<double>& intervals_ms) {
    FrameLows lows{};
    lows.sample_count = static_cast<std::uint32_t>(intervals_ms.size());
    if (intervals_ms.empty()) {
        return lows;
    }
    std::sort(intervals_ms.begin(), intervals_ms.end(), std::greater<double>());
    const auto mean_slowest = [&](double fraction) {
        auto k = static_cast<std::size_t>(
            std::ceil(static_cast<double>(intervals_ms.size()) * fraction));
        k = std::clamp<std::size_t>(k, 1, intervals_ms.size());
        double sum = 0.0;
        for (std::size_t i = 0; i < k; ++i) {
            sum += intervals_ms[i];
        }
        const double mean = sum / static_cast<double>(k);
        return mean > 0.0 ? 1000.0 / mean : 0.0;
    };
    lows.low_1pct_fps = mean_slowest(0.01);
    lows.low_0_1pct_fps = mean_slowest(0.001);
    lows.valid_1pct = intervals_ms.size() >= 100;
    lows.valid_0_1pct = intervals_ms.size() >= 1000;
    return lows;
}

}  // namespace

FrameStats::FrameStats(const FrameStatsConfig& config) : config_(config) {
    const std::size_t cap = round_up_pow2(config.ring_capacity);
    config_.ring_capacity = static_cast<std::uint32_t>(cap);
    ring_.assign(cap, Entry{0, 0});
    mask_ = cap - 1;
}

void FrameStats::record(std::uint64_t timestamp_ns, FrameKind kind) noexcept {
    if (count_ > 0) {
        const std::uint64_t prev = ring_[(count_ - 1) & mask_].timestamp_ns;
        timestamp_ns = std::max(timestamp_ns, prev);
    }
    ring_[count_ & mask_] = Entry{timestamp_ns, static_cast<std::uint8_t>(kind)};
    ++count_;
    if (kind == FrameKind::Rendered) {
        ++rendered_total_;
    } else {
        ++generated_total_;
    }
}

void FrameStats::reset() noexcept {
    count_ = 0;
    rendered_total_ = 0;
    generated_total_ = 0;
}

FrameStatsSnapshot FrameStats::snapshot(std::uint64_t now_ns) const {
    FrameStatsSnapshot s{};
    s.total_rendered_frames = rendered_total_;
    s.total_generated_frames = generated_total_;
    if (count_ == 0) {
        return s;
    }
    const std::uint64_t available = std::min<std::uint64_t>(count_, ring_.size());
    const auto at = [&](std::uint64_t back) -> const Entry& {  // back = 0 is the newest frame
        return ring_[(count_ - 1 - back) & mask_];
    };
    const std::uint64_t newest_ts = at(0).timestamp_ns;
    const std::uint64_t end_ns = std::max(now_ns, newest_ts);

    // --- FPS window -------------------------------------------------------------------------
    const std::uint64_t fps_start = end_ns > config_.fps_window_ns ? end_ns - config_.fps_window_ns : 0;
    std::uint64_t n_all = 0;
    std::uint64_t n_rendered = 0;
    std::uint64_t first_all = 0;
    std::uint64_t last_all = 0;
    std::uint64_t first_rendered = 0;
    std::uint64_t last_rendered = 0;
    for (std::uint64_t b = 0; b < available; ++b) {
        const Entry& e = at(b);
        if (e.timestamp_ns <= fps_start && fps_start != 0) {
            break;
        }
        if (n_all == 0) {
            last_all = e.timestamp_ns;
        }
        first_all = e.timestamp_ns;
        ++n_all;
        if (e.kind == static_cast<std::uint8_t>(FrameKind::Rendered)) {
            if (n_rendered == 0) {
                last_rendered = e.timestamp_ns;
            }
            first_rendered = e.timestamp_ns;
            ++n_rendered;
        }
    }
    s.frame_generation_active = (n_all - n_rendered) > 0;
    if (n_all >= 2 && last_all > first_all) {
        s.has_data = true;
        const double span_s = static_cast<double>(last_all - first_all) * 1e-9;
        s.output_fps = static_cast<double>(n_all - 1) / span_s;
        s.avg_frame_ms = span_s * 1000.0 / static_cast<double>(n_all - 1);
    }
    if (n_rendered >= 2 && last_rendered > first_rendered) {
        const double span_s = static_cast<double>(last_rendered - first_rendered) * 1e-9;
        s.base_fps = static_cast<double>(n_rendered - 1) / span_s;
        s.avg_base_frame_ms = span_s * 1000.0 / static_cast<double>(n_rendered - 1);
    }

    // --- last intervals ---------------------------------------------------------------------
    if (available >= 2) {
        s.last_frame_ms = static_cast<double>(at(0).timestamp_ns - at(1).timestamp_ns) * 1e-6;
    }
    {
        std::uint64_t newest_r = 0;
        bool have_newest = false;
        for (std::uint64_t b = 0; b < available; ++b) {
            const Entry& e = at(b);
            if (e.kind != static_cast<std::uint8_t>(FrameKind::Rendered)) {
                continue;
            }
            if (!have_newest) {
                newest_r = e.timestamp_ns;
                have_newest = true;
            } else {
                s.last_base_frame_ms = static_cast<double>(newest_r - e.timestamp_ns) * 1e-6;
                break;
            }
        }
    }

    // --- lows and history -------------------------------------------------------------------
    const std::uint64_t lows_start =
        end_ns > config_.lows_window_ns ? end_ns - config_.lows_window_ns : 0;
    std::vector<double> intervals;
    intervals.reserve(static_cast<std::size_t>(available));
    for (std::uint64_t b = 0; b + 1 < available; ++b) {
        const Entry& e = at(b);
        if (e.timestamp_ns < lows_start) {
            break;
        }
        intervals.push_back(static_cast<double>(e.timestamp_ns - at(b + 1).timestamp_ns) * 1e-6);
    }
    // intervals[0] is the newest. History oldest first, bounded.
    const std::size_t hist = std::min<std::size_t>(config_.history_points, intervals.size());
    s.history_frame_ms.resize(hist);
    for (std::size_t i = 0; i < hist; ++i) {
        s.history_frame_ms[hist - 1 - i] = static_cast<float>(intervals[i]);
    }
    s.lows = compute_lows(intervals);
    return s;
}

}  // namespace pz::overlay
