// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/core/platform_caps.hpp"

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

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <new>
#include <vector>

namespace pz::core {

namespace {

template <typename FnPtr>
FnPtr load_proc(HMODULE module, const char* name) noexcept {
    if (module == nullptr) {
        return nullptr;
    }
    const FARPROC proc = GetProcAddress(module, name);
    if (proc == nullptr) {
        return nullptr;
    }
    static_assert(sizeof(FnPtr) == sizeof(FARPROC));
    FnPtr fn = nullptr;
    std::memcpy(&fn, &proc, sizeof(fn));
    return fn;
}

using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
using NtQuerySystemInformationFn = LONG(WINAPI*)(ULONG, PVOID, ULONG, PULONG);

// SystemCodeIntegrityInformation (class 103 / 0x67).
struct SystemCodeIntegrityInfo {
    ULONG length{sizeof(SystemCodeIntegrityInfo)};
    ULONG code_integrity_options{0};
};

// SystemIsolatedUserModeInformation (class 165 / 0xA5).
struct SystemIsolatedUserModeInfo {
    std::uint8_t flags0{0};
    std::uint8_t flags1{0};
    std::uint8_t spare0[6]{};
    std::uint64_t spare1{0};
};

static_assert(sizeof(SystemCodeIntegrityInfo) == 8);
static_assert(sizeof(SystemIsolatedUserModeInfo) == 16);

CapabilityState query_vbs_state(HMODULE ntdll) noexcept {
    const auto nt_query = load_proc<NtQuerySystemInformationFn>(ntdll, "NtQuerySystemInformation");
    if (nt_query == nullptr) {
        return CapabilityState::Unknown;
    }

    constexpr ULONG kSystemCodeIntegrityInformation = 0x67u;
    constexpr ULONG kSystemIsolatedUserModeInformation = 0xA5u;
    constexpr ULONG kCodeIntegrityHvciKmciEnabled = 0x00000400u;
    constexpr ULONG kCodeIntegrityHvciIumEnabled = 0x00002000u;

    SystemIsolatedUserModeInfo ium{};
    ULONG ium_ret_len = 0;
    const LONG ium_status = nt_query(
        kSystemIsolatedUserModeInformation,
        &ium,
        static_cast<ULONG>(sizeof(ium)),
        &ium_ret_len);

    SystemCodeIntegrityInfo ci{};
    ULONG ci_ret_len = 0;
    const LONG ci_status = nt_query(
        kSystemCodeIntegrityInformation,
        &ci,
        static_cast<ULONG>(sizeof(ci)),
        &ci_ret_len);

    const bool ci_reports_hvci =
        (ci_status == 0) &&
        ((ci.code_integrity_options & (kCodeIntegrityHvciKmciEnabled | kCodeIntegrityHvciIumEnabled)) != 0u);

    if (ci_reports_hvci) {
        return CapabilityState::Enabled;
    }

    if (ium_status == 0 && ium_ret_len == sizeof(ium)) {
        const bool secure_kernel_running = (ium.flags0 & 0x01u) != 0u;
        const bool hvci_enabled = (ium.flags0 & 0x02u) != 0u;
        return (secure_kernel_running || hvci_enabled)
                   ? CapabilityState::Enabled
                   : CapabilityState::Disabled;
    }

    // Do not fabricate Disabled when the kernel query is denied or unsupported.
    return CapabilityState::Unknown;
}

}  // namespace

Result<PlatformCapabilities> query_platform_capabilities() noexcept {
    PlatformCapabilities caps{};

    SYSTEM_INFO sys_info{};
    GetSystemInfo(&sys_info);
    caps.page_size = static_cast<std::uint64_t>(sys_info.dwPageSize);
    caps.allocation_granularity = static_cast<std::uint64_t>(sys_info.dwAllocationGranularity);
    caps.min_application_address = HostVirtAddr::from_ptr(sys_info.lpMinimumApplicationAddress);
    caps.max_application_address = HostVirtAddr::from_ptr(sys_info.lpMaximumApplicationAddress);
    caps.large_page_minimum = static_cast<std::uint64_t>(GetLargePageMinimum());

    MEMORYSTATUSEX mem_status{};
    mem_status.dwLength = sizeof(mem_status);
    if (GlobalMemoryStatusEx(&mem_status) == 0) {
        return std::unexpected(Error::make(
            ErrorCategory::PlatformWin32,
            "GlobalMemoryStatusEx failed",
            static_cast<std::uint32_t>(GetLastError())));
    }
    caps.total_physical_memory_bytes = static_cast<std::uint64_t>(mem_status.ullTotalPhys);

    // Query processor topology (physical cores, logical processors, NUMA nodes).
    DWORD buf_len = 0;
    (void)GetLogicalProcessorInformationEx(RelationAll, nullptr, &buf_len);
    const DWORD size_err = GetLastError();
    if (size_err != ERROR_INSUFFICIENT_BUFFER || buf_len == 0) {
        return std::unexpected(Error::make(
            ErrorCategory::PlatformWin32,
            "GetLogicalProcessorInformationEx size query failed",
            static_cast<std::uint32_t>(size_err)));
    }

    std::vector<std::byte> topology_buf;
    try {
        topology_buf.resize(buf_len);
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error::make(
            ErrorCategory::OutOfMemory,
            "failed to allocate processor topology buffer"));
    }

