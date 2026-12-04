// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/memory/coherency_model.hpp"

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
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"
#include "pz/core/scope.hpp"

namespace pz::memory {

namespace {

template <typename FnPtr>
FnPtr resolve_kb_proc(const char* name) noexcept {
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
    HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using CreateFileMapping2Fn = HANDLE(WINAPI*)(
    HANDLE, SECURITY_ATTRIBUTES*, ULONG, ULONG, ULONG, ULONG64, PCWSTR, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(
    HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

struct VehProbeState {
    std::mutex mutex{};
    std::atomic<std::uintptr_t> page_base{0};
    std::atomic<std::uintptr_t> page_end{0};
    std::atomic<bool> trapped{false};
};

VehProbeState& veh_probe_state() noexcept {
    static VehProbeState st{};
    return st;
}

LONG CALLBACK scoped_veh_write_probe_handler(EXCEPTION_POINTERS* info) noexcept {
    if (info == nullptr || info->ExceptionRecord == nullptr) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (info->ExceptionRecord->NumberParameters < 2 ||
        info->ExceptionRecord->ExceptionInformation[0] != 1u) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const auto& st = veh_probe_state();
    const std::uintptr_t base = st.page_base.load(std::memory_order_acquire);
    const std::uintptr_t end = st.page_end.load(std::memory_order_acquire);
    const std::uintptr_t fault_addr =
        static_cast<std::uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);

    // Strictly restrict interception to the exact synthetic probe page (ASan-safe!).
    if (base == 0 || fault_addr < base || fault_addr >= end) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    DWORD old_protect = 0;
    if (VirtualProtect(
            reinterpret_cast<void*>(base),
            static_cast<SIZE_T>(end - base),
            PAGE_READWRITE,
            &old_protect) == 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    veh_probe_state().trapped.store(true, std::memory_order_release);
    return EXCEPTION_CONTINUE_EXECUTION;
}

constexpr bool cpu_access_is_writable(platform::vm::PageAccess access) noexcept {
    return access == platform::vm::PageAccess::ReadWrite ||
           access == platform::vm::PageAccess::ExecuteReadWrite;
}

constexpr bool ranges_overlap_half_open(
    std::uint64_t a_start,
    std::uint64_t a_size,
    std::uint64_t b_start,
    std::uint64_t b_size) noexcept {
    if (a_size == 0 || b_size == 0) {
        return false;
    }
    const std::uint64_t a_end = a_start + a_size;
    const std::uint64_t b_end = b_start + b_size;
    return a_start < b_end && b_start < a_end;
}

bool any_dirty_overlaps(
    const std::vector<DirtyRange>& ranges,
    std::uint64_t offset,
    std::uint64_t size) noexcept {
    for (const auto& r : ranges) {
        if (ranges_overlap_half_open(r.offset, r.size, offset, size)) {
            return true;
        }
    }
    return false;
}

void merge_dirty_range(std::vector<DirtyRange>& ranges, DirtyRange incoming) {
    if (incoming.size == 0) {
        return;
    }
    ranges.push_back(incoming);
    std::sort(ranges.begin(), ranges.end(), [](const DirtyRange& a, const DirtyRange& b) noexcept {
        return a.offset < b.offset;
    });

    std::vector<DirtyRange> merged;
    merged.reserve(ranges.size());
    for (const auto& r : ranges) {
        if (merged.empty()) {
            merged.push_back(r);
            continue;
        }
        auto& prev = merged.back();
        const std::uint64_t prev_end = prev.offset + prev.size;
        const std::uint64_t cur_end = r.offset + r.size;
        if (r.offset <= prev_end) {
            if (cur_end > prev_end) {
                prev.size = cur_end - prev.offset;
            }
        } else {
            merged.push_back(r);
        }
    }
    ranges = std::move(merged);
}

void subtract_dirty_range(std::vector<DirtyRange>& ranges, DirtyRange cleared) noexcept {
    if (cleared.size == 0 || ranges.empty()) {
        return;
    }
    const std::uint64_t c_start = cleared.offset;
    const std::uint64_t c_end = cleared.offset + cleared.size;

    std::vector<DirtyRange> out;
    try {
        out.reserve(ranges.size() + 1);
        for (const auto& r : ranges) {
            const std::uint64_t r_start = r.offset;
            const std::uint64_t r_end = r.offset + r.size;
            if (r_end <= c_start || r_start >= c_end) {
                out.push_back(r);
            } else {
                if (r_start < c_start) {
                    out.push_back(DirtyRange{.offset = r_start, .size = c_start - r_start});
                }
                if (r_end > c_end) {
                    out.push_back(DirtyRange{.offset = c_end, .size = r_end - c_end});
                }
            }
        }
        ranges = std::move(out);
    } catch (const std::bad_alloc&) {
        // Fallback: keep conservative superset of dirty ranges rather than losing dirtiness.
    }
}

void add_or_update_dependency(
    std::vector<FenceDependency>& deps,
    FenceDependency dep) {
    if (!dep.domain.is_valid()) {
        return;
    }
    for (auto& existing : deps) {
        if (existing.domain == dep.domain) {
            existing.required_epoch = std::max(existing.required_epoch, dep.required_epoch);
            return;
        }
    }
    deps.push_back(dep);
}

constexpr std::uint8_t kAllGpuVisibilityMask =
    static_cast<std::uint8_t>(VisibilityDomain::Graphics) |
    static_cast<std::uint8_t>(VisibilityDomain::Compute) |
    static_cast<std::uint8_t>(VisibilityDomain::Copy);

}  // namespace

core::Result<HostWriteTrackingReport> probe_host_write_tracking_capabilities() noexcept {
    HostWriteTrackingReport report{};
    const std::uint64_t page_sz = platform::vm::system_page_size();
    const std::uint64_t alloc_gran = platform::vm::system_allocation_granularity();

    // 1. Probe MEM_WRITE_WATCH on private VirtualAlloc memory.
    {
        void* priv = VirtualAlloc(
            nullptr,
            static_cast<SIZE_T>(page_sz),
            MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH,
            PAGE_READWRITE);
        if (priv != nullptr) {
            auto free_priv = core::make_scope_exit([priv]() noexcept {
                (void)VirtualFree(priv, 0, MEM_RELEASE);
            });

            if (ResetWriteWatch(priv, static_cast<SIZE_T>(page_sz)) == 0) {
                *static_cast<volatile std::uint8_t*>(priv) = 0x5Au;
                void* addrs[4]{};
                ULONG_PTR count = 4;
                DWORD gran = 0;
                if (GetWriteWatch(
                        WRITE_WATCH_FLAG_RESET,
                        priv,
                        static_cast<SIZE_T>(page_sz),
                        addrs,
                        &count,
                        &gran) == 0) {
                    report.private_write_watch_supported = (count >= 1 && addrs[0] == priv);
                }
            }
        }
    }

    // 2. Probe GetWriteWatch + scoped ASan-safe VEH write trap on a MapViewOfFile3 section view.
    const auto va2 = resolve_kb_proc<VirtualAlloc2Fn>("VirtualAlloc2");
    const auto cfm2 = resolve_kb_proc<CreateFileMapping2Fn>("CreateFileMapping2");
    const auto mv3 = resolve_kb_proc<MapViewOfFile3Fn>("MapViewOfFile3");
    const auto uv2 = resolve_kb_proc<UnmapViewOfFile2Fn>("UnmapViewOfFile2");
    if (va2 == nullptr || cfm2 == nullptr || mv3 == nullptr || uv2 == nullptr) {
        return report;
    }

    PVOID placeholder = va2(
        nullptr,
        nullptr,
        static_cast<SIZE_T>(alloc_gran),
        MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
        PAGE_NOACCESS,
        nullptr,
        0);
    if (placeholder == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "probe VirtualAlloc2 placeholder failed",
            static_cast<std::uint32_t>(GetLastError())));
    }
    auto release_ph = core::make_scope_exit([placeholder]() noexcept {
        (void)VirtualFree(placeholder, 0, MEM_RELEASE);
    });

    HANDLE section = cfm2(
        INVALID_HANDLE_VALUE,
        nullptr,
        FILE_MAP_READ | FILE_MAP_WRITE,
        PAGE_READWRITE,
        SEC_COMMIT,
        static_cast<ULONG64>(alloc_gran),
        nullptr,
        nullptr,
        0);
    if (section == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "probe CreateFileMapping2 failed",
            static_cast<std::uint32_t>(GetLastError())));
    }
    auto close_sec = core::make_scope_exit([section]() noexcept { (void)CloseHandle(section); });

