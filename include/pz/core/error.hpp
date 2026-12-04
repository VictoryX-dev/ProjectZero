// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <expected>
#include <source_location>
#include <string_view>

namespace pz::core {

enum class ErrorCategory : std::uint8_t {
    None = 0,
    InvalidArgument,
    ArithmeticOverflow,
    AlignmentViolation,
    OutOfBounds,
    OutOfMemory,
    PlatformWin32,
    PermissionDenied,
    UnsupportedFeature,
    InvalidState,
    ConfigError,
};

[[nodiscard]] constexpr std::string_view to_string(ErrorCategory cat) noexcept {
    switch (cat) {
        case ErrorCategory::None:
            return "None";
        case ErrorCategory::InvalidArgument:
            return "InvalidArgument";
        case ErrorCategory::ArithmeticOverflow:
            return "ArithmeticOverflow";
        case ErrorCategory::AlignmentViolation:
            return "AlignmentViolation";
        case ErrorCategory::OutOfBounds:
            return "OutOfBounds";
        case ErrorCategory::OutOfMemory:
            return "OutOfMemory";
        case ErrorCategory::PlatformWin32:
            return "PlatformWin32";
        case ErrorCategory::PermissionDenied:
            return "PermissionDenied";
        case ErrorCategory::UnsupportedFeature:
            return "UnsupportedFeature";
        case ErrorCategory::InvalidState:
            return "InvalidState";
        case ErrorCategory::ConfigError:
            return "ConfigError";
    }
    return "Unknown";
}

struct Error {
    ErrorCategory category{ErrorCategory::None};
    std::uint32_t os_code{0};
    std::string_view message{};
    std::source_location location{std::source_location::current()};

    [[nodiscard]] static constexpr Error make(
        ErrorCategory cat,
        std::string_view msg,
        std::uint32_t os = 0,
        std::source_location loc = std::source_location::current()) noexcept {
        return Error{cat, os, msg, loc};
    }
};

template <typename T>
using Result = std::expected<T, Error>;

using Status = std::expected<void, Error>;

}  // namespace pz::core
