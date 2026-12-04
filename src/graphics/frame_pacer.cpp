// SPDX-License-Identifier: GPL-3.0-or-later
#include <pz/graphics/frame_pacer.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <mutex>
#include <vector>

#include "pz/memory/os_memory_interface.hpp"

namespace pz::graphics {

namespace {

constexpr std::size_t kExactSampleCap = 65536;

// Fixed-size high-resolution histogram (3,701 buckets, ~59 KiB per phase):
//   [0, 10 ms)       : 10 us buckets   (0..999)
//   [10, 100 ms)     : 100 us buckets  (1000..1899)
//   [100, 1000 ms)   : 1 ms buckets    (1900..2799)
//   [1000, 10000 ms) : 10 ms buckets   (2800..3699)
//   [10000 ms, +inf) : overflow bucket (3700)
// Guarantees O(1) memory across 30+ minute uncapped runs while NEVER dropping slow frames!
constexpr std::size_t kHistogramBuckets = 3701;

struct HistogramBucket {
    std::uint64_t count{0};
    double sum_ms{0.0};
};

[[nodiscard]] std::size_t ms_to_bucket(double ms) noexcept {
    if (ms <= 0.0) {
        return 0;
    }
    if (ms < 10.0) {
        const auto idx = static_cast<std::size_t>(ms * 100.0);
        return (std::min)(idx, static_cast<std::size_t>(999));
    }
    if (ms < 100.0) {
        const auto idx = 1000u + static_cast<std::size_t>((ms - 10.0) * 10.0);
        return (std::min)(idx, static_cast<std::size_t>(1899));
    }
    if (ms < 1000.0) {
        const auto idx = 1900u + static_cast<std::size_t>(ms - 100.0);
        return (std::min)(idx, static_cast<std::size_t>(2799));
    }
    if (ms < 10000.0) {
        const auto idx = 2800u + static_cast<std::size_t>((ms - 1000.0) * 0.1);
        return (std::min)(idx, static_cast<std::size_t>(3699));
    }
    return 3700u;
}

[[nodiscard]] double bucket_midpoint_ms(std::size_t b) noexcept {
    if (b < 1000u) {
        return (static_cast<double>(b) + 0.5) * 0.01;
    }
    if (b < 1900u) {
        return 10.0 + (static_cast<double>(b - 1000u) + 0.5) * 0.1;
    }
    if (b < 2800u) {
        return 100.0 + (static_cast<double>(b - 1900u) + 0.5);
    }
    if (b < 3700u) {
        return 1000.0 + (static_cast<double>(b - 2800u) + 0.5) * 10.0;
    }
    return 10000.0;
}

struct PhaseAccumulator {
    std::uint64_t count{0};
    double total_ms{0.0};
    double welford_mean{0.0};
    double welford_m2{0.0};
    double min_ms{(std::numeric_limits<double>::max)()};
    double max_ms{0.0};
    bool overflowed_exact{false};

    std::vector<double> exact_samples{};
    std::array<HistogramBucket, kHistogramBuckets> hist{};

    void reset() noexcept {
        count = 0;
        total_ms = 0.0;
        welford_mean = 0.0;
        welford_m2 = 0.0;
        min_ms = (std::numeric_limits<double>::max)();
        max_ms = 0.0;
        overflowed_exact = false;
        exact_samples.clear();
        hist.fill(HistogramBucket{});
    }

    void add(double ms) noexcept {
        const double clamped = (ms < 0.0) ? 0.0 : ms;
        ++count;
        total_ms += clamped;

        const double delta = clamped - welford_mean;
        welford_mean += delta / static_cast<double>(count);
        const double delta2 = clamped - welford_mean;
        welford_m2 += delta * delta2;

        if (clamped < min_ms) {
            min_ms = clamped;
        }
        if (clamped > max_ms) {
            max_ms = clamped;
        }

        const std::size_t b = ms_to_bucket(clamped);
        ++hist[b].count;
        hist[b].sum_ms += clamped;

        if (!overflowed_exact) {
            if (exact_samples.size() < kExactSampleCap) {
                try {
                    exact_samples.push_back(clamped);
                } catch (...) {
                    overflowed_exact = true;
                }
            } else {
                overflowed_exact = true;
            }
        }
    }

    [[nodiscard]] double histogram_percentile(double q) const noexcept {
        if (count == 0) {
            return 0.0;
        }
        const std::uint64_t target = static_cast<std::uint64_t>(
            std::ceil(q * static_cast<double>(count)));
        const std::uint64_t rank = (std::max)(std::uint64_t{1}, (std::min)(target, count));
        std::uint64_t running = 0;
        for (std::size_t b = 0; b < kHistogramBuckets; ++b) {
            running += hist[b].count;
            if (running >= rank) {
                return hist[b].count > 0 ? (hist[b].sum_ms / static_cast<double>(hist[b].count))
                                         : bucket_midpoint_ms(b);
            }
        }
        return max_ms;
    }