    PVOID view = mv3(
        section,
        GetCurrentProcess(),
        placeholder,
        0,
        static_cast<SIZE_T>(alloc_gran),
        MEM_REPLACE_PLACEHOLDER,
        PAGE_READWRITE,
        nullptr,
        0);
    if (view == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "probe MapViewOfFile3 failed",
            static_cast<std::uint32_t>(GetLastError())));
    }
    auto unmap_view = core::make_scope_exit([uv2, view]() noexcept {
        (void)uv2(GetCurrentProcess(), view, MEM_PRESERVE_PLACEHOLDER);
    });

    // Test GetWriteWatch on mapped section view (expected to fail with ERROR_INVALID_PARAMETER).
    {
        void* addrs[4]{};
        ULONG_PTR count = 4;
        DWORD gran = 0;
        const UINT ww_res =
            GetWriteWatch(0, view, static_cast<SIZE_T>(alloc_gran), addrs, &count, &gran);
        if (ww_res == 0) {
            report.section_view_write_watch_supported = true;
            report.section_write_watch_os_error = 0;
        } else {
            report.section_view_write_watch_supported = false;
            report.section_write_watch_os_error = static_cast<std::uint32_t>(GetLastError());
        }
    }

    // Test scoped one-shot VEH + PAGE_READONLY write trap on the first 4 KiB page of the section view.
    {
        auto& st = veh_probe_state();
        std::scoped_lock lock(st.mutex);

        DWORD old_prot = 0;
        if (VirtualProtect(view, static_cast<SIZE_T>(page_sz), PAGE_READONLY, &old_prot) != 0) {
            const auto probe_base = reinterpret_cast<std::uintptr_t>(view);
            st.trapped.store(false, std::memory_order_relaxed);
            st.page_end.store(probe_base + static_cast<std::uintptr_t>(page_sz), std::memory_order_relaxed);
            st.page_base.store(probe_base, std::memory_order_release);

            PVOID veh = AddVectoredExceptionHandler(1, &scoped_veh_write_probe_handler);
            auto remove_veh = core::make_scope_exit([veh, &st]() noexcept {
                st.page_base.store(0, std::memory_order_release);
                st.page_end.store(0, std::memory_order_release);
                if (veh != nullptr) {
                    (void)RemoveVectoredExceptionHandler(veh);
                }
            });

            if (veh != nullptr) {
                auto* byte_ptr = static_cast<volatile std::uint8_t*>(view);
                *byte_ptr = 0xA5u;
                report.veh_section_write_trap_verified =
                    st.trapped.load(std::memory_order_acquire) && (*byte_ptr == 0xA5u);
            }
        }
    }

    return report;
}

