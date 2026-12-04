// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

#include "pz/core/types.hpp"

namespace pz::memory {

inline constexpr std::uint64_t kBytesPerKB  = 1'000ULL;
inline constexpr std::uint64_t kBytesPerMB  = 1'000'000ULL;
inline constexpr std::uint64_t kBytesPerGB  = 1'000'000'000ULL;
inline constexpr std::uint64_t kBytesPerKiB = 1024ULL;
inline constexpr std::uint64_t kBytesPerMiB = 1024ULL * 1024ULL;
inline constexpr std::uint64_t kBytesPerGiB = 1024ULL * 1024ULL * 1024ULL;

[[nodiscard]] constexpr core::ByteSize decimal_kb(std::uint64_t n) noexcept {
    return core::ByteSize{n * kBytesPerKB};
}

[[nodiscard]] constexpr core::ByteSize decimal_mb(std::uint64_t n) noexcept {
    return core::ByteSize{n * kBytesPerMB};
}

[[nodiscard]] constexpr core::ByteSize decimal_gb(std::uint64_t n) noexcept {
    return core::ByteSize{n * kBytesPerGB};
}

[[nodiscard]] constexpr core::ByteSize binary_kib(std::uint64_t n) noexcept {
    return core::ByteSize{n * kBytesPerKiB};
}

[[nodiscard]] constexpr core::ByteSize binary_mib(std::uint64_t n) noexcept {
    return core::ByteSize{n * kBytesPerMiB};
}

[[nodiscard]] constexpr core::ByteSize binary_gib(std::uint64_t n) noexcept {
    return core::ByteSize{n * kBytesPerGiB};
}

}  // namespace pz::memory
