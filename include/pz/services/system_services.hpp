// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "pz/memory/memory_budget.hpp"
#include "pz/memory/os_memory_interface.hpp"

namespace pz::services {

struct SystemInfoConfig {
    memory::ConsoleMemoryProfile memory_profile{memory::ConsoleMemoryProfile::SeriesX_13_5GB};
    std::uint64_t title_budget_bytes{13'500'000'000ULL};
    std::uint32_t logical_core_cap{8u};
    std::uint64_t user_uid{0x505A'0000'0000'0001ULL};
    std::string locale{"en-US"};
};

struct SystemInfoSnapshot {
    memory::ConsoleMemoryProfile memory_profile{memory::ConsoleMemoryProfile::SeriesX_13_5GB};
    std::uint64_t title_budget_bytes{0};
    std::uint32_t logical_core_cap{0};
    std::uint64_t qpc_ticks{0};
    std::uint64_t qpc_frequency{0};
    std::uint64_t monotonic_ns{0};
    std::uint64_t user_uid{0};
    std::string locale{};
};

// Deterministic virtual console environment & clock query service (ADR-040, Lock Level 5.60 leaf).
class SystemInfoService {
public:
    explicit SystemInfoService(SystemInfoConfig config = {}) noexcept;
    ~SystemInfoService() noexcept = default;

    SystemInfoService(const SystemInfoService&) = delete;
    SystemInfoService& operator=(const SystemInfoService&) = delete;

    [[nodiscard]] SystemInfoSnapshot query() const;

    void set_memory_profile(
        memory::ConsoleMemoryProfile profile,
        std::uint64_t title_budget_bytes) noexcept;

    [[nodiscard]] memory::ConsoleMemoryProfile memory_profile() const noexcept;
    [[nodiscard]] std::uint64_t title_budget_bytes() const noexcept;
    [[nodiscard]] std::uint32_t logical_core_cap() const noexcept;
    [[nodiscard]] std::uint64_t user_uid() const noexcept;
    [[nodiscard]] std::string locale() const;

private:
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
    mutable memory::ContentionMutex mutex_{};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    SystemInfoConfig config_{};
};

}  // namespace pz::services