CoherencyTracker::CoherencyTracker(RetirementManager& retirement) : retirement_(retirement) {}

core::Status CoherencyTracker::register_resource(
    PhysicalAllocationId backing_id,
    core::ByteSize size,
    platform::vm::PageAccess cpu_permissions,
    bool gpu_writable) {
    if (!backing_id.is_valid() || size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "backing_id must be valid and size must be non-zero"));
    }

    auto& shard = shard_for(backing_id);
    std::scoped_lock lock(shard.mutex);
    if (shard.resources.contains(backing_id.value())) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "resource already registered in CoherencyTracker"));
    }

    CoherencyResourceState state{};
    state.backing_id = backing_id;
    state.total_size = size;
    state.cpu_version = 1;
    state.gpu_version = 0;
    state.cpu_permissions = cpu_permissions;
    state.gpu_writable = gpu_writable;
    state.ownership = ResourceOwnership::CpuExclusive;
    state.visibility_mask = static_cast<std::uint8_t>(VisibilityDomain::Cpu);

    shard.resources.emplace(backing_id.value(), std::move(state));
    return core::Status{};
}

core::Status CoherencyTracker::unregister_resource(PhysicalAllocationId backing_id) noexcept {
    if (!backing_id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid backing_id"));
    }

    auto& shard = shard_for(backing_id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.resources.find(backing_id.value());
    if (it == shard.resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "resource not registered in CoherencyTracker"));
    }
    if (!it->second.pending_transfers.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "cannot unregister resource with pending transfers"));
    }
    shard.resources.erase(it);
    return core::Status{};
}