    [[nodiscard]] double histogram_slowest_mean(double fraction) const noexcept {
        if (count == 0) {
            return 0.0;
        }
        const std::uint64_t slowest_n = (std::max)(
            std::uint64_t{1},
            static_cast<std::uint64_t>(std::ceil(fraction * static_cast<double>(count))));
        std::uint64_t remaining = slowest_n;
        double sum = 0.0;
        for (std::size_t i = kHistogramBuckets; i > 0 && remaining > 0; --i) {
            const auto& bk = hist[i - 1u];
            if (bk.count == 0) {
                continue;
            }
            if (bk.count <= remaining) {
                sum += bk.sum_ms;
                remaining -= bk.count;
            } else {
                const double avg = bk.sum_ms / static_cast<double>(bk.count);
                sum += avg * static_cast<double>(remaining);
                remaining = 0;
            }
        }
        return sum / static_cast<double>(slowest_n);
    }

    [[nodiscard]] FrameDistributionStats summarize(PacingPhase p) const noexcept {
        FrameDistributionStats st{};
        st.phase = p;
        st.frame_count = count;
        if (count == 0) {
            return st;
        }

        st.total_elapsed_ms = total_ms;
        st.mean_ms = welford_mean;
        st.mean_fps = (total_ms > 0.0) ? (static_cast<double>(count) * 1000.0 / total_ms) : 0.0;
        st.min_ms = min_ms;
        st.max_ms = max_ms;
        st.variance_ms2 = (count > 1) ? (welford_m2 / static_cast<double>(count - 1u)) : 0.0;

        double slowest_1pct_ms = 0.0;
        double slowest_0_1pct_ms = 0.0;

        if (!overflowed_exact && exact_samples.size() == count) {
            st.used_bounded_histogram = false;
            try {
                std::vector<double> sorted = exact_samples;
                std::sort(sorted.begin(), sorted.end());
                const auto pick = [&](double q) -> double {
                    const double pos = q * static_cast<double>(sorted.size() - 1u);
                    const auto lo = static_cast<std::size_t>(std::floor(pos));
                    const auto hi = static_cast<std::size_t>(std::ceil(pos));
                    const double frac = pos - static_cast<double>(lo);
                    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
                };
                st.median_ms = pick(0.50);
                st.p95_ms = pick(0.95);
                st.p99_ms = pick(0.99);
                st.p99_9_ms = pick(0.999);

                const auto tail_mean = [&](double frac) -> double {
                    const std::size_t n = (std::max)(
                        std::size_t{1},
                        static_cast<std::size_t>(std::ceil(frac * static_cast<double>(sorted.size()))));
                    double s = 0.0;
                    for (std::size_t i = sorted.size() - n; i < sorted.size(); ++i) {
                        s += sorted[i];
                    }
                    return s / static_cast<double>(n);
                };
                slowest_1pct_ms = tail_mean(0.01);
                slowest_0_1pct_ms = tail_mean(0.001);
            } catch (...) {
                st.used_bounded_histogram = true;
                st.median_ms = histogram_percentile(0.50);
                st.p95_ms = histogram_percentile(0.95);
                st.p99_ms = histogram_percentile(0.99);
                st.p99_9_ms = histogram_percentile(0.999);
                slowest_1pct_ms = histogram_slowest_mean(0.01);
                slowest_0_1pct_ms = histogram_slowest_mean(0.001);
            }
        } else {
            st.used_bounded_histogram = true;
            st.median_ms = histogram_percentile(0.50);
            st.p95_ms = histogram_percentile(0.95);
            st.p99_ms = histogram_percentile(0.99);
            st.p99_9_ms = histogram_percentile(0.999);
            slowest_1pct_ms = histogram_slowest_mean(0.01);
            slowest_0_1pct_ms = histogram_slowest_mean(0.001);
        }

        st.low_1pct_fps_percentile = (st.p99_ms > 0.0) ? (1000.0 / st.p99_ms) : 0.0;
        st.low_1pct_fps_mean_slowest = (slowest_1pct_ms > 0.0) ? (1000.0 / slowest_1pct_ms) : 0.0;
        st.low_0_1pct_fps_percentile = (st.p99_9_ms > 0.0) ? (1000.0 / st.p99_9_ms) : 0.0;
        st.low_0_1pct_fps_mean_slowest =
            (slowest_0_1pct_ms > 0.0) ? (1000.0 / slowest_0_1pct_ms) : 0.0;
        return st;
    }
};

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct FramePacer::Impl {
    FramePacerConfig config{};
    HANDLE waitable_timer{nullptr};
    bool high_res_timer{false};

    mutable memory::ContentionMutex mutex{};  // Level 5.5 leaf
    PacingPhase active_phase{PacingPhase::Loading};
    std::uint32_t target_fps{0};
    std::uint64_t next_frame_index{0};
    std::array<std::uint64_t, 3> slot_epochs{0, 0, 0};
    std::uint64_t next_target_deadline_ns{0};
    core::Timestamp last_end_ts{};
    bool has_last_end{false};

    std::array<PhaseAccumulator, static_cast<std::size_t>(PacingPhase::Count)> phases{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void FramePacer::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

FramePacer::FramePacer(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

FramePacer::~FramePacer() noexcept {
    if (impl_ && impl_->waitable_timer != nullptr) {
        CloseHandle(impl_->waitable_timer);
        impl_->waitable_timer = nullptr;
    }
}

core::Result<std::unique_ptr<FramePacer>> FramePacer::create(
    const FramePacerConfig& config) noexcept {
    if (config.frames_in_flight < 1 || config.frames_in_flight > 3) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "FramePacerConfig::frames_in_flight must be 1, 2, or 3"));
    }
    try {
        std::unique_ptr<Impl, ImplDeleter> impl(new Impl());
        impl->config = config;
        impl->target_fps = config.target_fps;

        // Per-handle high-resolution waitable timer — ZERO timeBeginPeriod calls (ADR-021/ADR-030)!
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
        impl->waitable_timer = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (impl->waitable_timer != nullptr) {
            impl->high_res_timer = true;
        } else {
            impl->waitable_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
            impl->high_res_timer = false;
        }
        if (impl->waitable_timer == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "CreateWaitableTimerExW failed in FramePacer::create",
                static_cast<std::uint32_t>(GetLastError())));
        }

