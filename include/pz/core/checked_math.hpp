// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <concepts>
#include <cstdint>
#include <expected>
#include <limits>
#include <source_location>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"

namespace pz::core {

template <std::unsigned_integral T>
[[nodiscard]] constexpr Result<T> checked_add(T a, T b) noexcept {
    if (b > static_cast<T>(std::numeric_limits<T>::max() - a)) {
        return std::unexpected(
            Error::make(ErrorCategory::ArithmeticOverflow, "unsigned addition overflow"));
    }
    return static_cast<T>(a + b);
}

template <std::unsigned_integral T>
[[nodiscard]] constexpr Result<T> checked_sub(T a, T b) noexcept {
    if (a < b) {
        return std::unexpected(
            Error::make(ErrorCategory::ArithmeticOverflow, "unsigned subtraction underflow"));
    }
    return static_cast<T>(a - b);
}

template <std::unsigned_integral T>
[[nodiscard]] constexpr Result<T> checked_mul(T a, T b) noexcept {
    if (a != T{0} && b > static_cast<T>(std::numeric_limits<T>::max() / a)) {
        return std::unexpected(
            Error::make(ErrorCategory::ArithmeticOverflow, "unsigned multiplication overflow"));
    }
    return static_cast<T>(a * b);
}

[[nodiscard]] constexpr bool is_power_of_two(std::uint64_t value) noexcept {
    return value != 0 && (value & (value - 1)) == 0;
}

[[nodiscard]] constexpr bool is_aligned(std::uint64_t value, std::uint64_t alignment) noexcept {
    if (!is_power_of_two(alignment)) {
        return false;
    }
    return (value & (alignment - 1)) == 0;
}

[[nodiscard]] constexpr Result<std::uint64_t> align_up(
    std::uint64_t value,
    std::uint64_t alignment) noexcept {
    if (!is_power_of_two(alignment)) {
        return std::unexpected(
            Error::make(ErrorCategory::AlignmentViolation, "alignment must be a power of two"));
    }
    const std::uint64_t mask = alignment - 1;
    if (value > std::numeric_limits<std::uint64_t>::max() - mask) {
        return std::unexpected(
            Error::make(ErrorCategory::ArithmeticOverflow, "align_up overflow"));
    }
    return (value + mask) & ~mask;
}

[[nodiscard]] constexpr Result<std::uint64_t> align_down(
    std::uint64_t value,
    std::uint64_t alignment) noexcept {
    if (!is_power_of_two(alignment)) {
        return std::unexpected(
            Error::make(ErrorCategory::AlignmentViolation, "alignment must be a power of two"));
    }
    return value & ~(alignment - 1);
}

[[nodiscard]] constexpr Status validate_subrange(
    std::uint64_t container_size,
    std::uint64_t offset,
    std::uint64_t size) noexcept {
    const auto end = checked_add(offset, size);
    if (!end.has_value()) {
        return std::unexpected(end.error());
    }
    if (end.value() > container_size) {
        return std::unexpected(
            Error::make(ErrorCategory::OutOfBounds, "subrange exceeds container bounds"));
    }
    return Status{};
}

[[nodiscard]] constexpr Result<HostVirtAddr> checked_advance(
    HostVirtAddr base,
    ByteSize delta) noexcept {
    const auto sum = checked_add(base.value(), delta.value());
    if (!sum.has_value()) {
        return std::unexpected(sum.error());
    }
    return HostVirtAddr{sum.value()};
}

[[nodiscard]] constexpr Result<GuestVirtAddr> checked_advance(
    GuestVirtAddr base,
    ByteSize delta) noexcept {
    const auto sum = checked_add(base.value(), delta.value());
    if (!sum.has_value()) {
        return std::unexpected(sum.error());
    }
    return GuestVirtAddr{sum.value()};
}

}  // namespace pz::core
