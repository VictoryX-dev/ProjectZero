// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>

#include <pz/core/checked_math.hpp>
#include <pz/kernel/timer_and_timeline.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace pz::kernel {

Deadline Deadline::after(core::Duration rel) noexcept {
    const auto now = core::MonotonicClock::now();
    const auto sum = core::checked_add<std::uint64_t>(now.nanoseconds, rel.nanoseconds);
    if (!sum.has_value()) {
        return Deadline{core::Timestamp{(std::numeric_limits<std::uint64_t>::max)()}};
    }
    return Deadline{core::Timestamp{*sum}};
}

Deadline Deadline::at(core::Timestamp abs) noexcept {
    return Deadline{abs};
}

core::Duration Deadline::remaining() const noexcept {
    const auto now = core::MonotonicClock::now();
    if (target.nanoseconds <= now.nanoseconds) {
        return core::Duration{0};
    }
    return core::Duration{target.nanoseconds - now.nanoseconds};
}

bool Deadline::expired() const noexcept {
    return core::MonotonicClock::now().nanoseconds >= target.nanoseconds;
}

bool high_resolution_waitable_timer_supported() noexcept {
    static const bool supported = []() noexcept -> bool {
        HANDLE h = CreateWaitableTimerExW(
            nullptr,
            nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION | CREATE_WAITABLE_TIMER_MANUAL_RESET,
            TIMER_ALL_ACCESS);
        if (h != nullptr) {
            CloseHandle(h);
            return true;
        }
        return false;
    }();
    return supported;
}

struct KernelTimer::ControlBlock {
    std::mutex cb_mutex{};
    KernelTimer* timer{nullptr};
};

class TimerScheduler {
public:
    struct ScheduledItem {
        std::uint64_t target_ns{0};
        std::uint64_t generation{0};
        std::shared_ptr<KernelTimer::ControlBlock> cb{};

        bool operator>(const ScheduledItem& other) const noexcept {
            return target_ns > other.target_ns;
        }
    };

    static TimerScheduler& instance() noexcept {
        static TimerScheduler scheduler{};
        return scheduler;
    }

    [[nodiscard]] bool using_high_res() const noexcept { return using_high_res_; }

    void schedule(
        std::uint64_t target_ns,
        std::uint64_t generation,
        std::shared_ptr<KernelTimer::ControlBlock> cb) noexcept {
        bool need_wake = false;
        {
            std::lock_guard lock(mutex_);
            if (stopping_) {
                return;
            }
            if (heap_.empty() || target_ns < heap_.top().target_ns) {
                need_wake = true;
            }
            try {
                heap_.push(ScheduledItem{target_ns, generation, std::move(cb)});
            } catch (...) {
                return;
            }
        }
        if (need_wake && wake_event_ != nullptr) {
            SetEvent(wake_event_);
        }
    }

private:
    TimerScheduler() noexcept {
        hr_timer_ = CreateWaitableTimerExW(
            nullptr,
            nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION | CREATE_WAITABLE_TIMER_MANUAL_RESET,
            TIMER_ALL_ACCESS);
        if (hr_timer_ != nullptr) {
            using_high_res_ = true;
        } else {
            hr_timer_ = CreateWaitableTimerExW(
                nullptr,
                nullptr,
                CREATE_WAITABLE_TIMER_MANUAL_RESET,
                TIMER_ALL_ACCESS);
            using_high_res_ = false;
        }
        wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (hr_timer_ != nullptr && wake_event_ != nullptr) {
            worker_ = std::thread([this]() noexcept { run_loop(); });
        }
    }

