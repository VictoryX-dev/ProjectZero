// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"

namespace pz::core {

enum class CapabilityState : std::uint8_t {
    Disabled = 0,
    Enabled = 1,
    Unknown = 2,
};

struct PlatformCapabilities {
    std::uint64_t page_size{0};
    std::uint64_t allocation_granularity{0};
    std::uint64_t large_page_minimum{0};
    std::uint64_t total_physical_memory_bytes{0};
    HostVirtAddr min_application_address{0};
    HostVirtAddr max_application_address{0};
    std::uint32_t logical_processor_count{0};
    std::uint32_t physical_core_count{0};
    std::uint32_t numa_node_count{0};
    std::uint32_t windows_major{0};
    std::uint32_t windows_minor{0};
    std::uint32_t windows_build{0};
    bool virtual_alloc2_available{false};
    CapabilityState vbs_state{CapabilityState::Unknown};
};

[[nodiscard]] Result<PlatformCapabilities> query_platform_capabilities() noexcept;
[[nodiscard]] const PlatformCapabilities& platform_capabilities() noexcept;

}  // namespace pz::core
