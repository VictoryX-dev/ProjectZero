// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/memory/memory_units.hpp"

namespace pz::memory {

struct MemoryBudgetConfig {
    core::ByteSize guest_physical_capacity{binary_gib(16)};
    core::ByteSize title_accessible_budget{binary_mib(13824)};
    core::ByteSize host_ram_limit{binary_gib(24)};
    core::ByteSize host_gpu_limit{binary_gib(16)};

    [[nodiscard]] static constexpr MemoryBudgetConfig series_x_configurable(
        core::ByteSize title_budget = binary_mib(13824)) noexcept {
        return MemoryBudgetConfig{
            .guest_physical_capacity = binary_gib(16),
            .title_accessible_budget = title_budget,
            .host_ram_limit = binary_gib(24),
            .host_gpu_limit = binary_gib(16),
        };
    }

    [[nodiscard]] static constexpr MemoryBudgetConfig series_s_configurable(
        core::ByteSize title_budget = binary_gib(8)) noexcept {
        return MemoryBudgetConfig{
            .guest_physical_capacity = binary_gib(10),
            .title_accessible_budget = title_budget,
            .host_ram_limit = binary_gib(24),
            .host_gpu_limit = binary_gib(16),
        };
    }
};

struct MemoryBudgetSnapshot {
    std::uint64_t guest_physical_capacity_bytes{0};
    std::uint64_t title_accessible_budget_bytes{0};
    std::uint64_t guest_va_reserved_bytes{0};
    std::uint64_t peak_guest_va_reserved_bytes{0};
    std::uint64_t committed_physical_backing_bytes{0};
    std::uint64_t peak_committed_physical_backing_bytes{0};
    std::uint64_t host_ram_consumption_bytes{0};
    std::uint64_t peak_host_ram_consumption_bytes{0};
    std::uint64_t host_gpu_consumption_bytes{0};
    std::uint64_t peak_host_gpu_consumption_bytes{0};
    std::uint64_t temporary_staging_bytes{0};
    std::uint64_t peak_temporary_staging_bytes{0};
    std::uint64_t aliased_mapping_bytes{0};
    std::uint64_t peak_aliased_mapping_bytes{0};
    std::uint64_t active_alias_view_count{0};
};

class MemoryBudgetTracker {
public:
    explicit MemoryBudgetTracker(const MemoryBudgetConfig& config = {}) noexcept;

    [[nodiscard]] core::Status try_reserve_guest_va(core::ByteSize bytes) noexcept;
    void release_guest_va(core::ByteSize bytes) noexcept;

    [[nodiscard]] core::Status try_charge_physical_backing(
        core::ByteSize bytes,
        bool charge_title_budget,
        bool is_host_gpu) noexcept;
    void release_physical_backing(
        core::ByteSize bytes,
        bool charged_title_budget,
        bool is_host_gpu) noexcept;

    [[nodiscard]] core::Status try_charge_host_ram(core::ByteSize bytes) noexcept;
    void release_host_ram(core::ByteSize bytes) noexcept;

    [[nodiscard]] core::Status try_charge_staging(core::ByteSize bytes) noexcept;
    void release_staging(core::ByteSize bytes) noexcept;

    void record_alias_mapping(core::ByteSize bytes) noexcept;
    void release_alias_mapping(core::ByteSize bytes) noexcept;

    [[nodiscard]] MemoryBudgetSnapshot snapshot() const noexcept;

private:
    MemoryBudgetConfig config_{};
    std::atomic<std::uint64_t> guest_va_reserved_{0};
    std::atomic<std::uint64_t> peak_guest_va_reserved_{0};
    std::atomic<std::uint64_t> committed_physical_backing_{0};
    std::atomic<std::uint64_t> peak_committed_physical_backing_{0};
    std::atomic<std::uint64_t> host_ram_consumption_{0};
    std::atomic<std::uint64_t> peak_host_ram_consumption_{0};
    std::atomic<std::uint64_t> host_gpu_consumption_{0};
    std::atomic<std::uint64_t> peak_host_gpu_consumption_{0};
    std::atomic<std::uint64_t> temporary_staging_{0};
    std::atomic<std::uint64_t> peak_temporary_staging_{0};
    std::atomic<std::uint64_t> aliased_mapping_{0};
    std::atomic<std::uint64_t> peak_aliased_mapping_{0};
    std::atomic<std::uint64_t> active_alias_views_{0};
};

}  // namespace pz::memory
