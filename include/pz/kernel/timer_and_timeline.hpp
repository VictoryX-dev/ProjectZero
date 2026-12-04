// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <pz/core/error.hpp>
#include <pz/core/time.hpp>
#include <pz/kernel/kernel_object.hpp>
#include <pz/memory/os_memory_interface.hpp>
#include <pz/memory/retirement_manager.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>

namespace pz::kernel {

struct Deadline {
    core::Timestamp target{};

    [[nodiscard]] static Deadline after(core::Duration rel) noexcept;
    [[nodiscard]] static Deadline at(core::Timestamp abs) noexcept;

    [[nodiscard]] core::Duration remaining() const noexcept;
    [[nodiscard]] bool expired() const noexcept;
};

[[nodiscard]] bool high_resolution_waitable_timer_supported() noexcept;

enum class TimerMode : std::uint8_t {
    ManualReset = 0,
    AutoReset = 1,
};

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class KernelTimer final : public WaitableObject {
public:
    explicit KernelTimer(TimerMode mode = TimerMode::ManualReset) noexcept;
    ~KernelTimer() override;

    KernelTimer(const KernelTimer&) = delete;
    KernelTimer& operator=(const KernelTimer&) = delete;

    [[nodiscard]] core::Status set_relative(
        core::Duration delay,
        core::Duration period = core::Duration{0}) noexcept;

    [[nodiscard]] core::Status set_absolute(
        core::Timestamp target,
        core::Duration period = core::Duration{0}) noexcept;

    void cancel() noexcept;
    void reset() noexcept;

    [[nodiscard]] bool is_signaled() const noexcept;
    [[nodiscard]] std::uint64_t fire_count() const noexcept;
    [[nodiscard]] bool using_high_resolution_timer() const noexcept;

    [[nodiscard]] bool can_satisfy_unlocked(std::uint64_t waiter_thread_id) const noexcept override;
    [[nodiscard]] bool commit_satisfy_unlocked(std::uint64_t waiter_thread_id) noexcept override;

private:
    struct ControlBlock;
    friend class TimerScheduler;

    void on_scheduled_fire(std::uint64_t expected_generation, core::Timestamp fired_target) noexcept;

    TimerMode mode_{TimerMode::ManualReset};
    bool signaled_{false};
    std::uint64_t arm_generation_{0};
    std::uint64_t fire_count_{0};
    core::Duration period_{0};
    std::shared_ptr<ControlBlock> control_block_{};
};

class MultiDomainTimelineHost final : public memory::ITimelineProvider {
public:
    MultiDomainTimelineHost() noexcept;
    ~MultiDomainTimelineHost() override = default;

    MultiDomainTimelineHost(const MultiDomainTimelineHost&) = delete;
    MultiDomainTimelineHost& operator=(const MultiDomainTimelineHost&) = delete;

    [[nodiscard]] memory::CompletionDomainId cpu_domain() const noexcept { return cpu_domain_; }
    [[nodiscard]] memory::CompletionDomainId graphics_domain() const noexcept { return graphics_domain_; }
    [[nodiscard]] memory::CompletionDomainId compute_domain() const noexcept { return compute_domain_; }
    [[nodiscard]] memory::CompletionDomainId copy_domain() const noexcept { return copy_domain_; }

    [[nodiscard]] core::Status advance_domain(
        memory::CompletionDomainId domain,
        std::uint64_t completed_epoch) noexcept;

    [[nodiscard]] core::Result<std::uint64_t> completed_epoch(
        memory::CompletionDomainId domain) const noexcept override;

private:
    static constexpr std::size_t kDomainCount = 4;

    [[nodiscard]] std::size_t domain_index(memory::CompletionDomainId domain) const noexcept;

    memory::CompletionDomainId cpu_domain_{1};
    memory::CompletionDomainId graphics_domain_{2};
    memory::CompletionDomainId compute_domain_{3};
    memory::CompletionDomainId copy_domain_{4};
    std::atomic<std::uint64_t> epochs_[kDomainCount]{};
};

class CpuCompletionTimeline {
public:
    explicit CpuCompletionTimeline(MultiDomainTimelineHost& host) noexcept;
    ~CpuCompletionTimeline() noexcept = default;

    CpuCompletionTimeline(const CpuCompletionTimeline&) = delete;
    CpuCompletionTimeline& operator=(const CpuCompletionTimeline&) = delete;

    [[nodiscard]] std::uint64_t allocate_work_ticket() noexcept;
    [[nodiscard]] core::Status complete_work_ticket(std::uint64_t ticket) noexcept;

    [[nodiscard]] std::uint64_t contiguous_completed_epoch() const noexcept;
    [[nodiscard]] bool is_ticket_complete(std::uint64_t ticket) const noexcept;
    [[nodiscard]] std::size_t pending_out_of_order_count() const noexcept;

private:
    MultiDomainTimelineHost& host_;
    std::atomic<std::uint64_t> next_ticket_{1};
    mutable memory::ContentionMutex mutex_{};
    std::uint64_t contiguous_completed_watermark_{0};
    std::set<std::uint64_t> out_of_order_completed_{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace pz::kernel