core::Status CoherencyTracker::transition_ownership(
    PhysicalAllocationId backing_id,
    ResourceOwnership new_ownership,
    platform::vm::PageAccess new_cpu_permissions,
    bool new_gpu_writable) noexcept {
    if (!backing_id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid backing_id"));
    }

    auto& shard = shard_for(backing_id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.resources.find(backing_id.value());
    if (it == shard.resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "resource not registered in CoherencyTracker"));
    }

    auto& st = it->second;
    if (new_ownership == ResourceOwnership::GpuExclusive &&
        cpu_access_is_writable(new_cpu_permissions)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "GpuExclusive ownership cannot retain writable CPU permissions"));
    }
    if (new_ownership == ResourceOwnership::Unowned && !st.pending_transfers.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "cannot transition to Unowned with pending transfers"));
    }

    st.ownership = new_ownership;
    st.cpu_permissions = new_cpu_permissions;
    st.gpu_writable = new_gpu_writable;

    if (new_ownership == ResourceOwnership::CpuExclusive) {
        st.visibility_mask |= static_cast<std::uint8_t>(VisibilityDomain::Cpu);
    } else if (new_ownership == ResourceOwnership::GpuExclusive &&
               new_cpu_permissions == platform::vm::PageAccess::NoAccess) {
        st.visibility_mask &= static_cast<std::uint8_t>(~static_cast<std::uint8_t>(VisibilityDomain::Cpu));
    } else if (new_ownership == ResourceOwnership::Unowned) {
        st.visibility_mask = static_cast<std::uint8_t>(VisibilityDomain::None);
    }

    return core::Status{};
}

core::Status CoherencyTracker::record_cpu_write(
    PhysicalAllocationId backing_id,
    core::ByteSize offset,
    core::ByteSize size) {
    if (!backing_id.is_valid() || size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid backing_id or zero write size"));
    }

    auto& shard = shard_for(backing_id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.resources.find(backing_id.value());
    if (it == shard.resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "resource not registered"));
    }

    auto& st = it->second;
    if (const auto sub = core::validate_subrange(
            st.total_size.value(), offset.value(), size.value());
        !sub.has_value()) {
        return sub;
    }
    if (st.ownership == ResourceOwnership::Unowned ||
        st.ownership == ResourceOwnership::GpuExclusive) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "CPU write disallowed under current ownership"));
    }
    if (!cpu_access_is_writable(st.cpu_permissions)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied, "CPU permissions do not allow writes"));
    }

    for (const auto& t : st.pending_transfers) {
        if (t.direction == TransferDirection::GpuToCpu &&
            ranges_overlap_half_open(t.offset, t.size, offset.value(), size.value())) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "CPU write conflicts with in-flight GPU-to-CPU readback"));
        }
    }

    ++st.cpu_version;
    merge_dirty_range(st.cpu_dirty_ranges, DirtyRange{.offset = offset.value(), .size = size.value()});
    subtract_dirty_range(
        st.gpu_dirty_ranges, DirtyRange{.offset = offset.value(), .size = size.value()});
    st.visibility_mask = static_cast<std::uint8_t>(VisibilityDomain::Cpu);
    return core::Status{};
}

core::Result<std::uint64_t> CoherencyTracker::schedule_cpu_to_gpu_upload(
    PhysicalAllocationId backing_id,
    core::ByteSize offset,
    core::ByteSize size,
    FenceDependency completion_fence) {
    if (!backing_id.is_valid() || size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid backing_id or zero upload size"));
    }

    auto& shard = shard_for(backing_id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.resources.find(backing_id.value());
    if (it == shard.resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "resource not registered"));
    }

    auto& st = it->second;
    if (const auto sub = core::validate_subrange(
            st.total_size.value(), offset.value(), size.value());
        !sub.has_value()) {
        return std::unexpected(sub.error());
    }
    if (st.ownership == ResourceOwnership::Unowned) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "cannot schedule upload on Unowned resource"));
    }

    const std::uint64_t tid = next_transfer_id_.fetch_add(1, std::memory_order_relaxed);
    st.pending_transfers.push_back(PendingTransfer{
        .transfer_id = tid,
        .direction = TransferDirection::CpuToGpu,
        .offset = offset.value(),
        .size = size.value(),
        .source_version = st.cpu_version,
        .completion_fence = completion_fence,
    });
    add_or_update_dependency(st.active_dependencies, completion_fence);
    return tid;
}

