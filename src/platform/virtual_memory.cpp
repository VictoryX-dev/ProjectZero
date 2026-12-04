// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/platform/virtual_memory.hpp"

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

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <source_location>
#include <string_view>
#include <utility>

#include "pz/core/checked_math.hpp"

namespace pz::platform::vm {

namespace {

struct VmSystemMetrics {
    std::uint64_t page_size{4096};
    std::uint64_t allocation_granularity{65536};
    std::uint64_t min_app_addr{0};
    std::uint64_t max_app_addr{0};
};

const VmSystemMetrics& system_metrics() noexcept {
    static const VmSystemMetrics metrics = []() noexcept {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        return VmSystemMetrics{
            .page_size = static_cast<std::uint64_t>(si.dwPageSize),
            .allocation_granularity = static_cast<std::uint64_t>(si.dwAllocationGranularity),
            .min_app_addr = core::HostVirtAddr::from_ptr(si.lpMinimumApplicationAddress).value(),
            .max_app_addr = core::HostVirtAddr::from_ptr(si.lpMaximumApplicationAddress).value(),
        };
    }();
    return metrics;
}

using VirtualAlloc2Fn = PVOID(WINAPI*)(
    HANDLE process,
    PVOID base_address,
    SIZE_T size,
    ULONG allocation_type,
    ULONG page_protection,
    MEM_EXTENDED_PARAMETER* extended_parameters,
    ULONG parameter_count);

VirtualAlloc2Fn resolve_virtual_alloc2() noexcept {
    static const VirtualAlloc2Fn fn = []() noexcept -> VirtualAlloc2Fn {
        const HMODULE kernel_base = GetModuleHandleW(L"KernelBase.dll");
        if (kernel_base == nullptr) {
            return nullptr;
        }
        const FARPROC proc = GetProcAddress(kernel_base, "VirtualAlloc2");
        if (proc == nullptr) {
            return nullptr;
        }
        static_assert(sizeof(VirtualAlloc2Fn) == sizeof(FARPROC));
        VirtualAlloc2Fn result = nullptr;
        std::memcpy(&result, &proc, sizeof(result));
        return result;
    }();
    return fn;
}

constexpr DWORD to_win32_protect(PageAccess access) noexcept {
    switch (access) {
        case PageAccess::NoAccess:
            return PAGE_NOACCESS;
        case PageAccess::ReadOnly:
            return PAGE_READONLY;
        case PageAccess::ReadWrite:
            return PAGE_READWRITE;
        case PageAccess::ExecuteRead:
            return PAGE_EXECUTE_READ;
        case PageAccess::ExecuteReadWrite:
            return PAGE_EXECUTE_READWRITE;
    }
    return PAGE_NOACCESS;
}

constexpr PageAccess from_win32_protect(DWORD protect) noexcept {
    const DWORD base = protect & 0xFFu;
    switch (base) {
        case PAGE_READONLY:
            return PageAccess::ReadOnly;
        case PAGE_READWRITE:
        case PAGE_WRITECOPY:
            return PageAccess::ReadWrite;
        case PAGE_EXECUTE:
        case PAGE_EXECUTE_READ:
            return PageAccess::ExecuteRead;
        case PAGE_EXECUTE_READWRITE:
        case PAGE_EXECUTE_WRITECOPY:
            return PageAccess::ExecuteReadWrite;
        case PAGE_NOACCESS:
        default:
            return PageAccess::NoAccess;
    }
}

core::Error make_win32_error(
    DWORD win32_err,
    std::string_view message,
    std::source_location loc = std::source_location::current()) noexcept {
    core::ErrorCategory cat = core::ErrorCategory::PlatformWin32;
    switch (win32_err) {
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY:
        case ERROR_COMMITMENT_LIMIT:
        case ERROR_COMMITMENT_MINIMUM:
            cat = core::ErrorCategory::OutOfMemory;
            break;
        case ERROR_ACCESS_DENIED:
        case ERROR_PRIVILEGE_NOT_HELD:
            cat = core::ErrorCategory::PermissionDenied;
            break;
        default:
            break;
    }
    return core::Error::make(cat, message, static_cast<std::uint32_t>(win32_err), loc);
}

core::Result<core::HostVirtAddr> validate_page_subrange(
    core::HostVirtAddr base,
    core::ByteSize total_size,
    core::ByteSize offset,
    core::ByteSize size) noexcept {
    if (base.value() == 0 || total_size.is_zero()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, "virtual reservation is empty"));
    }
    if (size.is_zero()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "operation size must be non-zero"));
    }
    const std::uint64_t page_sz = system_page_size();
    if (!core::is_aligned(offset.value(), page_sz) || !core::is_aligned(size.value(), page_sz)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "offset and size must be aligned to system page size"));
    }
    if (const auto sub = core::validate_subrange(total_size.value(), offset.value(), size.value());
        !sub.has_value()) {
        return std::unexpected(sub.error());
    }
    if (size.value() > std::numeric_limits<SIZE_T>::max()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "size exceeds host SIZE_T"));
    }
    return core::checked_advance(base, offset);
}

}  // namespace

