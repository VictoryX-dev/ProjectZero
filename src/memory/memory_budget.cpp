// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/memory/memory_budget.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <Psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <expected>
#include <limits>
#include <string_view>

namespace pz::memory {

namespace {

void update_peak(std::atomic<std::uint64_t>& peak, std::uint64_t candidate) noexcept {
    std::uint64_t current = peak.load(std::memory_order_relaxed);
    while (candidate > current &&
           !peak.compare_exchange_weak(
               current, candidate, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

core::Status try_add_bounded(
    std::atomic<std::uint64_t>& counter,
    std::atomic<std::uint64_t>& peak,
    std::uint64_t delta,
    std::uint64_t limit,
    std::string_view limit_msg) noexcept {
    if (delta == 0) {
        return core::Status{};
    }
    std::uint64_t current = counter.load(std::memory_order_relaxed);
    for (;;) {
        if (delta > std::numeric_limits<std::uint64_t>::max() - current) {
            return std::unexpected(
                core::Error::make(core::ErrorCategory::ArithmeticOverflow, "budget counter overflow"));
        }
        const std::uint64_t next = current + delta;
        if (next > limit) {
            return std::unexpected(core::Error::make(core::ErrorCategory::OutOfMemory, limit_msg));
        }
        if (counter.compare_exchange_weak(
                current, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            update_peak(peak, next);
            return core::Status{};
        }
    }
}

void sub_saturating(std::atomic<std::uint64_t>& counter, std::uint64_t delta) noexcept {
    if (delta == 0) {
        return;
    }
    std::uint64_t current = counter.load(std::memory_order_relaxed);
    for (;;) {
        const std::uint64_t next = (current >= delta) ? (current - delta) : 0ULL;
        if (counter.compare_exchange_weak(
                current, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    }
}

}  // namespace

MemoryBudgetTracker::MemoryBudgetTracker(const MemoryBudgetConfig& config) noexcept
    : config_(config) {}

core::Status MemoryBudgetTracker::try_reserve_guest_va(core::ByteSize bytes) noexcept {
    return try_add_bounded(
        guest_va_reserved_,
        peak_guest_va_reserved_,
        bytes.value(),
        std::numeric_limits<std::uint64_t>::max(),
        "guest VA counter overflow");
}

void MemoryBudgetTracker::release_guest_va(core::ByteSize bytes) noexcept {
    sub_saturating(guest_va_reserved_, bytes.value());
}

core::Status MemoryBudgetTracker::try_charge_physical_backing(
    core::ByteSize bytes,
    bool charge_title_budget,
    bool is_host_gpu) noexcept {
    const std::uint64_t physical_limit =
        charge_title_budget
            ? std::min(config_.title_accessible_budget.value(), config_.guest_physical_capacity.value())
            : config_.guest_physical_capacity.value();

    if (const auto phys = try_add_bounded(
            committed_physical_backing_,
            peak_committed_physical_backing_,
            bytes.value(),
            physical_limit,
            charge_title_budget ? "title-accessible physical memory budget exceeded"
                                : "guest physical capacity exceeded");
        !phys.has_value()) {
        return phys;
    }

    const auto host_res =
        is_host_gpu
            ? try_add_bounded(
                  host_gpu_consumption_,
                  peak_host_gpu_consumption_,
                  bytes.value(),
                  config_.host_gpu_limit.value(),
                  "host GPU memory limit exceeded")
            : try_add_bounded(
                  host_ram_consumption_,
                  peak_host_ram_consumption_,
                  bytes.value(),
                  config_.host_ram_limit.value(),
                  "host RAM memory limit exceeded");

    if (!host_res.has_value()) {
        sub_saturating(committed_physical_backing_, bytes.value());
        return host_res;
    }

    return core::Status{};
}

void MemoryBudgetTracker::release_physical_backing(
    core::ByteSize bytes,
    bool charged_title_budget,
    bool is_host_gpu) noexcept {
    (void)charged_title_budget;
    sub_saturating(committed_physical_backing_, bytes.value());
    if (is_host_gpu) {
        sub_saturating(host_gpu_consumption_, bytes.value());
    } else {
        sub_saturating(host_ram_consumption_, bytes.value());
    }
}

core::Status MemoryBudgetTracker::try_charge_host_ram(core::ByteSize bytes) noexcept {
    return try_add_bounded(
        host_ram_consumption_,
        peak_host_ram_consumption_,
        bytes.value(),
        config_.host_ram_limit.value(),
        "host RAM memory limit exceeded");
}

void MemoryBudgetTracker::release_host_ram(core::ByteSize bytes) noexcept {
    sub_saturating(host_ram_consumption_, bytes.value());
}

core::Status MemoryBudgetTracker::try_charge_staging(core::ByteSize bytes) noexcept {
    return try_add_bounded(
        temporary_staging_,
        peak_temporary_staging_,
        bytes.value(),
        config_.host_ram_limit.value(),
        "temporary staging memory limit exceeded");
}

void MemoryBudgetTracker::release_staging(core::ByteSize bytes) noexcept {
    sub_saturating(temporary_staging_, bytes.value());
}

void MemoryBudgetTracker::record_alias_mapping(core::ByteSize bytes) noexcept {
    active_alias_views_.fetch_add(1, std::memory_order_acq_rel);
    const std::uint64_t next =
        aliased_mapping_.fetch_add(bytes.value(), std::memory_order_acq_rel) + bytes.value();
    update_peak(peak_aliased_mapping_, next);
}

void MemoryBudgetTracker::release_alias_mapping(core::ByteSize bytes) noexcept {
    sub_saturating(active_alias_views_, 1);
    sub_saturating(aliased_mapping_, bytes.value());
}

void MemoryBudgetTracker::record_mapped_bytes(core::ByteSize bytes) noexcept {
    if (bytes.value() != 0ULL) {
        explicit_mapped_bytes_.fetch_add(bytes.value(), std::memory_order_acq_rel);
    }
}

void MemoryBudgetTracker::release_mapped_bytes(core::ByteSize bytes) noexcept {
    sub_saturating(explicit_mapped_bytes_, bytes.value());
}

void MemoryBudgetTracker::record_active_cpu_access(
    core::ByteSize bytes,
    std::uint64_t touch_checksum) noexcept {
    if (bytes.value() != 0ULL) {
        active_cpu_bytes_.fetch_add(bytes.value(), std::memory_order_acq_rel);
    }
    if (touch_checksum != 0ULL) {
        active_cpu_checksum_.fetch_xor(touch_checksum, std::memory_order_acq_rel);
    }
}

void MemoryBudgetTracker::record_active_gpu_access(
    core::ByteSize bytes,
    std::uint64_t touch_checksum) noexcept {
    if (bytes.value() != 0ULL) {
        active_gpu_bytes_.fetch_add(bytes.value(), std::memory_order_acq_rel);
    }
    if (touch_checksum != 0ULL) {
        active_gpu_checksum_.fetch_xor(touch_checksum, std::memory_order_acq_rel);
    }
}

void MemoryBudgetTracker::reset_active_access_window() noexcept {
    active_cpu_bytes_.store(0ULL, std::memory_order_release);
    active_gpu_bytes_.store(0ULL, std::memory_order_release);
    active_cpu_checksum_.store(0ULL, std::memory_order_release);
    active_gpu_checksum_.store(0ULL, std::memory_order_release);
}

MemoryFootprintSnapshot MemoryBudgetTracker::footprint_snapshot(
    std::uint64_t resident_gpu_heap_bytes,
    std::uint64_t dxgi_vram_usage_bytes,
    std::uint64_t gpu_mapped_bytes,
    std::uint64_t gpu_reserved_heap_bytes) const noexcept {
    MemoryFootprintSnapshot fp{};

    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(
            GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
            sizeof(pmc)) != FALSE) {
        fp.process_working_set_bytes = static_cast<std::uint64_t>(pmc.WorkingSetSize);
        fp.process_private_bytes = static_cast<std::uint64_t>(pmc.PrivateUsage);
    }

    const std::uint64_t va_res = guest_va_reserved_.load(std::memory_order_acquire);
    const std::uint64_t phys_commit = committed_physical_backing_.load(std::memory_order_acquire);
    const std::uint64_t staging_commit = temporary_staging_.load(std::memory_order_acquire);
    const std::uint64_t alias_mapped = aliased_mapping_.load(std::memory_order_acquire);
    const std::uint64_t exp_mapped = explicit_mapped_bytes_.load(std::memory_order_acquire);

    fp.dxgi_vram_usage_bytes = dxgi_vram_usage_bytes;
    fp.reserved_bytes = va_res + gpu_reserved_heap_bytes;
    fp.committed_bytes = phys_commit + staging_commit;
    fp.resident_bytes =
        ((resident_gpu_heap_bytes > 0ULL) ? resident_gpu_heap_bytes : dxgi_vram_usage_bytes) +
        fp.process_working_set_bytes;
    fp.mapped_bytes = alias_mapped + exp_mapped + gpu_mapped_bytes;
    fp.cpu_active_bytes = active_cpu_bytes_.load(std::memory_order_acquire);
    fp.gpu_active_bytes = active_gpu_bytes_.load(std::memory_order_acquire);
    fp.actively_accessed_bytes = fp.cpu_active_bytes + fp.gpu_active_bytes;
    fp.cpu_touch_checksum = active_cpu_checksum_.load(std::memory_order_acquire);
    fp.gpu_touch_checksum = active_gpu_checksum_.load(std::memory_order_acquire);
    return fp;
}

MemoryBudgetSnapshot MemoryBudgetTracker::snapshot() const noexcept {
    return MemoryBudgetSnapshot{
        .guest_physical_capacity_bytes = config_.guest_physical_capacity.value(),
        .title_accessible_budget_bytes = config_.title_accessible_budget.value(),
        .guest_va_reserved_bytes = guest_va_reserved_.load(std::memory_order_acquire),
        .peak_guest_va_reserved_bytes = peak_guest_va_reserved_.load(std::memory_order_acquire),
        .committed_physical_backing_bytes =
            committed_physical_backing_.load(std::memory_order_acquire),
        .peak_committed_physical_backing_bytes =
            peak_committed_physical_backing_.load(std::memory_order_acquire),
        .host_ram_consumption_bytes = host_ram_consumption_.load(std::memory_order_acquire),
        .peak_host_ram_consumption_bytes =
            peak_host_ram_consumption_.load(std::memory_order_acquire),
        .host_gpu_consumption_bytes = host_gpu_consumption_.load(std::memory_order_acquire),
        .peak_host_gpu_consumption_bytes =
            peak_host_gpu_consumption_.load(std::memory_order_acquire),
        .temporary_staging_bytes = temporary_staging_.load(std::memory_order_acquire),
        .peak_temporary_staging_bytes = peak_temporary_staging_.load(std::memory_order_acquire),
        .aliased_mapping_bytes = aliased_mapping_.load(std::memory_order_acquire),
        .peak_aliased_mapping_bytes = peak_aliased_mapping_.load(std::memory_order_acquire),
        .active_alias_view_count = active_alias_views_.load(std::memory_order_acquire),
    };
}

}  // namespace pz::memory
