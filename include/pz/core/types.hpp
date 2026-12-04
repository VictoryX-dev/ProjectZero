// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>

namespace pz::core {

static_assert(sizeof(std::uintptr_t) <= sizeof(std::uint64_t),
              "Project Zero requires <= 64-bit host pointers");

struct GuestVirtAddr {
    constexpr explicit GuestVirtAddr(std::uint64_t v = 0) noexcept : value_(v) {}

    [[nodiscard]] constexpr std::uint64_t value() const noexcept { return value_; }

    [[nodiscard]] constexpr auto operator<=>(const GuestVirtAddr&) const noexcept = default;

private:
    std::uint64_t value_{0};
};

struct GuestPhysAddr {
    constexpr explicit GuestPhysAddr(std::uint64_t v = 0) noexcept : value_(v) {}

    [[nodiscard]] constexpr std::uint64_t value() const noexcept { return value_; }

    [[nodiscard]] constexpr auto operator<=>(const GuestPhysAddr&) const noexcept = default;

private:
    std::uint64_t value_{0};
};

struct HostVirtAddr {
    constexpr explicit HostVirtAddr(std::uint64_t v = 0) noexcept : value_(v) {}

    [[nodiscard]] static HostVirtAddr from_ptr(const void* p) noexcept {
        return HostVirtAddr{static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(p))};
    }

    [[nodiscard]] constexpr std::uint64_t value() const noexcept { return value_; }

    [[nodiscard]] void* as_ptr() const noexcept {
        return reinterpret_cast<void*>(static_cast<std::uintptr_t>(value_));
    }

    [[nodiscard]] std::byte* as_byte_ptr() const noexcept {
        return reinterpret_cast<std::byte*>(static_cast<std::uintptr_t>(value_));
    }

    [[nodiscard]] constexpr auto operator<=>(const HostVirtAddr&) const noexcept = default;

private:
    std::uint64_t value_{0};
};

struct ByteSize {
    constexpr explicit ByteSize(std::uint64_t v = 0) noexcept : value_(v) {}

    [[nodiscard]] constexpr std::uint64_t value() const noexcept { return value_; }

    [[nodiscard]] static constexpr ByteSize kib(std::uint64_t n) noexcept {
        return ByteSize{n * 1024ULL};
    }

    [[nodiscard]] static constexpr ByteSize mib(std::uint64_t n) noexcept {
        return ByteSize{n * 1024ULL * 1024ULL};
    }

    [[nodiscard]] static constexpr ByteSize gib(std::uint64_t n) noexcept {
        return ByteSize{n * 1024ULL * 1024ULL * 1024ULL};
    }

    [[nodiscard]] constexpr bool is_zero() const noexcept { return value() == 0; }

    [[nodiscard]] constexpr auto operator<=>(const ByteSize&) const noexcept = default;

private:
    std::uint64_t value_{0};
};

template <typename Tag, std::unsigned_integral Underlying = std::uint64_t>
struct StrongId {
    using tag_type = Tag;
    using underlying_type = Underlying;

    constexpr explicit StrongId(Underlying v = Underlying{0}) noexcept : value_(v) {}

    [[nodiscard]] static constexpr StrongId invalid() noexcept {
        return StrongId{Underlying{0}};
    }

    [[nodiscard]] constexpr Underlying value() const noexcept { return value_; }

    [[nodiscard]] constexpr bool is_valid() const noexcept { return value_ != Underlying{0}; }

    [[nodiscard]] constexpr explicit operator bool() const noexcept { return is_valid(); }

    [[nodiscard]] constexpr auto operator<=>(const StrongId&) const noexcept = default;

private:
    Underlying value_{0};
};

}  // namespace pz::core
