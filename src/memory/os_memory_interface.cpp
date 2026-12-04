// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/memory/os_memory_interface.hpp"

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
#include <memory>
#include <mutex>
#include <source_location>
#include <string_view>

#include "pz/core/checked_math.hpp"

namespace pz::memory {

namespace {

template <typename FnPtr>
FnPtr resolve_kernelbase_proc(const char* name) noexcept {
    const HMODULE kb = GetModuleHandleW(L"KernelBase.dll");
    if (kb == nullptr) {
        return nullptr;
    }
    const FARPROC proc = GetProcAddress(kb, name);
    if (proc == nullptr) {
        return nullptr;
    }
    static_assert(sizeof(FnPtr) == sizeof(FARPROC));
    FnPtr fn = nullptr;
    std::memcpy(&fn, &proc, sizeof(fn));
    return fn;
}

using VirtualAlloc2Fn = PVOID(WINAPI*)(
    HANDLE process,
    PVOID base_address,
    SIZE_T size,
    ULONG allocation_type,
    ULONG page_protection,
    MEM_EXTENDED_PARAMETER* extended_parameters,
    ULONG parameter_count);

using CreateFileMapping2Fn = HANDLE(WINAPI*)(
    HANDLE file,
    SECURITY_ATTRIBUTES* security_attributes,
    ULONG desired_access,
    ULONG page_protection,
    ULONG allocation_attributes,
    ULONG64 maximum_size,
    PCWSTR name,
    MEM_EXTENDED_PARAMETER* extended_parameters,
    ULONG parameter_count);

using MapViewOfFile3Fn = PVOID(WINAPI*)(
    HANDLE file_mapping,
    HANDLE process,
    PVOID base_address,
    ULONG64 offset,
    SIZE_T view_size,
    ULONG allocation_type,
    ULONG page_protection,
    MEM_EXTENDED_PARAMETER* extended_parameters,
    ULONG parameter_count);

using UnmapViewOfFile2Fn = BOOL(WINAPI*)(
    HANDLE process,
    PVOID base_address,
    ULONG unmap_flags);

struct KernelBaseMemoryProcs {
    VirtualAlloc2Fn virtual_alloc2{nullptr};
    CreateFileMapping2Fn create_file_mapping2{nullptr};
    MapViewOfFile3Fn map_view_of_file3{nullptr};
    UnmapViewOfFile2Fn unmap_view_of_file2{nullptr};
};

const KernelBaseMemoryProcs& kernelbase_procs() noexcept {
    static const KernelBaseMemoryProcs procs = []() noexcept {
        return KernelBaseMemoryProcs{
            .virtual_alloc2 = resolve_kernelbase_proc<VirtualAlloc2Fn>("VirtualAlloc2"),
            .create_file_mapping2 =
                resolve_kernelbase_proc<CreateFileMapping2Fn>("CreateFileMapping2"),
            .map_view_of_file3 = resolve_kernelbase_proc<MapViewOfFile3Fn>("MapViewOfFile3"),
            .unmap_view_of_file2 = resolve_kernelbase_proc<UnmapViewOfFile2Fn>("UnmapViewOfFile2"),
        };
    }();
    return procs;
}

constexpr DWORD to_win32_protect(platform::vm::PageAccess access) noexcept {
    switch (access) {
        case platform::vm::PageAccess::NoAccess:
            return PAGE_NOACCESS;
        case platform::vm::PageAccess::ReadOnly:
            return PAGE_READONLY;
        case platform::vm::PageAccess::ReadWrite:
            return PAGE_READWRITE;
        case platform::vm::PageAccess::ExecuteRead:
            return PAGE_EXECUTE_READ;
        case platform::vm::PageAccess::ExecuteReadWrite:
            return PAGE_EXECUTE_READWRITE;
    }
    return PAGE_NOACCESS;
}

constexpr platform::vm::PageAccess from_win32_protect(DWORD protect) noexcept {
    const DWORD base = protect & 0xFFu;
    switch (base) {
        case PAGE_READONLY:
            return platform::vm::PageAccess::ReadOnly;
        case PAGE_READWRITE:
        case PAGE_WRITECOPY:
            return platform::vm::PageAccess::ReadWrite;
        case PAGE_EXECUTE:
        case PAGE_EXECUTE_READ:
            return platform::vm::PageAccess::ExecuteRead;
        case PAGE_EXECUTE_READWRITE:
        case PAGE_EXECUTE_WRITECOPY:
            return platform::vm::PageAccess::ExecuteReadWrite;
        case PAGE_NOACCESS:
        default:
            return platform::vm::PageAccess::NoAccess;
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

}  // namespace

void Win32OsMemoryProvider::record_call(OsMemoryOp op) noexcept {
    const auto idx = static_cast<std::size_t>(op);
    if (idx < counts_.size()) {
        counts_[idx].fetch_add(1, std::memory_order_relaxed);
    }
}

core::Result<core::HostVirtAddr> Win32OsMemoryProvider::reserve_placeholder_aperture(
    core::ByteSize size,
    std::uint64_t alignment) noexcept {
    record_call(OsMemoryOp::ReservePlaceholderAperture);

    const std::uint64_t alloc_gran = platform::vm::system_allocation_granularity();
    if (size.is_zero() || size.value() > std::numeric_limits<SIZE_T>::max()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid placeholder aperture size"));
    }
    if (!core::is_aligned(size.value(), alloc_gran)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "placeholder aperture size must be aligned to allocation granularity"));
    }
    if (alignment != 0 && (!core::is_power_of_two(alignment) || alignment < alloc_gran)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "placeholder aperture alignment must be power of two >= allocation granularity"));
    }

    const auto& procs = kernelbase_procs();
    if (procs.virtual_alloc2 == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "VirtualAlloc2 is unavailable on this host"));
    }

    PVOID ptr = nullptr;
    if (alignment != 0) {
        MEM_ADDRESS_REQUIREMENTS req{};
        req.Alignment = static_cast<SIZE_T>(alignment);
        MEM_EXTENDED_PARAMETER ext{};
        ext.Type = MemExtendedParameterAddressRequirements;
        ext.Pointer = &req;
        ptr = procs.virtual_alloc2(
            nullptr,
            nullptr,
            static_cast<SIZE_T>(size.value()),
            MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
            PAGE_NOACCESS,
            &ext,
            1);
    } else {
        ptr = procs.virtual_alloc2(
            nullptr,
            nullptr,
            static_cast<SIZE_T>(size.value()),
            MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
            PAGE_NOACCESS,
            nullptr,
            0);
    }

    if (ptr == nullptr) {
        return std::unexpected(
            make_win32_error(GetLastError(), "VirtualAlloc2 placeholder reservation failed"));
    }
    return core::HostVirtAddr::from_ptr(ptr);
}

