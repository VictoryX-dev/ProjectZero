// SPDX-License-Identifier: GPL-3.0-or-later
#include <pz/exec/win64_abi.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace pz::exec {

namespace {

struct alignas(16) Win64AbiCallPacket {
    std::uint64_t target_fn{0};         // 0x00
    std::uint64_t args[12]{};           // 0x08 .. 0x60
    std::uint64_t out_rax{0};           // 0x68
    double        out_xmm0_f64{0.0};    // 0x70
    std::uint32_t out_violations{0};    // 0x78
    std::uint32_t reserved{0};          // 0x7C
};

static_assert(sizeof(Win64AbiCallPacket) == 0x80);
static_assert(offsetof(Win64AbiCallPacket, target_fn) == 0x00);
static_assert(offsetof(Win64AbiCallPacket, args) == 0x08);
static_assert(offsetof(Win64AbiCallPacket, out_rax) == 0x68);
static_assert(offsetof(Win64AbiCallPacket, out_xmm0_f64) == 0x70);
static_assert(offsetof(Win64AbiCallPacket, out_violations) == 0x78);

}  // namespace

extern "C" void pz_abi_checked_call(Win64AbiCallPacket* packet) noexcept;

AbiVerifiedCallResult call_win64_abi_verified(
    core::HostVirtAddr target_fn,
    std::span<const std::uint64_t> integer_or_stack_args) noexcept {
    AbiVerifiedCallResult result{};
    if (target_fn.value() == 0) {
        return result;
    }

    Win64AbiCallPacket packet{};
    packet.target_fn = target_fn.value();
    const std::size_t count = (std::min)(integer_or_stack_args.size(), std::size_t{12});
    for (std::size_t i = 0; i < count; ++i) {
        packet.args[i] = integer_or_stack_args[i];
    }

    pz_abi_checked_call(&packet);

    result.rax = packet.out_rax;
    result.xmm0_f64 = packet.out_xmm0_f64;
    result.violations = packet.out_violations;
    return result;
}

}  // namespace pz::exec