        return std::unique_ptr<FramePacer>(new FramePacer(std::move(impl)));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory creating FramePacer"));
    }
}

void FramePacer::set_phase(PacingPhase phase) noexcept {
    if (!impl_) {
        return;
    }
    std::lock_guard lock(impl_->mutex);
    if (impl_->active_phase == phase) {
        return;
    }
    impl_->active_phase = phase;
    impl_->has_last_end = false;
    impl_->next_target_deadline_ns = 0;
}

PacingPhase FramePacer::phase() const noexcept {
    if (!impl_) {
        return PacingPhase::Loading;
    }
    std::lock_guard lock(impl_->mutex);
    return impl_->active_phase;
}

void FramePacer::set_target_fps(std::uint32_t target_fps) noexcept {
    if (!impl_) {
        return;
    }
    std::lock_guard lock(impl_->mutex);
    if (impl_->target_fps == target_fps) {
        return;
    }
    impl_->target_fps = target_fps;
    impl_->next_target_deadline_ns = 0;
}

std::uint32_t FramePacer::target_fps() const noexcept {
    if (!impl_) {
        return 0;
    }
    std::lock_guard lock(impl_->mutex);
    return impl_->target_fps;
}

std::uint32_t FramePacer::frames_in_flight() const noexcept {
    return impl_ ? impl_->config.frames_in_flight : 0;
}

bool FramePacer::high_res_timer_supported() const noexcept {
    return impl_ && impl_->high_res_timer;
}

