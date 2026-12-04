// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/memory/memory_units.hpp"

namespace pz::memory {

enum class ConsoleMemoryProfile : std::uint8_t {
    Custom = 0,
    SeriesS_7_6GB = 1,
    SeriesX_13_5GB = 2,
};

// Exact decimal gigabyte tenths (1 tenth = 100,000,000 B; ADR-011 GB vs GiB discipline).
// Examples: decimal_gb_tenths(76) = 7,600,000,000 B (7.6 GB);
//           decimal_gb_tenths(135) = 13,500,000,000 B (13.5 GB).
[[nodiscard]] constexpr core::ByteSize decimal_gb_tenths(std::uint64_t tenths) noexcept {
    return core::ByteSize{tenths * 100'000'000ULL};
}

struct MemoryBudgetConfig {
    core::ByteSize guest_physical_capacity{binary_gib(16)};
    core::ByteSize title_accessible_budget{binary_mib(13824)};
    core::ByteSize host_ram_limit{binary_gib(24)};
    core::ByteSize host_gpu_limit{binary_gib(16)};
    ConsoleMemoryProfile profile{ConsoleMemoryProfile::Custom};

    [[nodiscard]] static constexpr MemoryBudgetConfig series_x_configurable(
        core::ByteSize title_budget = binary_mib(13824)) noexcept {
        return MemoryBudgetConfig{
            .guest_physical_capacity = binary_gib(16),
            .title_accessible_budget = title_budget,
            .host_ram_limit = binary_gib(24),
            .host_gpu_limit = binary_gib(16),
            .profile = ConsoleMemoryProfile::Custom,
        };
    }

    [[nodiscard]] static constexpr MemoryBudgetConfig series_s_configurable(
        core::ByteSize title_budget = binary_gib(8)) noexcept {
        return MemoryBudgetConfig{
            .guest_physical_capacity = binary_gib(10),
            .title_accessible_budget = title_budget,
            .host_ram_limit = binary_gib(24),
            .host_gpu_limit = binary_gib(16),
            .profile = ConsoleMemoryProfile::Custom,
        };
    }

    // ADR-033: Series S pressure profile — 10 GiB (10,737,418,240 B) guest physical capacity,
    // 7.6 GB decimal (7,600,000,000 B / 7.078 GiB) title-accessible budget.
    [[nodiscard]] static constexpr MemoryBudgetConfig series_s_pressure_profile(
        core::ByteSize host_ram = binary_gib(24),
        core::ByteSize host_gpu = binary_gib(16)) noexcept {
        return MemoryBudgetConfig{
            .guest_physical_capacity = binary_gib(10),
            .title_accessible_budget = decimal_gb_tenths(76),
            .host_ram_limit = host_ram,
            .host_gpu_limit = host_gpu,
            .profile = ConsoleMemoryProfile::SeriesS_7_6GB,
        };
    }

    // ADR-033: Series X pressure profile — 16 GiB (17,179,869,184 B) guest physical capacity,
    // 13.5 GB decimal (13,500,000,000 B / 12.573 GiB) title-accessible budget.
    [[nodiscard]] static constexpr MemoryBudgetConfig series_x_pressure_profile(
        core::ByteSize host_ram = binary_gib(24),
        core::ByteSize host_gpu = binary_gib(16)) noexcept {
        return MemoryBudgetConfig{
            .guest_physical_capacity = binary_gib(16),
            .title_accessible_budget = decimal_gb_tenths(135),
            .host_ram_limit = host_ram,
            .host_gpu_limit = host_gpu,
            .profile = ConsoleMemoryProfile::SeriesX_13_5GB,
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

// ADR-041: Explicit 5-category memory telemetry separating virtual reservation, OS commit,
// hardware residency, active CPU/VA mapping, and verified actively-accessed working data.
struct MemoryFootprintSnapshot {
    std::uint64_t reserved_bytes{0};
    std::uint64_t committed_bytes{0};
    std::uint64_t resident_bytes{0};
    std::uint64_t mapped_bytes{0};
    std::uint64_t actively_accessed_bytes{0};
    std::uint64_t cpu_active_bytes{0};
    std::uint64_t gpu_active_bytes{0};
    std::uint64_t cpu_touch_checksum{0};
    std::uint64_t gpu_touch_checksum{0};
    std::uint64_t process_working_set_bytes{0};
    std::uint64_t process_private_bytes{0};
    std::uint64_t dxgi_vram_usage_bytes{0};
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

    void record_mapped_bytes(core::ByteSize bytes) noexcept;
    void release_mapped_bytes(core::ByteSize bytes) noexcept;

    void record_active_cpu_access(core::ByteSize bytes, std::uint64_t touch_checksum = 0) noexcept;
    void record_active_gpu_access(core::ByteSize bytes, std::uint64_t touch_checksum = 0) noexcept;
    void reset_active_access_window() noexcept;

    [[nodiscard]] const MemoryBudgetConfig& config() const noexcept { return config_; }
    [[nodiscard]] MemoryBudgetSnapshot snapshot() const noexcept;

    // Captures all 5 memory categories combining tracked guest/CPU/GPU counters with live
    // Win32 process WorkingSet/PrivateUsage and caller-provided GPU residency/DXGI metrics.
    [[nodiscard]] MemoryFootprintSnapshot footprint_snapshot(
        std::uint64_t resident_gpu_heap_bytes = 0,
        std::uint64_t dxgi_vram_usage_bytes = 0,
        std::uint64_t gpu_mapped_bytes = 0,
        std::uint64_t gpu_reserved_heap_bytes = 0) const noexcept;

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
    std::atomic<std::uint64_t> explicit_mapped_bytes_{0};
    std::atomic<std::uint64_t> active_cpu_bytes_{0};
    std::atomic<std::uint64_t> active_gpu_bytes_{0};
    std::atomic<std::uint64_t> active_cpu_checksum_{0};
    std::atomic<std::uint64_t> active_gpu_checksum_{0};
};

}  // namespace pz::memory