core::Result<core::HostVirtAddr> Win32OsMemoryProvider::reserve_virtual(
    core::ByteSize size,
    std::uint64_t alignment) noexcept {
    record_call(OsMemoryOp::ReserveVirtual);

    const std::uint64_t page_sz = platform::vm::system_page_size();
    const std::uint64_t alloc_gran = platform::vm::system_allocation_granularity();
    if (size.is_zero() || size.value() > std::numeric_limits<SIZE_T>::max()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid reserve size"));
    }
    if (!core::is_aligned(size.value(), page_sz)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation, "reserve size must be page-aligned"));
    }
    if (alignment != 0 && (!core::is_power_of_two(alignment) || alignment < alloc_gran)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "reserve alignment must be power of two >= allocation granularity"));
    }

    PVOID ptr = nullptr;
    if (alignment != 0) {
        const auto& procs = kernelbase_procs();
        if (procs.virtual_alloc2 == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "VirtualAlloc2 is unavailable for aligned reserve"));
        }
        MEM_ADDRESS_REQUIREMENTS req{};
        req.Alignment = static_cast<SIZE_T>(alignment);
        MEM_EXTENDED_PARAMETER ext{};
        ext.Type = MemExtendedParameterAddressRequirements;
        ext.Pointer = &req;
        ptr = procs.virtual_alloc2(
            nullptr,
            nullptr,
            static_cast<SIZE_T>(size.value()),
            MEM_RESERVE,
            PAGE_NOACCESS,
            &ext,
            1);
    } else {
        ptr = VirtualAlloc(nullptr, static_cast<SIZE_T>(size.value()), MEM_RESERVE, PAGE_NOACCESS);
    }

    if (ptr == nullptr) {
        return std::unexpected(make_win32_error(GetLastError(), "VirtualAlloc reserve failed"));
    }
    return core::HostVirtAddr::from_ptr(ptr);
}