std::uint64_t system_page_size() noexcept {
    return system_metrics().page_size;
}

std::uint64_t system_allocation_granularity() noexcept {
    return system_metrics().allocation_granularity;
}

VirtualReservation::~VirtualReservation() noexcept {
    if (!empty()) {
        (void)release();
    }
}

VirtualReservation::VirtualReservation(VirtualReservation&& other) noexcept
    : base_(std::exchange(other.base_, core::HostVirtAddr{0})),
      size_(std::exchange(other.size_, core::ByteSize{0})) {}

VirtualReservation& VirtualReservation::operator=(VirtualReservation&& other) noexcept {
    if (this != &other) {
        (void)release();
        base_ = std::exchange(other.base_, core::HostVirtAddr{0});
        size_ = std::exchange(other.size_, core::ByteSize{0});
    }
    return *this;
}

core::Result<VirtualReservation> VirtualReservation::reserve(
    core::ByteSize size,
    const ReserveOptions& options) noexcept {
    const auto& sys = system_metrics();
    const std::uint64_t page_sz = sys.page_size;
    const std::uint64_t alloc_gran = sys.allocation_granularity;

    if (size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "reservation size must be non-zero"));
    }
    if (size.value() > std::numeric_limits<SIZE_T>::max()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "reservation size exceeds host SIZE_T"));
    }
    if (!core::is_aligned(size.value(), page_sz)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "reservation size must be aligned to system page size"));
    }

    if (options.use_placeholder && !core::is_aligned(size.value(), alloc_gran)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "placeholder reservation size must be aligned to system allocation granularity"));
    }

    if (options.alignment != 0) {
        if (!core::is_power_of_two(options.alignment) || options.alignment < alloc_gran) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "alignment must be a power of two >= system allocation granularity"));
        }
    }

    const std::uint64_t effective_align =
        (options.alignment != 0) ? options.alignment : alloc_gran;

    if (options.preferred_base.value() != 0 &&
        !core::is_aligned(options.preferred_base.value(), effective_align)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "preferred base address must be aligned to max(allocation granularity, alignment)"));
    }

    const bool has_min = options.min_address.value() != 0;
    const bool has_max = options.max_address.value() != 0;
    const bool has_bounds = has_min || has_max;

    std::uint64_t req_lowest_val = 0;
    std::uint64_t req_highest_val = 0;

    if (has_bounds) {
        if (has_min && has_max && options.min_address.value() >= options.max_address.value()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "min_address must be less than max_address"));
        }

        const std::uint64_t effective_min = has_min ? options.min_address.value() : sys.min_app_addr;
        const std::uint64_t effective_max = has_max ? options.max_address.value() : sys.max_app_addr;

        if (effective_min >= effective_max) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "effective address bounds are empty"));
        }

        const auto aligned_low = core::align_up(effective_min, alloc_gran);
        if (!aligned_low.has_value()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "min_address overflows allocation granularity"));
        }
        req_lowest_val = aligned_low.value();

        // Win32 MEM_ADDRESS_REQUIREMENTS::HighestEndingAddress must be (k * alloc_gran) - 1.
        if ((effective_max & (alloc_gran - 1)) == (alloc_gran - 1)) {
            req_highest_val = effective_max;
        } else {
            const auto aligned_down_max = core::align_down(effective_max, alloc_gran);
            if (!aligned_down_max.has_value() || aligned_down_max.value() == 0) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "max_address is below allocation granularity"));
            }
            req_highest_val = aligned_down_max.value() - 1;
        }

        const auto first_aligned_start = core::align_up(req_lowest_val, effective_align);
        if (!first_aligned_start.has_value() || first_aligned_start.value() > req_highest_val) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "bounded address range has insufficient span"));
        }

        const std::uint64_t available_span_minus_1 = req_highest_val - first_aligned_start.value();
        if (available_span_minus_1 < (size.value() - 1)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "bounded address range is smaller than requested reservation size"));
        }

        if (options.preferred_base.value() != 0) {
            const auto pref_end = core::checked_add(options.preferred_base.value(), size.value());
            if (!pref_end.has_value()) {
                return std::unexpected(pref_end.error());
            }
            if (options.preferred_base.value() < effective_min ||
                (pref_end.value() - 1) > effective_max) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds,
                    "preferred_base range falls outside [min_address, max_address]"));
            }
        }
    }

    const bool needs_virtual_alloc2 =
        options.use_placeholder || options.alignment != 0 || has_bounds;

    PVOID reserved_ptr = nullptr;
    if (needs_virtual_alloc2) {
        const VirtualAlloc2Fn va2 = resolve_virtual_alloc2();
        if (va2 == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "VirtualAlloc2 is unavailable on this host"));
        }

        ULONG alloc_flags = MEM_RESERVE;
        if (options.use_placeholder) {
            alloc_flags |= MEM_RESERVE_PLACEHOLDER;
        }

        if (options.preferred_base.value() != 0) {
            // Win32 forbids supplying MEM_ADDRESS_REQUIREMENTS alongside a non-null BaseAddress;
            // preferred_base was already validated against effective_align and bounds above.
            reserved_ptr = va2(
                nullptr,
                options.preferred_base.as_ptr(),
                static_cast<SIZE_T>(size.value()),
                alloc_flags,
                PAGE_NOACCESS,
                nullptr,
                0);
        } else if (has_bounds || options.alignment != 0) {
            MEM_ADDRESS_REQUIREMENTS addr_req{};
            addr_req.LowestStartingAddress =
                has_min ? reinterpret_cast<PVOID>(static_cast<std::uintptr_t>(req_lowest_val))
                        : nullptr;
            addr_req.HighestEndingAddress =
                has_max ? reinterpret_cast<PVOID>(static_cast<std::uintptr_t>(req_highest_val))
                        : nullptr;
            addr_req.Alignment = static_cast<SIZE_T>(options.alignment);

            MEM_EXTENDED_PARAMETER ext_param{};
            ext_param.Type = MemExtendedParameterAddressRequirements;
            ext_param.Pointer = &addr_req;

            reserved_ptr = va2(
                nullptr,
                nullptr,
                static_cast<SIZE_T>(size.value()),
                alloc_flags,
                PAGE_NOACCESS,
                &ext_param,
                1);
        } else {
            reserved_ptr = va2(
                nullptr,
                nullptr,
                static_cast<SIZE_T>(size.value()),
                alloc_flags,
                PAGE_NOACCESS,
                nullptr,
                0);
        }
    } else {
        reserved_ptr = VirtualAlloc(
            options.preferred_base.as_ptr(),
            static_cast<SIZE_T>(size.value()),
            MEM_RESERVE,
            PAGE_NOACCESS);
    }

    if (reserved_ptr == nullptr) {
        const DWORD err = GetLastError();
        return std::unexpected(make_win32_error(err, "virtual address reservation failed"));
    }

    return VirtualReservation{core::HostVirtAddr::from_ptr(reserved_ptr), size};
}