    ~TimerScheduler() noexcept {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        if (wake_event_ != nullptr) {
            SetEvent(wake_event_);
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        if (hr_timer_ != nullptr) {
            CloseHandle(hr_timer_);
            hr_timer_ = nullptr;
        }
        if (wake_event_ != nullptr) {
            CloseHandle(wake_event_);
            wake_event_ = nullptr;
        }
    }

    void run_loop() noexcept {
        HANDLE wait_handles[2] = {wake_event_, hr_timer_};
        std::vector<ScheduledItem> due_batch;
        try {
            due_batch.reserve(64);
        } catch (...) {
        }

        for (;;) {
            due_batch.clear();
            bool has_next = false;
            std::uint64_t next_target_ns = 0;

            {
                std::lock_guard lock(mutex_);
                if (stopping_) {
                    return;
                }
                const std::uint64_t now_ns = core::MonotonicClock::now().nanoseconds;
                while (!heap_.empty() && heap_.top().target_ns <= now_ns) {
                    try {
                        due_batch.push_back(heap_.top());
                    } catch (...) {
                        break;
                    }
                    heap_.pop();
                }
                if (!heap_.empty()) {
                    has_next = true;
                    next_target_ns = heap_.top().target_ns;
                }
            }

            // Fire due timers strictly outside scheduler mutex.
            for (const auto& item : due_batch) {
                if (!item.cb) {
                    continue;
                }
                std::lock_guard cb_lock(item.cb->cb_mutex);
                if (item.cb->timer != nullptr) {
                    item.cb->timer->on_scheduled_fire(
                        item.generation,
                        core::Timestamp{item.target_ns});
                }
            }

            if (!due_batch.empty()) {
                continue;
            }

            if (!has_next) {
                (void)WaitForSingleObject(wake_event_, INFINITE);
                continue;
            }

            const std::uint64_t now_ns = core::MonotonicClock::now().nanoseconds;
            if (next_target_ns <= now_ns) {
                continue;
            }

            const std::uint64_t wait_ns = next_target_ns - now_ns;
            const std::uint64_t wait_100ns_u = (std::max<std::uint64_t>)(1ULL, (wait_ns + 99ULL) / 100ULL);
            const auto max_i64 = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>((std::min)(wait_100ns_u, max_i64));
            (void)SetWaitableTimer(hr_timer_, &due, 0, nullptr, nullptr, FALSE);
            (void)WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        }
    }

    HANDLE hr_timer_{nullptr};
    HANDLE wake_event_{nullptr};
    bool using_high_res_{false};
    std::mutex mutex_{};
    bool stopping_{false};
    std::priority_queue<ScheduledItem, std::vector<ScheduledItem>, std::greater<ScheduledItem>> heap_{};
    std::thread worker_{};
};

KernelTimer::KernelTimer(TimerMode mode) noexcept
    : WaitableObject(KernelObjectType::Timer), mode_(mode) {
    try {
        control_block_ = std::make_shared<ControlBlock>();
        control_block_->timer = this;
    } catch (...) {
        control_block_.reset();
    }
}

KernelTimer::~KernelTimer() {
    if (control_block_) {
        std::lock_guard cb_lock(control_block_->cb_mutex);
        control_block_->timer = nullptr;
    }
}

core::Status KernelTimer::set_relative(core::Duration delay, core::Duration period) noexcept {
    const auto dl = Deadline::after(delay);
    return set_absolute(dl.target, period);
}

core::Status KernelTimer::set_absolute(core::Timestamp target, core::Duration period) noexcept {
    if (!control_block_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "KernelTimer control block allocation failed"));
    }

    std::uint64_t gen = 0;
    {
        std::lock_guard lock(state_mutex_);
        signaled_ = false;
        period_ = period;
        gen = ++arm_generation_;
    }

    TimerScheduler::instance().schedule(target.nanoseconds, gen, control_block_);
    return {};
}

void KernelTimer::cancel() noexcept {
    std::lock_guard lock(state_mutex_);
    ++arm_generation_;
    period_ = core::Duration{0};
}

void KernelTimer::reset() noexcept {
    std::lock_guard lock(state_mutex_);
    signaled_ = false;
}

bool KernelTimer::is_signaled() const noexcept {
    std::lock_guard lock(state_mutex_);
    return signaled_;
}

std::uint64_t KernelTimer::fire_count() const noexcept {
    std::lock_guard lock(state_mutex_);
    return fire_count_;
}

bool KernelTimer::using_high_resolution_timer() const noexcept {
    return TimerScheduler::instance().using_high_res();
}

bool KernelTimer::can_satisfy_unlocked(std::uint64_t /*waiter_thread_id*/) const noexcept {
    return signaled_;
}

bool KernelTimer::commit_satisfy_unlocked(std::uint64_t /*waiter_thread_id*/) noexcept {
    if (mode_ == TimerMode::AutoReset) {
        signaled_ = false;
    }
    return false;  // Not abandoned
}

