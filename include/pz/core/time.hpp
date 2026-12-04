// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <compare>
#include <cstdint>

namespace pz::core {

struct Duration {
    std::uint64_t nanoseconds{0};

    [[nodiscard]] constexpr double as_microseconds() const noexcept {
        return static_cast<double>(nanoseconds) / 1e3;
    }

    [[nodiscard]] constexpr double as_milliseconds() const noexcept {
        return static_cast<double>(nanoseconds) / 1e6;
    }

    [[nodiscard]] constexpr double as_seconds() const noexcept {
        return static_cast<double>(nanoseconds) / 1e9;
    }

    [[nodiscard]] constexpr auto operator<=>(const Duration&) const noexcept = default;
};

struct Timestamp {
    std::uint64_t nanoseconds{0};

    [[nodiscard]] constexpr auto operator<=>(const Timestamp&) const noexcept = default;
};

[[nodiscard]] constexpr Duration elapsed_between(Timestamp start, Timestamp end) noexcept {
    if (end.nanoseconds < start.nanoseconds) {
        return Duration{0};
    }
    return Duration{end.nanoseconds - start.nanoseconds};
}

class MonotonicClock {
public:
    [[nodiscard]] static Timestamp now() noexcept;
    [[nodiscard]] static std::uint64_t raw_ticks() noexcept;
    [[nodiscard]] static std::uint64_t frequency_hz() noexcept;
    [[nodiscard]] static Duration ticks_to_duration(std::uint64_t ticks) noexcept;
};

}  // namespace pz::core