core::Status VirtualReservation::commit(
    core::ByteSize offset,
    core::ByteSize size,
    PageAccess access) noexcept {
    const auto addr = validate_page_subrange(base_, size_, offset, size);
    if (!addr.has_value()) {
        return std::unexpected(addr.error());
    }

    void* const committed = VirtualAlloc(
        addr.value().as_ptr(),
        static_cast<SIZE_T>(size.value()),
        MEM_COMMIT,
        to_win32_protect(access));
    if (committed == nullptr) {
        const DWORD err = GetLastError();
        return std::unexpected(make_win32_error(err, "VirtualAlloc MEM_COMMIT failed"));
    }

    return core::Status{};
}

core::Status VirtualReservation::decommit(core::ByteSize offset, core::ByteSize size) noexcept {
    const auto addr = validate_page_subrange(base_, size_, offset, size);
    if (!addr.has_value()) {
        return std::unexpected(addr.error());
    }

    if (VirtualFree(addr.value().as_ptr(), static_cast<SIZE_T>(size.value()), MEM_DECOMMIT) == 0) {
        const DWORD err = GetLastError();
        return std::unexpected(make_win32_error(err, "VirtualFree MEM_DECOMMIT failed"));
    }

    return core::Status{};
}

core::Result<PageAccess> VirtualReservation::protect(
    core::ByteSize offset,
    core::ByteSize size,
    PageAccess new_access) noexcept {
    const auto addr = validate_page_subrange(base_, size_, offset, size);
    if (!addr.has_value()) {
        return std::unexpected(addr.error());
    }

    DWORD old_protect = 0;
    if (VirtualProtect(
            addr.value().as_ptr(),
            static_cast<SIZE_T>(size.value()),
            to_win32_protect(new_access),
            &old_protect) == 0) {
        const DWORD err = GetLastError();
        return std::unexpected(make_win32_error(err, "VirtualProtect failed"));
    }

    return from_win32_protect(old_protect);
}

