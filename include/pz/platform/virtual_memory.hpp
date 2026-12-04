// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"

namespace pz::platform::vm {

enum class PageAccess : std::uint8_t {
    NoAccess = 0,
    ReadOnly,
    ReadWrite,
    ExecuteRead,
    ExecuteReadWrite,
};

struct ReserveOptions {
    core::HostVirtAddr preferred_base{0};
    core::HostVirtAddr min_address{0};
    core::HostVirtAddr max_address{0};
    std::uint64_t alignment{0};
    bool use_placeholder{false};
};

struct MemoryRegionInfo {
    core::HostVirtAddr base{0};
    core::HostVirtAddr allocation_base{0};
    core::ByteSize region_size{0};
    bool is_free{false};
    bool is_reserved{false};
    bool is_committed{false};
    PageAccess access{PageAccess::NoAccess};
};

[[nodiscard]] std::uint64_t system_page_size() noexcept;
[[nodiscard]] std::uint64_t system_allocation_granularity() noexcept;

class VirtualReservation {
public:
    VirtualReservation() noexcept = default;
    ~VirtualReservation() noexcept;

    VirtualReservation(VirtualReservation&& other) noexcept;
    VirtualReservation& operator=(VirtualReservation&& other) noexcept;

    VirtualReservation(const VirtualReservation&) = delete;
    VirtualReservation& operator=(const VirtualReservation&) = delete;

    [[nodiscard]] static core::Result<VirtualReservation> reserve(
        core::ByteSize size,
        const ReserveOptions& options = {}) noexcept;

    [[nodiscard]] core::Status commit(
        core::ByteSize offset,
        core::ByteSize size,
        PageAccess access = PageAccess::ReadWrite) noexcept;

    [[nodiscard]] core::Status decommit(
        core::ByteSize offset,
        core::ByteSize size) noexcept;

    [[nodiscard]] core::Result<PageAccess> protect(
        core::ByteSize offset,
        core::ByteSize size,
        PageAccess new_access) noexcept;

    [[nodiscard]] core::Result<MemoryRegionInfo> query(
        core::ByteSize offset = core::ByteSize{0}) const noexcept;

    core::Status release() noexcept;

    [[nodiscard]] core::HostVirtAddr base() const noexcept { return base_; }
    [[nodiscard]] core::ByteSize size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return base_.value() == 0 || size_.is_zero(); }
    [[nodiscard]] std::span<std::byte> as_span() noexcept;
    [[nodiscard]] std::span<const std::byte> as_span() const noexcept;

private:
    VirtualReservation(core::HostVirtAddr base, core::ByteSize size) noexcept
        : base_(base), size_(size) {}

    core::HostVirtAddr base_{0};
    core::ByteSize size_{0};
};

}  // namespace pz::platform::vm
