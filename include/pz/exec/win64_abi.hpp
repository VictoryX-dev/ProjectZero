// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <pz/core/types.hpp>

#include <compare>
#include <cstdint>
#include <span>

namespace pz::exec {

struct alignas(16) Xmm128Value {
    std::uint64_t low{0};
    std::uint64_t high{0};
    [[nodiscard]] constexpr auto operator<=>(const Xmm128Value&) const noexcept = default;
};

enum AbiViolation : std::uint32_t {
    kAbiClean         = 0,
    kAbiClobberedRbx  = 1u << 0,
    kAbiClobberedRbp  = 1u << 1,
    kAbiClobberedRdi  = 1u << 2,
    kAbiClobberedRsi  = 1u << 3,
    kAbiClobberedR12  = 1u << 4,
    kAbiClobberedR13  = 1u << 5,
    kAbiClobberedR14  = 1u << 6,
    kAbiClobberedR15  = 1u << 7,
    kAbiClobberedXmm  = 1u << 8,
    kAbiStackMismatch = 1u << 9,
};

struct AbiVerifiedCallResult {
    std::uint64_t rax{0};
    double xmm0_f64{0.0};
    std::uint32_t violations{kAbiClean};
    [[nodiscard]] constexpr bool is_clean() const noexcept { return violations == kAbiClean; }
};

[[nodiscard]] AbiVerifiedCallResult call_win64_abi_verified(
    core::HostVirtAddr target_fn,
    std::span<const std::uint64_t> integer_or_stack_args) noexcept;

}  // namespace pz::exec