core::Result<MemoryRegionInfo> VirtualReservation::query(core::ByteSize offset) const noexcept {
    if (empty()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, "virtual reservation is empty"));
    }
    if (offset.value() >= size_.value()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::OutOfBounds, "query offset exceeds reservation size"));
    }
    const auto addr = core::checked_advance(base_, offset);
    if (!addr.has_value()) {
        return std::unexpected(addr.error());
    }

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(addr.value().as_ptr(), &mbi, sizeof(mbi)) == 0) {
        const DWORD err = GetLastError();
        return std::unexpected(make_win32_error(err, "VirtualQuery failed"));
    }

    MemoryRegionInfo info{};
    info.base = core::HostVirtAddr::from_ptr(mbi.BaseAddress);
    info.allocation_base = core::HostVirtAddr::from_ptr(mbi.AllocationBase);
    info.region_size = core::ByteSize{static_cast<std::uint64_t>(mbi.RegionSize)};
    info.is_free = (mbi.State == MEM_FREE);
    info.is_reserved = (mbi.State == MEM_RESERVE);
    info.is_committed = (mbi.State == MEM_COMMIT);
    info.access = info.is_committed ? from_win32_protect(mbi.Protect) : PageAccess::NoAccess;
    return info;
}

core::Status VirtualReservation::release() noexcept {
    if (empty()) {
        base_ = core::HostVirtAddr{0};
        size_ = core::ByteSize{0};
        return core::Status{};
    }

    // Win32 requires dwSize == 0 for MEM_RELEASE.
    if (VirtualFree(base_.as_ptr(), 0, MEM_RELEASE) == 0) {
        const DWORD err = GetLastError();
        return std::unexpected(make_win32_error(err, "VirtualFree MEM_RELEASE failed"));
    }

    base_ = core::HostVirtAddr{0};
    size_ = core::ByteSize{0};
    return core::Status{};
}

std::span<std::byte> VirtualReservation::as_span() noexcept {
    if (empty()) {
        return {};
    }
    return std::span<std::byte>{base_.as_byte_ptr(), static_cast<std::size_t>(size_.value())};
}

std::span<const std::byte> VirtualReservation::as_span() const noexcept {
    if (empty()) {
        return {};
    }
    return std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(base_.as_ptr()),
        static_cast<std::size_t>(size_.value())};
}

}  // namespace pz::platform::vm
