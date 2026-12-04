// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/services/system_services.hpp"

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

#include <mutex>
#include <utility>

#include "pz/core/time.hpp"

namespace pz::services {

SystemInfoService::SystemInfoService(SystemInfoConfig config) noexcept
    : config_(std::move(config)) {
    if (config_.locale.empty()) {
        try {
            config_.locale = "en-US";
        } catch (...) {
        }
    }
    if (config_.logical_core_cap == 0u) {
        config_.logical_core_cap = 8u;
    }
}

SystemInfoSnapshot SystemInfoService::query() const {
    LARGE_INTEGER ticks{};
    LARGE_INTEGER freq{};
    (void)QueryPerformanceCounter(&ticks);
    (void)QueryPerformanceFrequency(&freq);
    const std::uint64_t mono_ns = core::MonotonicClock::now().nanoseconds;

    std::unique_lock lock{mutex_};
    return SystemInfoSnapshot{
        .memory_profile = config_.memory_profile,
        .title_budget_bytes = config_.title_budget_bytes,
        .logical_core_cap = config_.logical_core_cap,
        .qpc_ticks = static_cast<std::uint64_t>(ticks.QuadPart),
        .qpc_frequency = static_cast<std::uint64_t>(freq.QuadPart),
        .monotonic_ns = mono_ns,
        .user_uid = config_.user_uid,
        .locale = config_.locale,
    };
}

void SystemInfoService::set_memory_profile(
    memory::ConsoleMemoryProfile profile,
    std::uint64_t title_budget_bytes) noexcept {
    std::unique_lock lock{mutex_};
    config_.memory_profile = profile;
    config_.title_budget_bytes = title_budget_bytes;
}

memory::ConsoleMemoryProfile SystemInfoService::memory_profile() const noexcept {
    std::unique_lock lock{mutex_};
    return config_.memory_profile;
}

std::uint64_t SystemInfoService::title_budget_bytes() const noexcept {
    std::unique_lock lock{mutex_};
    return config_.title_budget_bytes;
}

std::uint32_t SystemInfoService::logical_core_cap() const noexcept {
    std::unique_lock lock{mutex_};
    return config_.logical_core_cap;
}

std::uint64_t SystemInfoService::user_uid() const noexcept {
    std::unique_lock lock{mutex_};
    return config_.user_uid;
}

std::string SystemInfoService::locale() const {
    std::unique_lock lock{mutex_};
    return config_.locale;
}

}  // namespace pz::services
