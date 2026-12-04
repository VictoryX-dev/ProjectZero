// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <span>
#include <string_view>

#include "pz/core/error.hpp"

namespace pz::core {

enum class CompatibilityDomain : std::uint8_t {
    CpuExecutionAndAbi = 0,
    PeModuleLoader = 1,
    MemoryAndCoherency = 2,
    KernelAndThreading = 3,
    StorageAndIo = 4,
    GraphicsD3d12 = 5,
    SystemServices = 6,
};

enum class CompatibilitySupportLevel : std::uint8_t {
    Supported = 0,
    SupportedWithConstraints = 1,
    DeterministicallyRejected = 2,
    DeferredToFutureMilestone = 3,
};

struct CompatibilityFeatureEntry {
    std::string_view id{};
    CompatibilityDomain domain{CompatibilityDomain::CpuExecutionAndAbi};
    std::string_view feature_name{};
    CompatibilitySupportLevel support_level{CompatibilitySupportLevel::Supported};
    ErrorCategory rejection_category{ErrorCategory::None};
    std::string_view notes{};
    std::string_view verified_by_test{};
};

[[nodiscard]] constexpr std::string_view to_string(CompatibilityDomain domain) noexcept {
    switch (domain) {
        case CompatibilityDomain::CpuExecutionAndAbi:
            return "CpuExecutionAndAbi";
        case CompatibilityDomain::PeModuleLoader:
            return "PeModuleLoader";
        case CompatibilityDomain::MemoryAndCoherency:
            return "MemoryAndCoherency";
        case CompatibilityDomain::KernelAndThreading:
            return "KernelAndThreading";
        case CompatibilityDomain::StorageAndIo:
            return "StorageAndIo";
        case CompatibilityDomain::GraphicsD3d12:
            return "GraphicsD3d12";
        case CompatibilityDomain::SystemServices:
            return "SystemServices";
    }
    return "Unknown";
}

[[nodiscard]] constexpr std::string_view to_string(CompatibilitySupportLevel level) noexcept {
    switch (level) {
        case CompatibilitySupportLevel::Supported:
            return "Supported";
        case CompatibilitySupportLevel::SupportedWithConstraints:
            return "SupportedWithConstraints";
        case CompatibilitySupportLevel::DeterministicallyRejected:
            return "DeterministicallyRejected";
        case CompatibilitySupportLevel::DeferredToFutureMilestone:
            return "DeferredToFutureMilestone";
    }
    return "Unknown";
}

[[nodiscard]] std::span<const CompatibilityFeatureEntry> query_compatibility_matrix() noexcept;

[[nodiscard]] const CompatibilityFeatureEntry* find_compatibility_feature(
    std::string_view id) noexcept;

}  // namespace pz::core
