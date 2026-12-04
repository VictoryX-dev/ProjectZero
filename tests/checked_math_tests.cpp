// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

#include "pz/core/checked_math.hpp"
#include "pz/core/error.hpp"
#include "pz/core/types.hpp"

namespace {

using pz::core::ByteSize;
using pz::core::ErrorCategory;
using pz::core::GuestPhysAddr;
using pz::core::GuestVirtAddr;
using pz::core::HostVirtAddr;
using pz::core::StrongId;
using pz::core::align_down;
using pz::core::align_up;
using pz::core::checked_add;
using pz::core::checked_advance;
using pz::core::checked_mul;
using pz::core::checked_sub;
using pz::core::is_aligned;
using pz::core::is_power_of_two;
using pz::core::validate_subrange;

struct TestTag {};
using TestId = StrongId<TestTag, std::uint32_t>;

TEST(TypesTest, StrongAddressAndSizeBasics) {
    constexpr GuestVirtAddr gva{0x1000ULL};
    constexpr GuestPhysAddr gpa{0x2000ULL};
    constexpr HostVirtAddr hva{0x3000ULL};
    constexpr ByteSize sz = ByteSize::kib(4);

    EXPECT_EQ(gva.value(), 0x1000ULL);
    EXPECT_EQ(gpa.value(), 0x2000ULL);
    EXPECT_EQ(hva.value(), 0x3000ULL);
    EXPECT_EQ(sz.value(), 4096ULL);
    EXPECT_FALSE(sz.is_zero());
    EXPECT_TRUE(ByteSize{0}.is_zero());
    EXPECT_EQ(ByteSize::mib(2).value(), 2ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(ByteSize::gib(1).value(), 1024ULL * 1024ULL * 1024ULL);

    EXPECT_LT(GuestVirtAddr{1}, GuestVirtAddr{2});
    EXPECT_EQ(HostVirtAddr::from_ptr(hva.as_ptr()), hva);
    EXPECT_EQ(static_cast<const void*>(hva.as_byte_ptr()), hva.as_ptr());

    constexpr TestId invalid = TestId::invalid();
    EXPECT_FALSE(invalid.is_valid());
    EXPECT_EQ(invalid.value(), 0U);

    constexpr TestId valid{42U};
    EXPECT_TRUE(valid.is_valid());
    EXPECT_EQ(valid.value(), 42U);
    EXPECT_LT(invalid, valid);
}

TEST(CheckedMathTest, CheckedAddBoundariesAndOverflow) {
    constexpr std::uint64_t max64 = std::numeric_limits<std::uint64_t>::max();

    auto ok1 = checked_add<std::uint64_t>(100ULL, 200ULL);
    ASSERT_TRUE(ok1.has_value());
    EXPECT_EQ(*ok1, 300ULL);

    auto ok_max = checked_add<std::uint64_t>(max64, 0ULL);
    ASSERT_TRUE(ok_max.has_value());
    EXPECT_EQ(*ok_max, max64);

    auto ok_exact = checked_add<std::uint64_t>(max64 - 5ULL, 5ULL);
    ASSERT_TRUE(ok_exact.has_value());
    EXPECT_EQ(*ok_exact, max64);

    auto ovf1 = checked_add<std::uint64_t>(max64, 1ULL);
    ASSERT_FALSE(ovf1.has_value());
    EXPECT_EQ(ovf1.error().category, ErrorCategory::ArithmeticOverflow);

    auto ovf2 = checked_add<std::uint64_t>(max64, max64);
    ASSERT_FALSE(ovf2.has_value());
    EXPECT_EQ(ovf2.error().category, ErrorCategory::ArithmeticOverflow);

    constexpr std::uint32_t max32 = std::numeric_limits<std::uint32_t>::max();
    auto ovf32 = checked_add<std::uint32_t>(max32, 1U);
    ASSERT_FALSE(ovf32.has_value());
    EXPECT_EQ(ovf32.error().category, ErrorCategory::ArithmeticOverflow);
}

TEST(CheckedMathTest, CheckedSubBoundariesAndUnderflow) {
    auto ok = checked_sub<std::uint64_t>(500ULL, 500ULL);
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ(*ok, 0ULL);

    auto underflow = checked_sub<std::uint64_t>(499ULL, 500ULL);
    ASSERT_FALSE(underflow.has_value());
    EXPECT_EQ(underflow.error().category, ErrorCategory::ArithmeticOverflow);

    auto zero_underflow = checked_sub<std::uint64_t>(0ULL, 1ULL);
    ASSERT_FALSE(zero_underflow.has_value());
    EXPECT_EQ(zero_underflow.error().category, ErrorCategory::ArithmeticOverflow);
}

TEST(CheckedMathTest, CheckedMulBoundariesAndOverflow) {
    constexpr std::uint64_t max64 = std::numeric_limits<std::uint64_t>::max();

    auto ok_zero = checked_mul<std::uint64_t>(max64, 0ULL);
    ASSERT_TRUE(ok_zero.has_value());
    EXPECT_EQ(*ok_zero, 0ULL);

    auto ok_one = checked_mul<std::uint64_t>(max64, 1ULL);
    ASSERT_TRUE(ok_one.has_value());
    EXPECT_EQ(*ok_one, max64);

    auto ovf = checked_mul<std::uint64_t>(max64 / 2ULL + 1ULL, 2ULL);
    ASSERT_FALSE(ovf.has_value());
    EXPECT_EQ(ovf.error().category, ErrorCategory::ArithmeticOverflow);

    auto ovf_large = checked_mul<std::uint64_t>(1ULL << 40U, 1ULL << 25U);
    ASSERT_FALSE(ovf_large.has_value());
    EXPECT_EQ(ovf_large.error().category, ErrorCategory::ArithmeticOverflow);
}

TEST(CheckedMathTest, AlignmentPredicatesAndRounding) {
    EXPECT_FALSE(is_power_of_two(0ULL));
    EXPECT_TRUE(is_power_of_two(1ULL));
    EXPECT_TRUE(is_power_of_two(2ULL));
    EXPECT_FALSE(is_power_of_two(3ULL));
    EXPECT_TRUE(is_power_of_two(4096ULL));
    EXPECT_TRUE(is_power_of_two(65536ULL));
    EXPECT_FALSE(is_power_of_two(65535ULL));
    EXPECT_TRUE(is_power_of_two(1ULL << 63U));

    EXPECT_FALSE(is_aligned(0ULL, 0ULL));
    EXPECT_FALSE(is_aligned(4096ULL, 0ULL));
    EXPECT_FALSE(is_aligned(4096ULL, 3ULL));
    EXPECT_TRUE(is_aligned(0ULL, 4096ULL));
    EXPECT_TRUE(is_aligned(8192ULL, 4096ULL));
    EXPECT_FALSE(is_aligned(8193ULL, 4096ULL));

    // Invalid alignments for align_up / align_down
    for (std::uint64_t bad_align : {0ULL, 3ULL, 6ULL, 1000ULL, 4095ULL}) {
        auto up_res = align_up(4096ULL, bad_align);
        ASSERT_FALSE(up_res.has_value());
        EXPECT_EQ(up_res.error().category, ErrorCategory::AlignmentViolation);

        auto down_res = align_down(4096ULL, bad_align);
        ASSERT_FALSE(down_res.has_value());
        EXPECT_EQ(down_res.error().category, ErrorCategory::AlignmentViolation);
    }

    // Valid align_up / align_down
    ASSERT_EQ(*align_up(0ULL, 4096ULL), 0ULL);
    ASSERT_EQ(*align_up(1ULL, 4096ULL), 4096ULL);
    ASSERT_EQ(*align_up(4096ULL, 4096ULL), 4096ULL);
    ASSERT_EQ(*align_up(4097ULL, 4096ULL), 8192ULL);

    ASSERT_EQ(*align_down(0ULL, 4096ULL), 0ULL);
    ASSERT_EQ(*align_down(4095ULL, 4096ULL), 0ULL);
    ASSERT_EQ(*align_down(4096ULL, 4096ULL), 4096ULL);
    ASSERT_EQ(*align_down(8191ULL, 4096ULL), 4096ULL);

    // Wrap-around overflow on align_up
    constexpr std::uint64_t max64 = std::numeric_limits<std::uint64_t>::max();
    auto wrap_res = align_up(max64, 4096ULL);
    ASSERT_FALSE(wrap_res.has_value());
    EXPECT_EQ(wrap_res.error().category, ErrorCategory::ArithmeticOverflow);

    auto wrap_edge = align_up(max64 - 4094ULL, 4096ULL);
    ASSERT_FALSE(wrap_edge.has_value());
    EXPECT_EQ(wrap_edge.error().category, ErrorCategory::ArithmeticOverflow);

    // Largest representable 4 KiB aligned value: max64 - 4095
    auto max_aligned = align_up(max64 - 4095ULL, 4096ULL);
    ASSERT_TRUE(max_aligned.has_value());
    EXPECT_EQ(*max_aligned, max64 - 4095ULL);
}

TEST(CheckedMathTest, ValidateSubrangeAndCheckedAdvance) {
    constexpr std::uint64_t max64 = std::numeric_limits<std::uint64_t>::max();

    EXPECT_TRUE(validate_subrange(4096ULL, 0ULL, 4096ULL).has_value());
    EXPECT_TRUE(validate_subrange(4096ULL, 4096ULL, 0ULL).has_value());
    EXPECT_TRUE(validate_subrange(4096ULL, 1024ULL, 3072ULL).has_value());

    auto oob1 = validate_subrange(4096ULL, 4097ULL, 0ULL);
    EXPECT_FALSE(oob1.has_value());

    auto oob2 = validate_subrange(4096ULL, 1024ULL, 3073ULL);
    EXPECT_FALSE(oob2.has_value());

    auto ovf = validate_subrange(max64, max64 - 10ULL, 20ULL);
    ASSERT_FALSE(ovf.has_value());
    EXPECT_EQ(ovf.error().category, ErrorCategory::ArithmeticOverflow);

    auto adv_host = checked_advance(HostVirtAddr{0x1000ULL}, ByteSize{0x200ULL});
    ASSERT_TRUE(adv_host.has_value());
    EXPECT_EQ(adv_host->value(), 0x1200ULL);

    auto adv_host_ovf = checked_advance(HostVirtAddr{max64 - 8ULL}, ByteSize{16ULL});
    ASSERT_FALSE(adv_host_ovf.has_value());
    EXPECT_EQ(adv_host_ovf.error().category, ErrorCategory::ArithmeticOverflow);

    auto adv_guest = checked_advance(GuestVirtAddr{0x80000000ULL}, ByteSize{0x1000ULL});
    ASSERT_TRUE(adv_guest.has_value());
    EXPECT_EQ(adv_guest->value(), 0x80001000ULL);

    auto adv_guest_ovf = checked_advance(GuestVirtAddr{max64}, ByteSize{1ULL});
    ASSERT_FALSE(adv_guest_ovf.has_value());
    EXPECT_EQ(adv_guest_ovf.error().category, ErrorCategory::ArithmeticOverflow);
}

}  // namespace