core::Status Win32OsMemoryProvider::commit_virtual(
    core::HostVirtAddr address,
    core::ByteSize size,
    platform::vm::PageAccess access) noexcept {
    record_call(OsMemoryOp::CommitVirtual);

    if (address.value() == 0 || size.is_zero() || size.value() > std::numeric_limits<SIZE_T>::max()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid commit range"));
    }
    void* const ptr = VirtualAlloc(
        address.as_ptr(), static_cast<SIZE_T>(size.value()), MEM_COMMIT, to_win32_protect(access));
    if (ptr == nullptr) {
        return std::unexpected(make_win32_error(GetLastError(), "VirtualAlloc commit failed"));
    }
    return core::Status{};
}

core::Status Win32OsMemoryProvider::decommit_virtual(
    core::HostVirtAddr address,
    core::ByteSize size) noexcept {
    record_call(OsMemoryOp::DecommitVirtual);

    if (address.value() == 0 || size.is_zero() || size.value() > std::numeric_limits<SIZE_T>::max()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid decommit range"));
    }
    if (VirtualFree(address.as_ptr(), static_cast<SIZE_T>(size.value()), MEM_DECOMMIT) == 0) {
        return std::unexpected(make_win32_error(GetLastError(), "VirtualFree decommit failed"));
    }
    return core::Status{};
}

core::Status Win32OsMemoryProvider::release_virtual(core::HostVirtAddr base) noexcept {
    record_call(OsMemoryOp::ReleaseVirtual);

    if (base.value() == 0) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "null release base"));
    }
    if (VirtualFree(base.as_ptr(), 0, MEM_RELEASE) == 0) {
        return std::unexpected(make_win32_error(GetLastError(), "VirtualFree release failed"));
    }
    return core::Status{};
}

