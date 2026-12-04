// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/core/time.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <limits>

namespace pz::core {

namespace {

std::uint64_t query_qpc_frequency() noexcept {
    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) == 0 || freq.QuadPart <= 0) {
        return 1ULL;
    }
    return static_cast<std::uint64_t>(freq.QuadPart);
}

}  // namespace

std::uint64_t MonotonicClock::frequency_hz() noexcept {
    static const std::uint64_t cached_freq = query_qpc_frequency();
    return cached_freq;
}

std::uint64_t MonotonicClock::raw_ticks() noexcept {
    LARGE_INTEGER counter{};
    (void)QueryPerformanceCounter(&counter);
    return (counter.QuadPart > 0) ? static_cast<std::uint64_t>(counter.QuadPart) : 0ULL;
}

Duration MonotonicClock::ticks_to_duration(std::uint64_t ticks) noexcept {
    const std::uint64_t freq = frequency_hz();
    constexpr std::uint64_t kNsPerSec = 1'000'000'000ULL;

    const std::uint64_t whole_seconds = ticks / freq;
    const std::uint64_t rem_ticks = ticks % freq;

    std::uint64_t rem_ns = 0;
    if (rem_ticks <= (std::numeric_limits<std::uint64_t>::max() / kNsPerSec)) {
        rem_ns = (rem_ticks * kNsPerSec) / freq;
    } else {
        const long double scaled =
            (static_cast<long double>(rem_ticks) * static_cast<long double>(kNsPerSec)) /
            static_cast<long double>(freq);
        rem_ns = static_cast<std::uint64_t>(scaled);
    }

    const std::uint64_t sec_ns = whole_seconds * kNsPerSec;
    return Duration{sec_ns + rem_ns};
}

Timestamp MonotonicClock::now() noexcept {
    return Timestamp{ticks_to_duration(raw_ticks()).nanoseconds};
}

}  // namespace pz::core