    auto* raw_info =
        reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(topology_buf.data());
    if (GetLogicalProcessorInformationEx(RelationAll, raw_info, &buf_len) == 0) {
        return std::unexpected(Error::make(
            ErrorCategory::PlatformWin32,
            "GetLogicalProcessorInformationEx failed",
            static_cast<std::uint32_t>(GetLastError())));
    }

    constexpr std::size_t kHeaderSize =
        offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor);
    constexpr std::size_t kProcMinSize = kHeaderSize + sizeof(PROCESSOR_RELATIONSHIP);
    constexpr std::size_t kGroupMasksOffset =
        kHeaderSize + offsetof(PROCESSOR_RELATIONSHIP, GroupMask);
    constexpr std::size_t kNumaMinSize = kHeaderSize + sizeof(NUMA_NODE_RELATIONSHIP);

    std::uint32_t logical_from_cores = 0;
    std::size_t offset = 0;
    while (offset + kHeaderSize <= buf_len) {
        const auto* entry = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
            topology_buf.data() + offset);
        const std::size_t record_size = static_cast<std::size_t>(entry->Size);
        if (record_size < kHeaderSize || record_size > buf_len - offset) {
            break;
        }

        if (entry->Relationship == RelationProcessorCore && record_size >= kProcMinSize) {
            ++caps.physical_core_count;
            const std::size_t max_groups =
                (record_size - kGroupMasksOffset) / sizeof(GROUP_AFFINITY);
            const std::size_t group_count =
                std::min(static_cast<std::size_t>(entry->Processor.GroupCount), max_groups);
            for (std::size_t g = 0; g < group_count; ++g) {
                GROUP_AFFINITY affinity{};
                std::memcpy(
                    &affinity,
                    topology_buf.data() + offset + kGroupMasksOffset + (g * sizeof(GROUP_AFFINITY)),
                    sizeof(affinity));
                logical_from_cores += static_cast<std::uint32_t>(
                    std::popcount(static_cast<std::uint64_t>(affinity.Mask)));
            }
        } else if (entry->Relationship == RelationNumaNode && record_size >= kNumaMinSize) {
            ++caps.numa_node_count;
        }

        offset += record_size;
    }

    const DWORD active_logical = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (active_logical != 0) {
        caps.logical_processor_count = static_cast<std::uint32_t>(active_logical);
    } else if (logical_from_cores != 0) {
        caps.logical_processor_count = logical_from_cores;
    } else {
        caps.logical_processor_count = static_cast<std::uint32_t>(sys_info.dwNumberOfProcessors);
    }

    if (caps.numa_node_count == 0) {
        ULONG highest_node = 0;
        if (GetNumaHighestNodeNumber(&highest_node) != 0) {
            caps.numa_node_count = static_cast<std::uint32_t>(highest_node + 1u);
        } else {
            caps.numa_node_count = 1u;
        }
    }

    // Dynamic resolution of RtlGetVersion and VBS/HVCI probe via ntdll.dll.
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (const auto rtl_get_version = load_proc<RtlGetVersionFn>(ntdll, "RtlGetVersion");
        rtl_get_version != nullptr) {
        OSVERSIONINFOW ovi{};
        ovi.dwOSVersionInfoSize = sizeof(ovi);
        if (rtl_get_version(&ovi) == 0) {
            caps.windows_major = static_cast<std::uint32_t>(ovi.dwMajorVersion);
            caps.windows_minor = static_cast<std::uint32_t>(ovi.dwMinorVersion);
            caps.windows_build = static_cast<std::uint32_t>(ovi.dwBuildNumber);
        }
    }

    caps.vbs_state = query_vbs_state(ntdll);

    // Dynamic resolution of VirtualAlloc2 from KernelBase.dll.
    const HMODULE kernel_base = GetModuleHandleW(L"KernelBase.dll");
    caps.virtual_alloc2_available =
        (kernel_base != nullptr) && (GetProcAddress(kernel_base, "VirtualAlloc2") != nullptr);

    return caps;
}

const PlatformCapabilities& platform_capabilities() noexcept {
    static const PlatformCapabilities cached = []() noexcept {
        auto result = query_platform_capabilities();
        return result.has_value() ? result.value() : PlatformCapabilities{};
    }();
    return cached;
}

}  // namespace pz::core