core::Status Win32OsMemoryProvider::split_placeholder(
    core::HostVirtAddr address,
    core::ByteSize size) noexcept {
    record_call(OsMemoryOp::SplitPlaceholder);

    if (address.value() == 0 || size.is_zero() || size.value() > std::numeric_limits<SIZE_T>::max()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid placeholder split range"));
    }
    if (VirtualFree(
            address.as_ptr(),
            static_cast<SIZE_T>(size.value()),
            MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == 0) {
        return std::unexpected(
            make_win32_error(GetLastError(), "VirtualFree MEM_PRESERVE_PLACEHOLDER split failed"));
    }
    return core::Status{};
}

core::Status Win32OsMemoryProvider::coalesce_placeholders(
    core::HostVirtAddr address,
    core::ByteSize size) noexcept {
    record_call(OsMemoryOp::CoalescePlaceholders);

    if (address.value() == 0 || size.is_zero() || size.value() > std::numeric_limits<SIZE_T>::max()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid placeholder coalesce range"));
    }
    if (VirtualFree(
            address.as_ptr(),
            static_cast<SIZE_T>(size.value()),
            MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS) == 0) {
        return std::unexpected(make_win32_error(
            GetLastError(), "VirtualFree MEM_COALESCE_PLACEHOLDERS failed"));
    }
    return core::Status{};
}

core::Result<void*> Win32OsMemoryProvider::create_section(
    core::ByteSize size,
    platform::vm::PageAccess max_access) noexcept {
    record_call(OsMemoryOp::CreateSection);

    if (size.is_zero()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "section size must be non-zero"));
    }
    const auto& procs = kernelbase_procs();
    if (procs.create_file_mapping2 == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "CreateFileMapping2 is unavailable on this host"));
    }

    const bool wants_exec = (max_access == platform::vm::PageAccess::ExecuteRead) ||
                            (max_access == platform::vm::PageAccess::ExecuteReadWrite);
    // CreateFileMapping2 requires SECTION_MAP_EXECUTE (0x08), not only FILE_MAP_EXECUTE (0x20),
    // so subsequent MapViewOfFile3(..., PAGE_EXECUTE_READ) views succeed.
    const ULONG desired_access =
        wants_exec ? (SECTION_MAP_READ | SECTION_MAP_WRITE | SECTION_MAP_EXECUTE | FILE_MAP_EXECUTE)
                   : (SECTION_MAP_READ | SECTION_MAP_WRITE);
    const ULONG section_protect = wants_exec ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;

    HANDLE handle = procs.create_file_mapping2(
        INVALID_HANDLE_VALUE,
        nullptr,
        desired_access,
        section_protect,
        SEC_COMMIT,
        static_cast<ULONG64>(size.value()),
        nullptr,
        nullptr,
        0);
    if (handle == nullptr) {
        return std::unexpected(make_win32_error(GetLastError(), "CreateFileMapping2 failed"));
    }
    return static_cast<void*>(handle);
}

core::Status Win32OsMemoryProvider::close_section(void* section_handle) noexcept {
    record_call(OsMemoryOp::CloseSection);

    if (section_handle == nullptr) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "null section handle"));
    }
    if (CloseHandle(static_cast<HANDLE>(section_handle)) == 0) {
        return std::unexpected(make_win32_error(GetLastError(), "CloseHandle(section) failed"));
    }
    return core::Status{};
}

core::Result<core::HostVirtAddr> Win32OsMemoryProvider::map_section_view(
    void* section_handle,
    core::HostVirtAddr target_placeholder,
    core::ByteSize section_offset,
    core::ByteSize view_size,
    platform::vm::PageAccess access) noexcept {
    record_call(OsMemoryOp::MapSectionView);

    if (section_handle == nullptr || target_placeholder.value() == 0 || view_size.is_zero() ||
        view_size.value() > std::numeric_limits<SIZE_T>::max()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid map_section_view args"));
    }
    const auto& procs = kernelbase_procs();
    if (procs.map_view_of_file3 == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "MapViewOfFile3 is unavailable on this host"));
    }

    PVOID mapped = procs.map_view_of_file3(
        static_cast<HANDLE>(section_handle),
        GetCurrentProcess(),
        target_placeholder.as_ptr(),
        static_cast<ULONG64>(section_offset.value()),
        static_cast<SIZE_T>(view_size.value()),
        MEM_REPLACE_PLACEHOLDER,
        to_win32_protect(access),
        nullptr,
        0);
    if (mapped == nullptr) {
        return std::unexpected(make_win32_error(GetLastError(), "MapViewOfFile3 failed"));
    }
    return core::HostVirtAddr::from_ptr(mapped);
}

core::Status Win32OsMemoryProvider::unmap_section_view_preserve_placeholder(
    core::HostVirtAddr view_base) noexcept {
    record_call(OsMemoryOp::UnmapSectionView);

    if (view_base.value() == 0) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "null view_base"));
    }
    const auto& procs = kernelbase_procs();
    if (procs.unmap_view_of_file2 == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "UnmapViewOfFile2 is unavailable on this host"));
    }

    if (procs.unmap_view_of_file2(GetCurrentProcess(), view_base.as_ptr(), MEM_PRESERVE_PLACEHOLDER) ==
        0) {
        return std::unexpected(
            make_win32_error(GetLastError(), "UnmapViewOfFile2 MEM_PRESERVE_PLACEHOLDER failed"));
    }
    return core::Status{};
}