core::Result<FramePacerBeginResult> FramePacer::begin_frame(
    GpuQueueContext& direct_queue,
    SwapchainPresenter* presenter) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "FramePacer is not initialized"));
    }

    const core::Timestamp wait_t0 = core::MonotonicClock::now();

    std::uint64_t frame_idx = 0;
    std::uint32_t slot = 0;
    std::uint64_t wait_epoch = 0;
    std::uint32_t fps_cap = 0;
    std::uint64_t deadline_ns = 0;
    {
        std::lock_guard lock(impl_->mutex);
        frame_idx = impl_->next_frame_index++;
        slot = static_cast<std::uint32_t>(frame_idx % impl_->config.frames_in_flight);
        wait_epoch = impl_->slot_epochs[slot];
        fps_cap = impl_->target_fps;
        deadline_ns = impl_->next_target_deadline_ns;
    }

    // 1. Wait ONLY on the oldest in-flight frame slot (NEVER wait_for_gpu_idle()!),
    // strictly outside all locks!
    if (wait_epoch != 0) {
        auto st = direct_queue.wait_for_epoch_cpu(wait_epoch);
        if (!st.has_value()) {
            return std::unexpected(st.error());
        }
    }

    // 2. Wait on DXGI frame-latency waitable object if attached (outside locks!).
    if (presenter != nullptr && impl_->config.wait_on_dxgi_latency_object) {
        auto st = presenter->wait_for_frame_latency();
        if (!st.has_value()) {
            return std::unexpected(st.error());
        }
    }

    // 3. Enforce target FPS cadence using per-handle high-res waitable timer (ZERO busy-spin!).
    if (fps_cap > 0) {
        const std::uint64_t period_ns = 1'000'000'000ULL / static_cast<std::uint64_t>(fps_cap);
        const std::uint64_t now_ns = core::MonotonicClock::now().nanoseconds;
        if (deadline_ns > now_ns) {
            const std::uint64_t remaining_ns = deadline_ns - now_ns;
            if (remaining_ns >= 100ULL && impl_->waitable_timer != nullptr) {
                LARGE_INTEGER due{};
                due.QuadPart = -static_cast<LONGLONG>(remaining_ns / 100ULL);
                if (SetWaitableTimerEx(impl_->waitable_timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
                    (void)WaitForSingleObject(impl_->waitable_timer, INFINITE);
                }
            }
        }
        const std::uint64_t after_ns = core::MonotonicClock::now().nanoseconds;
        const std::uint64_t next_dl =
            (deadline_ns != 0 && deadline_ns + period_ns > after_ns)
                ? (deadline_ns + period_ns)
                : (after_ns + period_ns);
        std::lock_guard lock(impl_->mutex);
        impl_->next_target_deadline_ns = next_dl;
    }

    const core::Timestamp wait_t1 = core::MonotonicClock::now();
    const std::uint64_t pacing_wait_ns =
        core::elapsed_between(wait_t0, wait_t1).nanoseconds;

    return FramePacerBeginResult{
        .frame_index = frame_idx,
        .slot_index = slot,
        .pacing_wait_ns = pacing_wait_ns,
        .frame_start_ts = wait_t1,
    };
}

double FramePacer::end_frame(
    std::uint32_t slot_index,
    std::uint64_t submitted_direct_epoch,
    core::Timestamp frame_start_ts) noexcept {
    if (!impl_) {
        return 0.0;
    }
    const core::Timestamp now = core::MonotonicClock::now();

    std::lock_guard lock(impl_->mutex);
    if (slot_index < impl_->slot_epochs.size()) {
        impl_->slot_epochs[slot_index] = submitted_direct_epoch;
    }

    const core::Timestamp base_ts = impl_->has_last_end ? impl_->last_end_ts : frame_start_ts;
    impl_->last_end_ts = now;
    impl_->has_last_end = true;

    const std::uint64_t dt_ns = core::elapsed_between(base_ts, now).nanoseconds;
    const double dt_ms = static_cast<double>(dt_ns) / 1'000'000.0;
    impl_->phases[static_cast<std::size_t>(impl_->active_phase)].add(dt_ms);
    return dt_ms;
}

void FramePacer::record_external_sample_ms(PacingPhase phase, double frame_ms) noexcept {
    if (!impl_) {
        return;
    }
    const auto idx = static_cast<std::size_t>(phase);
    if (idx >= impl_->phases.size()) {
        return;
    }
    std::lock_guard lock(impl_->mutex);
    impl_->phases[idx].add(frame_ms);
}

FrameDistributionStats FramePacer::compute_stats(PacingPhase phase) const noexcept {
    if (!impl_) {
        return FrameDistributionStats{};
    }
    const auto idx = static_cast<std::size_t>(phase);
    if (idx >= impl_->phases.size()) {
        return FrameDistributionStats{};
    }
    std::lock_guard lock(impl_->mutex);
    return impl_->phases[idx].summarize(phase);
}

void FramePacer::reset_phase_stats(PacingPhase phase) noexcept {
    if (!impl_) {
        return;
    }
    const auto idx = static_cast<std::size_t>(phase);
    if (idx >= impl_->phases.size()) {
        return;
    }
    std::lock_guard lock(impl_->mutex);
    impl_->phases[idx].reset();
    if (impl_->active_phase == phase) {
        impl_->has_last_end = false;
    }
}

void FramePacer::reset_all_stats() noexcept {
    if (!impl_) {
        return;
    }
    std::lock_guard lock(impl_->mutex);
    for (auto& p : impl_->phases) {
        p.reset();
    }
    impl_->has_last_end = false;
    impl_->next_target_deadline_ns = 0;
}

}  // namespace pz::graphics