core::Result<std::uint64_t> CoherencyTracker::schedule_gpu_to_cpu_readback(
    PhysicalAllocationId backing_id,
    core::ByteSize offset,
    core::ByteSize size,
    FenceDependency completion_fence) {
    if (!backing_id.is_valid() || size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid backing_id or zero readback size"));
    }

    auto& shard = shard_for(backing_id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.resources.find(backing_id.value());
    if (it == shard.resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "resource not registered"));
    }

    auto& st = it->second;
    if (const auto sub = core::validate_subrange(
            st.total_size.value(), offset.value(), size.value());
        !sub.has_value()) {
        return std::unexpected(sub.error());
    }
    if (st.ownership == ResourceOwnership::Unowned) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "cannot schedule readback on Unowned resource"));
    }

    const std::uint64_t tid = next_transfer_id_.fetch_add(1, std::memory_order_relaxed);
    st.pending_transfers.push_back(PendingTransfer{
        .transfer_id = tid,
        .direction = TransferDirection::GpuToCpu,
        .offset = offset.value(),
        .size = size.value(),
        .source_version = st.gpu_version,
        .completion_fence = completion_fence,
    });
    add_or_update_dependency(st.active_dependencies, completion_fence);
    return tid;
}

core::Status CoherencyTracker::complete_transfer(
    PhysicalAllocationId backing_id,
    std::uint64_t transfer_id,
    VisibilityDomain target_visibility) noexcept {
    if (!backing_id.is_valid() || transfer_id == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid backing_id or transfer_id"));
    }

    auto& shard = shard_for(backing_id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.resources.find(backing_id.value());
    if (it == shard.resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "resource not registered"));
    }

    auto& st = it->second;
    for (std::size_t i = 0; i < st.pending_transfers.size(); ++i) {
        if (st.pending_transfers[i].transfer_id == transfer_id) {
            const PendingTransfer t = st.pending_transfers[i];
            st.pending_transfers.erase(
                st.pending_transfers.begin() + static_cast<std::ptrdiff_t>(i));

            if (t.direction == TransferDirection::CpuToGpu) {
                // Only clear CPU dirtiness if no newer CPU write superseded this upload!
                if (st.cpu_version == t.source_version) {
                    subtract_dirty_range(
                        st.cpu_dirty_ranges, DirtyRange{.offset = t.offset, .size = t.size});
                }
                st.gpu_version = std::max(st.gpu_version, t.source_version);
                st.visibility_mask |= static_cast<std::uint8_t>(target_visibility);
            } else {
                if (st.gpu_version == t.source_version) {
                    subtract_dirty_range(
                        st.gpu_dirty_ranges, DirtyRange{.offset = t.offset, .size = t.size});
                }
                st.cpu_version = std::max(st.cpu_version, t.source_version);
                st.visibility_mask |= static_cast<std::uint8_t>(VisibilityDomain::Cpu);
            }
            return core::Status{};
        }
    }

    return std::unexpected(
        core::Error::make(core::ErrorCategory::InvalidArgument, "unknown transfer_id"));
}

core::Status CoherencyTracker::validate_gpu_read(
    PhysicalAllocationId backing_id,
    core::ByteSize offset,
    core::ByteSize size,
    VisibilityDomain queue_domain) const noexcept {
    if (!backing_id.is_valid() || size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid backing_id or zero read size"));
    }

    const auto& shard = shard_for(backing_id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.resources.find(backing_id.value());
    if (it == shard.resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "resource not registered"));
    }

    const auto& st = it->second;
    if (const auto sub = core::validate_subrange(
            st.total_size.value(), offset.value(), size.value());
        !sub.has_value()) {
        return sub;
    }
    if (st.ownership == ResourceOwnership::Unowned) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "cannot GPU-read Unowned resource"));
    }
    if (any_dirty_overlaps(st.cpu_dirty_ranges, offset.value(), size.value())) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "GPU read hazards against un-uploaded CPU dirty range"));
    }
    for (const auto& t : st.pending_transfers) {
        if (t.direction == TransferDirection::CpuToGpu &&
            ranges_overlap_half_open(t.offset, t.size, offset.value(), size.value())) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "GPU read hazards against in-flight CPU-to-GPU upload"));
        }
    }
    const auto dom_bit = static_cast<std::uint8_t>(queue_domain);
    if (dom_bit == 0 || (st.visibility_mask & dom_bit) == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "resource is not visible in the requested GPU queue domain"));
    }

    return core::Status{};
}

