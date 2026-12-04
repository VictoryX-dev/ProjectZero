// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "pz/core/error.hpp"

namespace pz::core {

enum class DiagnosticCategory : std::uint8_t {
    UnsupportedCpuInstruction = 0,
    UnsupportedShaderConstruct = 1,
    UnresolvedImportSymbol = 2,
    UnsupportedPeFeature = 3,
    UnsupportedResourceFormatOrLayout = 4,
    UnsupportedGraphicsCommandOrState = 5,
    DiagnosticPipelineFallbackUsed = 6,
    Count = 7,
};

[[nodiscard]] constexpr std::string_view to_string(DiagnosticCategory category) noexcept {
    switch (category) {
        case DiagnosticCategory::UnsupportedCpuInstruction:
            return "UnsupportedCpuInstruction";
        case DiagnosticCategory::UnsupportedShaderConstruct:
            return "UnsupportedShaderConstruct";
        case DiagnosticCategory::UnresolvedImportSymbol:
            return "UnresolvedImportSymbol";
        case DiagnosticCategory::UnsupportedPeFeature:
            return "UnsupportedPeFeature";
        case DiagnosticCategory::UnsupportedResourceFormatOrLayout:
            return "UnsupportedResourceFormatOrLayout";
        case DiagnosticCategory::UnsupportedGraphicsCommandOrState:
            return "UnsupportedGraphicsCommandOrState";
        case DiagnosticCategory::DiagnosticPipelineFallbackUsed:
            return "DiagnosticPipelineFallbackUsed";
        case DiagnosticCategory::Count:
            break;
    }
    return "Unknown";
}

struct CompatibilityDiagnosticRecord {
    std::uint64_t sequence_id{0};
    std::uint64_t timestamp_ns{0};
    DiagnosticCategory category{DiagnosticCategory::UnsupportedPeFeature};
    ErrorCategory error_category{ErrorCategory::UnsupportedFeature};
    std::string subsystem{};
    std::string detail{};
    std::uint64_t code_or_rva{0};
    std::array<std::uint8_t, 16> raw_bytes{};
    std::uint8_t raw_byte_count{0};
};

struct CompatibilityDiagnosticsSummary {
    static constexpr std::size_t kCategoryCount =
        static_cast<std::size_t>(DiagnosticCategory::Count);

    std::array<std::uint64_t, kCategoryCount> category_counts{};
    std::uint64_t total_records{0};
    std::uint32_t ring_retained{0};
    std::uint64_t ring_dropped{0};
};

// Unified compatibility & rejection diagnostics sink (ADR-039, Lock Level 5.80 leaf).
// Lock-free atomic category counters + bounded 512-entry record ring + JSON export.
// Safe to call from any subsystem (Levels 0.30-5.60) without lock-cycle risk.
class CompatibilityDiagnostics {
public:
    static constexpr std::size_t kRingCapacity = 512u;
    static constexpr std::size_t kCategoryCount =
        static_cast<std::size_t>(DiagnosticCategory::Count);

    CompatibilityDiagnostics() noexcept = default;
    ~CompatibilityDiagnostics() noexcept = default;

    CompatibilityDiagnostics(const CompatibilityDiagnostics&) = delete;
    CompatibilityDiagnostics& operator=(const CompatibilityDiagnostics&) = delete;

    [[nodiscard]] static CompatibilityDiagnostics& instance() noexcept;

    void record(
        DiagnosticCategory category,
        ErrorCategory error_category,
        std::string_view subsystem,
        std::string_view detail,
        std::uint64_t code_or_rva = 0,
        std::span<const std::uint8_t> raw_bytes = {}) noexcept;

    [[nodiscard]] std::uint64_t category_count(DiagnosticCategory category) const noexcept;
    [[nodiscard]] std::uint64_t total_count() const noexcept;
    [[nodiscard]] CompatibilityDiagnosticsSummary summary() const noexcept;
    [[nodiscard]] std::vector<CompatibilityDiagnosticRecord> snapshot_records() const;
    [[nodiscard]] std::string export_diagnostics_json() const;

    void clear() noexcept;

private:
    std::array<std::atomic<std::uint64_t>, kCategoryCount> category_counts_{};
    std::atomic<std::uint64_t> total_records_{0};

    mutable std::mutex mutex_{};
    std::array<CompatibilityDiagnosticRecord, kRingCapacity> ring_{};
    std::size_t ring_head_{0};
    std::size_t ring_size_{0};
    std::uint64_t ring_dropped_{0};
};

}  // namespace pz::core