core::Result<platform::vm::PageAccess> Win32OsMemoryProvider::protect_virtual(
    core::HostVirtAddr address,
    core::ByteSize size,
    platform::vm::PageAccess new_access) noexcept {
    record_call(OsMemoryOp::ProtectVirtual);

    if (address.value() == 0 || size.is_zero() || size.value() > std::numeric_limits<SIZE_T>::max()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid protect_virtual range"));
    }
    DWORD old_protect = 0;
    if (VirtualProtect(
            address.as_ptr(),
            static_cast<SIZE_T>(size.value()),
            to_win32_protect(new_access),
            &old_protect) == 0) {
        return std::unexpected(make_win32_error(GetLastError(), "VirtualProtect failed"));
    }
    return from_win32_protect(old_protect);
}

OsMemoryCallCounts Win32OsMemoryProvider::call_counts() const noexcept {
    OsMemoryCallCounts snap{};
    for (std::size_t i = 0; i < counts_.size(); ++i) {
        snap.ops[i] = counts_[i].load(std::memory_order_relaxed);
    }
    return snap;
}

void Win32OsMemoryProvider::reset_call_counts() noexcept {
    for (auto& c : counts_) {
        c.store(0, std::memory_order_relaxed);
    }
}

FaultInjectingOsMemoryProvider::FaultInjectingOsMemoryProvider(
    std::shared_ptr<IOsMemoryProvider> delegate)
    : delegate_(delegate ? std::move(delegate) : std::make_shared<Win32OsMemoryProvider>()) {}

void FaultInjectingOsMemoryProvider::fail_on_nth_call(
    OsMemoryOp op,
    std::uint64_t nth_from_one,
    core::Error injected_error) noexcept {
    if (nth_from_one == 0) {
        return;
    }
    std::scoped_lock lock(fault_mutex_);
    try {
        rules_.push_back(FaultRule{
            .op = op,
            .nth_from_one = nth_from_one,
            .error = injected_error,
            .triggered = false,
        });
    } catch (...) {
        // noexcept fault registration fallback: ignore on allocation failure.
    }
}

void FaultInjectingOsMemoryProvider::clear_faults() noexcept {
    std::scoped_lock lock(fault_mutex_);
    rules_.clear();
    fault_op_calls_.fill(0);
}

core::Status FaultInjectingOsMemoryProvider::check_fault(OsMemoryOp op) noexcept {
    const auto idx = static_cast<std::size_t>(op);
    if (idx < total_counts_.size()) {
        total_counts_[idx].fetch_add(1, std::memory_order_relaxed);
    }

    std::scoped_lock lock(fault_mutex_);
    if (idx >= fault_op_calls_.size()) {
        return core::Status{};
    }
    const std::uint64_t call_num = ++fault_op_calls_[idx];
    for (auto& rule : rules_) {
        if (!rule.triggered && rule.op == op && rule.nth_from_one == call_num) {
            rule.triggered = true;
            return std::unexpected(rule.error);
        }
    }
    return core::Status{};
}

core::Result<core::HostVirtAddr> FaultInjectingOsMemoryProvider::reserve_placeholder_aperture(
    core::ByteSize size,
    std::uint64_t alignment) noexcept {
    if (const auto f = check_fault(OsMemoryOp::ReservePlaceholderAperture); !f.has_value()) {
        return std::unexpected(f.error());
    }
    return delegate_->reserve_placeholder_aperture(size, alignment);
}

core::Result<core::HostVirtAddr> FaultInjectingOsMemoryProvider::reserve_virtual(
    core::ByteSize size,
    std::uint64_t alignment) noexcept {
    if (const auto f = check_fault(OsMemoryOp::ReserveVirtual); !f.has_value()) {
        return std::unexpected(f.error());
    }
    return delegate_->reserve_virtual(size, alignment);
}