core::Status CoherencyTracker::record_gpu_write(
    PhysicalAllocationId backing_id,
    core::ByteSize offset,
    core::ByteSize size,
    VisibilityDomain queue_domain,
    FenceDependency write_fence) {
    if (!backing_id.is_valid() || size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid backing_id or zero write size"));
    }

    auto& shard = shard_for(backing_id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.resources.find(backing_id.value());
    if (it == shard.resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "resource not registered"));
    }

    auto& st = it->second;
    if (const auto sub = core::validate_subrange(
            st.total_size.value(), offset.value(), size.value());
        !sub.has_value()) {
        return sub;
    }
    if (st.ownership == ResourceOwnership::Unowned ||
        st.ownership == ResourceOwnership::CpuExclusive) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "GPU write disallowed under current ownership"));
    }
    if (!st.gpu_writable) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied, "resource is not GPU-writable"));
    }

    ++st.gpu_version;
    merge_dirty_range(st.gpu_dirty_ranges, DirtyRange{.offset = offset.value(), .size = size.value()});
    subtract_dirty_range(
        st.cpu_dirty_ranges, DirtyRange{.offset = offset.value(), .size = size.value()});
    st.visibility_mask = static_cast<std::uint8_t>(
        (st.visibility_mask & kAllGpuVisibilityMask) | static_cast<std::uint8_t>(queue_domain));
    add_or_update_dependency(st.active_dependencies, write_fence);
    return core::Status{};
}

core::Status CoherencyTracker::validate_cpu_read(
    PhysicalAllocationId backing_id,
    core::ByteSize offset,
    core::ByteSize size) const noexcept {
    if (!backing_id.is_valid() || size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid backing_id or zero read size"));
    }

    const auto& shard = shard_for(backing_id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.resources.find(backing_id.value());
    if (it == shard.resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "resource not registered"));
    }

    const auto& st = it->second;
    if (const auto sub = core::validate_subrange(
            st.total_size.value(), offset.value(), size.value());
        !sub.has_value()) {
        return sub;
    }
    if (st.ownership == ResourceOwnership::Unowned ||
        st.ownership == ResourceOwnership::GpuExclusive) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "CPU read disallowed under current ownership"));
    }
    if (st.cpu_permissions == platform::vm::PageAccess::NoAccess) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied, "CPU permissions are NoAccess"));
    }
    if (any_dirty_overlaps(st.gpu_dirty_ranges, offset.value(), size.value())) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "CPU read hazards against un-readback GPU dirty range"));
    }
    for (const auto& t : st.pending_transfers) {
        if (t.direction == TransferDirection::GpuToCpu &&
            ranges_overlap_half_open(t.offset, t.size, offset.value(), size.value())) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "CPU read hazards against in-flight GPU-to-CPU readback"));
        }
    }
    if ((st.visibility_mask & static_cast<std::uint8_t>(VisibilityDomain::Cpu)) == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "resource is not visible in CPU domain"));
    }

    return core::Status{};
}

core::Result<RetireHandle> CoherencyTracker::retire_resource(
    PhysicalAllocationId backing_id,
    std::span<const FenceDependency> extra_dependencies,
    std::move_only_function<void()> reclaim_fn) {
    if (!backing_id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid backing_id"));
    }

    std::vector<FenceDependency> merged_deps;
    ResourceOwnership prev_ownership = ResourceOwnership::Unowned;
    {
        auto& shard = shard_for(backing_id);
        std::scoped_lock lock(shard.mutex);
        const auto it = shard.resources.find(backing_id.value());
        if (it == shard.resources.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "resource not registered"));
        }

        auto& st = it->second;
        merged_deps = st.active_dependencies;
        for (const auto& dep : extra_dependencies) {
            add_or_update_dependency(merged_deps, dep);
        }
        prev_ownership = st.ownership;
        st.ownership = ResourceOwnership::Unowned;
    }

    // Call RetirementManager outside Level 1 lock.
    auto res = retirement_.retire(backing_id.value(), merged_deps, std::move(reclaim_fn));
    if (!res.has_value()) {
        auto& shard = shard_for(backing_id);
        std::scoped_lock lock(shard.mutex);
        if (const auto it = shard.resources.find(backing_id.value()); it != shard.resources.end()) {
            it->second.ownership = prev_ownership;
        }
        return std::unexpected(res.error());
    }
    return res;
}

core::Result<CoherencyResourceState> CoherencyTracker::snapshot(
    PhysicalAllocationId backing_id) const {
    if (!backing_id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid backing_id"));
    }
    const auto& shard = shard_for(backing_id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.resources.find(backing_id.value());
    if (it == shard.resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "resource not registered"));
    }
    return it->second;
}

LockContentionSnapshot CoherencyTracker::contention_stats() const noexcept {
    LockContentionSnapshot total{};
    for (const auto& shard : shards_) {
        total += shard.mutex.snapshot();
    }
    return total;
}

}  // namespace pz::memory