void KernelTimer::on_scheduled_fire(
    std::uint64_t expected_generation,
    core::Timestamp fired_target) noexcept {
    bool rearm = false;
    std::uint64_t next_target_ns = 0;
    std::uint64_t gen = expected_generation;

    {
        std::lock_guard lock(state_mutex_);
        if (arm_generation_ != expected_generation) {
            return;
        }
        signaled_ = true;
        ++fire_count_;
        // Wake waiters (for AutoReset, commit_satisfy_unlocked clears signaled_ on first winner).
        notify_waiters_unlocked(true);

        if (period_.nanoseconds > 0) {
            const auto now_ns = core::MonotonicClock::now().nanoseconds;
            const auto candidate = core::checked_add<std::uint64_t>(
                fired_target.nanoseconds, period_.nanoseconds);
            if (candidate.has_value()) {
                next_target_ns = (*candidate > now_ns) ? *candidate : (now_ns + period_.nanoseconds);
                rearm = true;
            }
        }
    }

    if (rearm && control_block_) {
        TimerScheduler::instance().schedule(next_target_ns, gen, control_block_);
    }
}

MultiDomainTimelineHost::MultiDomainTimelineHost() noexcept {
    for (auto& e : epochs_) {
        e.store(0, std::memory_order_relaxed);
    }
}

std::size_t MultiDomainTimelineHost::domain_index(memory::CompletionDomainId domain) const noexcept {
    if (domain == cpu_domain_) {
        return 0;
    }
    if (domain == graphics_domain_) {
        return 1;
    }
    if (domain == compute_domain_) {
        return 2;
    }
    if (domain == copy_domain_) {
        return 3;
    }
    return kDomainCount;
}

core::Status MultiDomainTimelineHost::advance_domain(
    memory::CompletionDomainId domain,
    std::uint64_t completed_epoch) noexcept {
    const std::size_t idx = domain_index(domain);
    if (idx >= kDomainCount) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "unknown CompletionDomainId"));
    }

    std::uint64_t cur = epochs_[idx].load(std::memory_order_acquire);
    for (;;) {
        if (completed_epoch < cur) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "timeline epoch cannot regress backwards"));
        }
        if (completed_epoch == cur) {
            return {};
        }
        if (epochs_[idx].compare_exchange_weak(
                cur, completed_epoch, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return {};
        }
    }
}

core::Result<std::uint64_t> MultiDomainTimelineHost::completed_epoch(
    memory::CompletionDomainId domain) const noexcept {
    const std::size_t idx = domain_index(domain);
    if (idx >= kDomainCount) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "unknown CompletionDomainId"));
    }
    return epochs_[idx].load(std::memory_order_acquire);
}

CpuCompletionTimeline::CpuCompletionTimeline(MultiDomainTimelineHost& host) noexcept
    : host_(host) {}

std::uint64_t CpuCompletionTimeline::allocate_work_ticket() noexcept {
    return next_ticket_.fetch_add(1, std::memory_order_acq_rel);
}

core::Status CpuCompletionTimeline::complete_work_ticket(std::uint64_t ticket) noexcept {
    const std::uint64_t issued_limit = next_ticket_.load(std::memory_order_acquire);
    if (ticket == 0 || ticket >= issued_limit) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "CPU work ticket was never allocated"));
    }

    std::uint64_t new_watermark = 0;
    bool watermark_advanced = false;

    {
        std::lock_guard lock(mutex_);
        if (ticket <= contiguous_completed_watermark_ || out_of_order_completed_.contains(ticket)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "CPU work ticket was already completed"));
        }

        try {
            out_of_order_completed_.insert(ticket);
        } catch (...) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "failed to record out-of-order CPU work ticket"));
        }

        while (!out_of_order_completed_.empty() &&
               *out_of_order_completed_.begin() == contiguous_completed_watermark_ + 1ULL) {
            ++contiguous_completed_watermark_;
            out_of_order_completed_.erase(out_of_order_completed_.begin());
            watermark_advanced = true;
        }
        new_watermark = contiguous_completed_watermark_;
    }

    // Advance ONLY the Cpu domain strictly outside internal lock; never touch GPU/Compute/Copy.
    if (watermark_advanced) {
        return host_.advance_domain(host_.cpu_domain(), new_watermark);
    }
    return {};
}

std::uint64_t CpuCompletionTimeline::contiguous_completed_epoch() const noexcept {
    std::lock_guard lock(mutex_);
    return contiguous_completed_watermark_;
}

bool CpuCompletionTimeline::is_ticket_complete(std::uint64_t ticket) const noexcept {
    if (ticket == 0) {
        return false;
    }
    std::lock_guard lock(mutex_);
    return ticket <= contiguous_completed_watermark_ || out_of_order_completed_.contains(ticket);
}

std::size_t CpuCompletionTimeline::pending_out_of_order_count() const noexcept {
    std::lock_guard lock(mutex_);
    return out_of_order_completed_.size();
}

}  // namespace pz::kernel