core::Status FaultInjectingOsMemoryProvider::commit_virtual(
    core::HostVirtAddr address,
    core::ByteSize size,
    platform::vm::PageAccess access) noexcept {
    if (const auto f = check_fault(OsMemoryOp::CommitVirtual); !f.has_value()) {
        return f;
    }
    return delegate_->commit_virtual(address, size, access);
}

core::Status FaultInjectingOsMemoryProvider::decommit_virtual(
    core::HostVirtAddr address,
    core::ByteSize size) noexcept {
    if (const auto f = check_fault(OsMemoryOp::DecommitVirtual); !f.has_value()) {
        return f;
    }
    return delegate_->decommit_virtual(address, size);
}

core::Status FaultInjectingOsMemoryProvider::release_virtual(core::HostVirtAddr base) noexcept {
    if (const auto f = check_fault(OsMemoryOp::ReleaseVirtual); !f.has_value()) {
        return f;
    }
    return delegate_->release_virtual(base);
}

core::Status FaultInjectingOsMemoryProvider::split_placeholder(
    core::HostVirtAddr address,
    core::ByteSize size) noexcept {
    if (const auto f = check_fault(OsMemoryOp::SplitPlaceholder); !f.has_value()) {
        return f;
    }
    return delegate_->split_placeholder(address, size);
}

core::Status FaultInjectingOsMemoryProvider::coalesce_placeholders(
    core::HostVirtAddr address,
    core::ByteSize size) noexcept {
    if (const auto f = check_fault(OsMemoryOp::CoalescePlaceholders); !f.has_value()) {
        return f;
    }
    return delegate_->coalesce_placeholders(address, size);
}

core::Result<void*> FaultInjectingOsMemoryProvider::create_section(
    core::ByteSize size,
    platform::vm::PageAccess max_access) noexcept {
    if (const auto f = check_fault(OsMemoryOp::CreateSection); !f.has_value()) {
        return std::unexpected(f.error());
    }
    return delegate_->create_section(size, max_access);
}

core::Status FaultInjectingOsMemoryProvider::close_section(void* section_handle) noexcept {
    if (const auto f = check_fault(OsMemoryOp::CloseSection); !f.has_value()) {
        return f;
    }
    return delegate_->close_section(section_handle);
}

core::Result<core::HostVirtAddr> FaultInjectingOsMemoryProvider::map_section_view(
    void* section_handle,
    core::HostVirtAddr target_placeholder,
    core::ByteSize section_offset,
    core::ByteSize view_size,
    platform::vm::PageAccess access) noexcept {
    if (const auto f = check_fault(OsMemoryOp::MapSectionView); !f.has_value()) {
        return std::unexpected(f.error());
    }
    return delegate_->map_section_view(
        section_handle, target_placeholder, section_offset, view_size, access);
}

core::Status FaultInjectingOsMemoryProvider::unmap_section_view_preserve_placeholder(
    core::HostVirtAddr view_base) noexcept {
    if (const auto f = check_fault(OsMemoryOp::UnmapSectionView); !f.has_value()) {
        return f;
    }
    return delegate_->unmap_section_view_preserve_placeholder(view_base);
}

core::Result<platform::vm::PageAccess> FaultInjectingOsMemoryProvider::protect_virtual(
    core::HostVirtAddr address,
    core::ByteSize size,
    platform::vm::PageAccess new_access) noexcept {
    if (const auto f = check_fault(OsMemoryOp::ProtectVirtual); !f.has_value()) {
        return std::unexpected(f.error());
    }
    return delegate_->protect_virtual(address, size, new_access);
}

OsMemoryCallCounts FaultInjectingOsMemoryProvider::call_counts() const noexcept {
    OsMemoryCallCounts snap{};
    for (std::size_t i = 0; i < total_counts_.size(); ++i) {
        snap.ops[i] = total_counts_[i].load(std::memory_order_relaxed);
    }
    return snap;
}

void FaultInjectingOsMemoryProvider::reset_call_counts() noexcept {
    for (auto& c : total_counts_) {
        c.store(0, std::memory_order_relaxed);
    }
    delegate_->reset_call_counts();
}

}  // namespace pz::memory
