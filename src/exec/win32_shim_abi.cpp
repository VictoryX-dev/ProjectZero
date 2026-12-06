// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/exec/win32_shim_abi.hpp"
#include "pz/exec/win32_shim_internal.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"
#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/time.hpp"
#include "pz/exec/execution_context.hpp"
#include "pz/kernel/filesystem.hpp"
#include "pz/kernel/kernel_runtime.hpp"
#include "pz/kernel/sync_primitives.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/platform/virtual_memory.hpp"
#include "pz/services/input_service.hpp"
#include "pz/services/save_container.hpp"
#include "pz/services/system_services.hpp"

namespace pz::exec {

namespace {

constexpr std::uintptr_t kSyntheticProcessHeapHandle = 0x505A'4850ULL;
constexpr std::uintptr_t kSyntheticStdOutHandle = 0x505A'5354'444FULL;
constexpr std::uint64_t kAllocGranularity = 65536ULL;
constexpr std::uint64_t kHeapSlabBytes = 1024ULL * 1024ULL;  // 1 MiB guest-budgeted heap slabs
constexpr std::uint64_t kHeapAlignment = 64ULL;
constexpr std::uint64_t kShimHandleBase = 0x505A'0000'0000'0100ULL;

// Win32 XINPUT ABI structures (matching <Xinput.h> byte-for-byte without requiring Xinput.lib).
#pragma pack(push, 1)
struct PzXInputGamepad {
    std::uint16_t wButtons{0};
    std::uint8_t bLeftTrigger{0};
    std::uint8_t bRightTrigger{0};
    std::int16_t sThumbLX{0};
    std::int16_t sThumbLY{0};
    std::int16_t sThumbRX{0};
    std::int16_t sThumbRY{0};
};
struct PzXInputState {
    std::uint32_t dwPacketNumber{0};
    PzXInputGamepad Gamepad{};
};
struct PzXInputVibration {
    std::uint16_t wLeftMotorSpeed{0};
    std::uint16_t wRightMotorSpeed{0};
};
#pragma pack(pop)
static_assert(sizeof(PzXInputState) == 16u);
static_assert(sizeof(PzXInputVibration) == 4u);

thread_local Win32ShimContext* t_active_shim_ctx = nullptr;
// Set only by shim_internal::set_thread_active_context() for contexts created with
// mirror_last_error_to_host (M11-A guest processes); M9/M10 threads never mirror.
thread_local bool t_mirror_last_error = false;

// Guest-visible last error. Assignments behave exactly like the former plain DWORD unless the
// thread mirrors into the host thread's last error (see Win32ShimDeps::mirror_last_error_to_host).
struct GuestLastErrorCell {
    DWORD value{0};

    GuestLastErrorCell& operator=(DWORD code) noexcept {
        value = code;
        if (t_mirror_last_error) {
            ::SetLastError(code);
        }
        return *this;
    }
    operator DWORD() const noexcept { return value; }
};
thread_local GuestLastErrorCell t_guest_last_error{};
std::atomic<Win32ShimContext*> g_default_shim_ctx{nullptr};

[[nodiscard]] Win32ShimContext* active_context() noexcept {
    if (t_active_shim_ctx != nullptr) {
        return t_active_shim_ctx;
    }
    return g_default_shim_ctx.load(std::memory_order_acquire);
}

[[nodiscard]] std::string wide_to_utf8(LPCWSTR ws) {
    if (ws == nullptr || ws[0] == L'\0') {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed - 1), '\0');
    (void)WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

[[nodiscard]] bool iequals_prefix(std::string_view text, std::string_view prefix) noexcept {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        const char a = static_cast<char>(std::tolower(static_cast<unsigned char>(text[i])));
        const char b = static_cast<char>(std::tolower(static_cast<unsigned char>(prefix[i])));
        if (a != b) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string normalize_slashes(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (const char ch : raw) {
        out.push_back((ch == '\\') ? '/' : ch);
    }
    return out;
}

[[nodiscard]] bool path_has_escape_syntax(std::string_view norm) noexcept {
    if (norm.empty()) {
        return true;
    }
    if (norm.front() == '/' || norm.find(':') != std::string_view::npos ||
        norm.find("..") != std::string_view::npos) {
        return true;
    }
    return false;
}

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct Win32ShimContext::Impl {
    struct FreeRange {
        std::uint64_t offset{0};
        std::uint64_t size{0};
    };

    struct HeapSlab {
        memory::VaHandle va{};
        memory::PhysicalAllocationId backing{};
        std::uintptr_t base_addr{0};
        std::uint64_t size_bytes{0};
        std::vector<FreeRange> free_ranges{};
    };

    struct HeapBlockRecord {
        bool dedicated{false};
        std::size_t slab_index{0};
        std::uint64_t offset{0};
        std::uint64_t aligned_size{0};
        std::uint64_t requested_size{0};
        memory::VaHandle dedicated_va{};
        memory::PhysicalAllocationId dedicated_backing{};
    };

    struct VirtualBlockRecord {
        memory::VaHandle va{};
        memory::PhysicalAllocationId backing{};
        std::uint64_t size_bytes{0};
    };

    enum class ShimHandleKind : std::uint8_t {
        Event = 0,
        AssetFile = 1,
        SaveFile = 2,
        HostBridgeEvent = 3,
    };

    struct ShimHandleRecord {
        ShimHandleKind kind{ShimHandleKind::Event};
        kernel::GuestHandle kernel_handle{};
        HANDLE host_event_handle{nullptr};
        kernel::KernelObjectRef<kernel::SandboxedFile> asset_file{};
        std::string save_container{};
        std::string save_key{};
        std::vector<std::byte> save_buffer{};
        std::uint64_t file_cursor{0};
        bool writable{false};
        bool dirty{false};
    };

    Win32ShimDeps deps{};

    // Lock Level 1.80 (ADR-045): strictly below 1.50 ModuleLoader, above 2.00 GuestVaManager /
    // 3.00 PhysicalMemoryManager / 5.60 Services / 5.80 CompatibilityDiagnostics.
    mutable memory::ContentionMutex mutex{};

    std::vector<HeapSlab> heap_slabs{};
    std::unordered_map<std::uintptr_t, HeapBlockRecord> heap_blocks{};
    std::unordered_map<std::uintptr_t, VirtualBlockRecord> virtual_blocks{};
    std::unordered_map<std::uint64_t, ShimHandleRecord> handles{};
    std::uint64_t next_shim_handle{kShimHandleBase};

    std::atomic<std::uint64_t> heap_alloc_calls{0};
    std::atomic<std::uint64_t> heap_realloc_calls{0};
    std::atomic<std::uint64_t> heap_free_calls{0};
    std::atomic<std::uint64_t> heap_live_bytes{0};
    std::atomic<std::uint64_t> virtual_alloc_calls{0};
    std::atomic<std::uint64_t> virtual_free_calls{0};
    std::atomic<std::uint64_t> virtual_live_bytes{0};
    std::atomic<std::uint64_t> sync_calls{0};
    std::atomic<std::uint64_t> tls_calls{0};
    std::atomic<std::uint64_t> file_open_calls{0};
    std::atomic<std::uint64_t> file_read_calls{0};
    std::atomic<std::uint64_t> file_write_calls{0};
    std::atomic<std::uint64_t> file_rejected_escapes{0};
    std::atomic<std::uint64_t> xinput_calls{0};
    std::atomic<std::uint64_t> clock_calls{0};
    std::atomic<std::uint64_t> d3d12_com_bridge_calls{0};
    std::atomic<std::uint32_t> last_guest_exit_code{0};

    ~Impl() noexcept {
        shutdown_internal();
    }

    [[nodiscard]] void* alloc_guest_va_region_unlocked(
        std::uint64_t aligned_bytes,
        memory::VaHandle& out_va,
        memory::PhysicalAllocationId& out_backing) noexcept {
        if (deps.va_manager == nullptr || deps.physical_memory == nullptr) {
            return nullptr;
        }
        const auto backing = deps.physical_memory->allocate(memory::PhysicalBackingDesc{
            .size = core::ByteSize{aligned_bytes},
            .max_access = platform::vm::PageAccess::ReadWrite,
            .domain = memory::BackingDomain::HostRamSection,
            .charge_title_budget = true,
            .enforce_wx = false,
        });
        if (!backing.has_value()) {
            return nullptr;
        }
        const auto va = deps.va_manager->reserve(memory::VaReserveParams{
            .size = core::ByteSize{aligned_bytes},
            .fixed_guest_address = core::GuestVirtAddr{0},
            .alignment = kAllocGranularity,
        });
        if (!va.has_value()) {
            (void)deps.physical_memory->release(backing.value());
            return nullptr;
        }
        if (const auto mst = deps.va_manager->map_physical(
                va.value(),
                core::ByteSize{0},
                core::ByteSize{aligned_bytes},
                backing.value(),
                core::ByteSize{0},
                platform::vm::PageAccess::ReadWrite);
            !mst.has_value()) {
            (void)deps.va_manager->release(va.value());
            (void)deps.physical_memory->release(backing.value());
            return nullptr;
        }
        const auto info = deps.va_manager->query_allocation(va.value());
        if (!info.has_value()) {
            (void)deps.va_manager->release(va.value());
            (void)deps.physical_memory->release(backing.value());
            return nullptr;
        }
        if (deps.budget_tracker != nullptr) {
            deps.budget_tracker->record_mapped_bytes(core::ByteSize{aligned_bytes});
        }
        out_va = va.value();
        out_backing = backing.value();
        return info->host_base.as_ptr();
    }

    void release_guest_va_region_unlocked(
        memory::VaHandle va,
        memory::PhysicalAllocationId backing,
        std::uint64_t size_bytes) noexcept {
        if (deps.budget_tracker != nullptr && size_bytes > 0u) {
            deps.budget_tracker->release_mapped_bytes(core::ByteSize{size_bytes});
        }
        if (deps.va_manager != nullptr && va.is_valid()) {
            (void)deps.va_manager->release(va);
        }
        if (deps.physical_memory != nullptr && backing.is_valid()) {
            (void)deps.physical_memory->release(backing);
        }
    }

    void return_slab_range_unlocked(std::size_t slab_idx, std::uint64_t offset, std::uint64_t size) noexcept {
        if (slab_idx >= heap_slabs.size() || size == 0u) {
            return;
        }
        auto& ranges = heap_slabs[slab_idx].free_ranges;
        try {
            auto it = std::lower_bound(
                ranges.begin(),
                ranges.end(),
                offset,
                [](const FreeRange& r, std::uint64_t off) noexcept { return r.offset < off; });
            it = ranges.insert(it, FreeRange{offset, size});
            if (auto next = std::next(it); next != ranges.end()) {
                if (it->offset + it->size == next->offset) {
                    it->size += next->size;
                    ranges.erase(next);
                }
            }
            if (it != ranges.begin()) {
                auto prev = std::prev(it);
                if (prev->offset + prev->size == it->offset) {
                    prev->size += it->size;
                    ranges.erase(it);
                }
            }
        } catch (...) {
        }
    }

    [[nodiscard]] void* heap_alloc_impl(std::size_t size, bool zero_memory) noexcept {
        heap_alloc_calls.fetch_add(1ULL, std::memory_order_relaxed);
        std::unique_lock lock{mutex};
        return heap_alloc_unlocked(size, zero_memory);
    }

    // Caller holds `mutex`.
    [[nodiscard]] void* heap_alloc_unlocked(std::size_t size, bool zero_memory) noexcept {
        const std::uint64_t req = (size == 0u) ? 1ULL : static_cast<std::uint64_t>(size);
        const auto aligned_res = core::align_up(req, kHeapAlignment);
        if (!aligned_res.has_value()) {
            t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
            return nullptr;
        }
        const std::uint64_t aligned = aligned_res.value();

        // Large allocations (> 256 KiB) get a dedicated 64 KiB-aligned guest VA allocation.
        if (aligned > 256ULL * 1024ULL) {
            const auto gran_res = core::align_up(aligned, kAllocGranularity);
            if (!gran_res.has_value()) {
                t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
                return nullptr;
            }
            memory::VaHandle va{};
            memory::PhysicalAllocationId backing{};
            void* ptr = alloc_guest_va_region_unlocked(gran_res.value(), va, backing);
            if (ptr == nullptr) {
                t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
                return nullptr;
            }
            try {
                heap_blocks.emplace(
                    reinterpret_cast<std::uintptr_t>(ptr),
                    HeapBlockRecord{
                        .dedicated = true,
                        .slab_index = 0,
                        .offset = 0,
                        .aligned_size = gran_res.value(),
                        .requested_size = req,
                        .dedicated_va = va,
                        .dedicated_backing = backing,
                    });
            } catch (...) {
                release_guest_va_region_unlocked(va, backing, gran_res.value());
                t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
                return nullptr;
            }
            if (zero_memory) {
                std::memset(ptr, 0, static_cast<std::size_t>(req));
            }
            heap_live_bytes.fetch_add(gran_res.value(), std::memory_order_relaxed);
            return ptr;
        }

        // First-fit search in existing guest-budgeted 1 MiB heap slabs.
        for (std::size_t si = 0; si < heap_slabs.size(); ++si) {
            auto& slab = heap_slabs[si];
            for (auto it = slab.free_ranges.begin(); it != slab.free_ranges.end(); ++it) {
                if (it->size >= aligned) {
                    const std::uint64_t off = it->offset;
                    if (it->size == aligned) {
                        slab.free_ranges.erase(it);
                    } else {
                        it->offset += aligned;
                        it->size -= aligned;
                    }
                    const std::uintptr_t addr = slab.base_addr + static_cast<std::uintptr_t>(off);
                    try {
                        heap_blocks.emplace(
                            addr,
                            HeapBlockRecord{
                                .dedicated = false,
                                .slab_index = si,
                                .offset = off,
                                .aligned_size = aligned,
                                .requested_size = req,
                            });
                    } catch (...) {
                        return_slab_range_unlocked(si, off, aligned);
                        t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
                        return nullptr;
                    }
                    void* const ptr = reinterpret_cast<void*>(addr);
                    if (zero_memory) {
                        std::memset(ptr, 0, static_cast<std::size_t>(req));
                    }
                    heap_live_bytes.fetch_add(aligned, std::memory_order_relaxed);
                    return ptr;
                }
            }
        }

        // Grow by allocating a new guest-budgeted 1 MiB slab.
        memory::VaHandle va{};
        memory::PhysicalAllocationId backing{};
        void* slab_ptr = alloc_guest_va_region_unlocked(kHeapSlabBytes, va, backing);
        if (slab_ptr == nullptr) {
            t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
            return nullptr;
        }
        try {
            const std::size_t new_si = heap_slabs.size();
            HeapSlab slab{};
            slab.va = va;
            slab.backing = backing;
            slab.base_addr = reinterpret_cast<std::uintptr_t>(slab_ptr);
            slab.size_bytes = kHeapSlabBytes;
            if (kHeapSlabBytes > aligned) {
                slab.free_ranges.push_back(FreeRange{aligned, kHeapSlabBytes - aligned});
            }
            heap_slabs.push_back(std::move(slab));
            heap_blocks.emplace(
                reinterpret_cast<std::uintptr_t>(slab_ptr),
                HeapBlockRecord{
                    .dedicated = false,
                    .slab_index = new_si,
                    .offset = 0,
                    .aligned_size = aligned,
                    .requested_size = req,
                });
        } catch (...) {
            release_guest_va_region_unlocked(va, backing, kHeapSlabBytes);
            t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
            return nullptr;
        }
        if (zero_memory) {
            std::memset(slab_ptr, 0, static_cast<std::size_t>(req));
        }
        heap_live_bytes.fetch_add(aligned, std::memory_order_relaxed);
        return slab_ptr;
    }

    [[nodiscard]] bool heap_free_impl(void* ptr) noexcept {
        if (ptr == nullptr) {
            return true;
        }
        heap_free_calls.fetch_add(1ULL, std::memory_order_relaxed);
        std::unique_lock lock{mutex};
        return heap_free_unlocked(ptr);
    }

    // Caller holds `mutex`.
    [[nodiscard]] bool heap_free_unlocked(void* ptr) noexcept {
        const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
        const auto it = heap_blocks.find(addr);
        if (it == heap_blocks.end()) {
            t_guest_last_error = ERROR_INVALID_PARAMETER;
            return false;
        }
        const HeapBlockRecord rec = it->second;
        heap_blocks.erase(it);
        if (rec.dedicated) {
            release_guest_va_region_unlocked(rec.dedicated_va, rec.dedicated_backing, rec.aligned_size);
        } else {
            return_slab_range_unlocked(rec.slab_index, rec.offset, rec.aligned_size);
        }
        const std::uint64_t prev = heap_live_bytes.load(std::memory_order_relaxed);
        heap_live_bytes.store((prev >= rec.aligned_size) ? (prev - rec.aligned_size) : 0ULL,
                              std::memory_order_relaxed);
        return true;
    }

    [[nodiscard]] void* heap_realloc_impl(void* ptr, std::size_t new_size, bool zero_memory) noexcept {
        heap_realloc_calls.fetch_add(1ULL, std::memory_order_relaxed);
        if (ptr == nullptr) {
            return heap_alloc_impl(new_size, zero_memory);
        }
        // The lookup, the new allocation, the copy and the release of the old block happen under
        // one hold of `mutex` (F16): a concurrent free of `ptr` can no longer release the block
        // between the lookup and the copy (it now either precedes the realloc, which then fails
        // cleanly, or follows it and finds no block).
        std::unique_lock lock{mutex};
        const auto it = heap_blocks.find(reinterpret_cast<std::uintptr_t>(ptr));
        if (it == heap_blocks.end()) {
            t_guest_last_error = ERROR_INVALID_PARAMETER;
            return nullptr;
        }
        const std::uint64_t old_req = it->second.requested_size;
        heap_alloc_calls.fetch_add(1ULL, std::memory_order_relaxed);
        void* next = heap_alloc_unlocked(new_size, zero_memory);
        if (next == nullptr) {
            return nullptr;
        }
        const std::size_t copy_n = static_cast<std::size_t>((std::min<std::uint64_t>)(old_req, new_size));
        if (copy_n > 0u) {
            std::memcpy(next, ptr, copy_n);
        }
        heap_free_calls.fetch_add(1ULL, std::memory_order_relaxed);
        (void)heap_free_unlocked(ptr);
        return next;
    }

    [[nodiscard]] void* virtual_alloc_impl(std::size_t size) noexcept {
        virtual_alloc_calls.fetch_add(1ULL, std::memory_order_relaxed);
        const std::uint64_t req = (size == 0u) ? kAllocGranularity : static_cast<std::uint64_t>(size);
        const auto aligned = core::align_up(req, kAllocGranularity);
        if (!aligned.has_value()) {
            t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
            return nullptr;
        }

        std::unique_lock lock{mutex};
        memory::VaHandle va{};
        memory::PhysicalAllocationId backing{};
        void* ptr = alloc_guest_va_region_unlocked(aligned.value(), va, backing);
        if (ptr == nullptr) {
            t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
            return nullptr;
        }
        try {
            virtual_blocks.emplace(
                reinterpret_cast<std::uintptr_t>(ptr),
                VirtualBlockRecord{
                    .va = va,
                    .backing = backing,
                    .size_bytes = aligned.value(),
                });
        } catch (...) {
            release_guest_va_region_unlocked(va, backing, aligned.value());
            t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
            return nullptr;
        }
        std::memset(ptr, 0, static_cast<std::size_t>(aligned.value()));
        virtual_live_bytes.fetch_add(aligned.value(), std::memory_order_relaxed);
        return ptr;
    }

    [[nodiscard]] bool virtual_free_impl(void* ptr) noexcept {
        if (ptr == nullptr) {
            t_guest_last_error = ERROR_INVALID_PARAMETER;
            return false;
        }
        virtual_free_calls.fetch_add(1ULL, std::memory_order_relaxed);
        std::unique_lock lock{mutex};
        const auto it = virtual_blocks.find(reinterpret_cast<std::uintptr_t>(ptr));
        if (it == virtual_blocks.end()) {
            t_guest_last_error = ERROR_INVALID_PARAMETER;
            return false;
        }
        const VirtualBlockRecord rec = it->second;
        virtual_blocks.erase(it);
        release_guest_va_region_unlocked(rec.va, rec.backing, rec.size_bytes);
        const std::uint64_t prev = virtual_live_bytes.load(std::memory_order_relaxed);
        virtual_live_bytes.store((prev >= rec.size_bytes) ? (prev - rec.size_bytes) : 0ULL,
                                 std::memory_order_relaxed);
        return true;
    }

    void shutdown_internal() noexcept {
        std::unordered_map<std::uint64_t, ShimHandleRecord> leftover_handles{};
        {
            std::unique_lock lock{mutex};
            leftover_handles = std::move(handles);
            handles.clear();

            for (auto& [addr, rec] : heap_blocks) {
                (void)addr;
                if (rec.dedicated) {
                    release_guest_va_region_unlocked(
                        rec.dedicated_va, rec.dedicated_backing, rec.aligned_size);
                }
            }
            heap_blocks.clear();

            for (auto& slab : heap_slabs) {
                release_guest_va_region_unlocked(slab.va, slab.backing, slab.size_bytes);
            }
            heap_slabs.clear();

            for (auto& [addr, rec] : virtual_blocks) {
                (void)addr;
                release_guest_va_region_unlocked(rec.va, rec.backing, rec.size_bytes);
            }
            virtual_blocks.clear();

            heap_live_bytes.store(0ULL, std::memory_order_relaxed);
            virtual_live_bytes.store(0ULL, std::memory_order_relaxed);
        }

        // Flush any dirty save files and close kernel/bridge event handles strictly outside mutex.
        for (auto& [hid, rec] : leftover_handles) {
            (void)hid;
            if (rec.kind == ShimHandleKind::Event && deps.kernel_runtime != nullptr &&
                rec.kernel_handle.is_valid()) {
                (void)deps.kernel_runtime->handles().close(rec.kernel_handle);
            } else if (rec.kind == ShimHandleKind::HostBridgeEvent &&
                       rec.host_event_handle != nullptr) {
                (void)CloseHandle(rec.host_event_handle);
            } else if (rec.kind == ShimHandleKind::SaveFile && rec.dirty &&
                       deps.save_service != nullptr) {
                (void)deps.save_service->write_blob(
                    rec.save_container, rec.save_key, rec.save_buffer);
            }
        }
    }
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace {

// --- Guest-Callable Win32 / UCRT / XInput Shim Thunks (Win64 ABI) ---

HANDLE WINAPI shim_GetProcessHeap() noexcept {
    return reinterpret_cast<HANDLE>(kSyntheticProcessHeapHandle);
}

LPVOID WINAPI shim_HeapAlloc(HANDLE hHeap, DWORD dwFlags, SIZE_T dwBytes) noexcept {
    (void)hHeap;
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return nullptr;
    }
    return ctx->impl_raw()->heap_alloc_impl(dwBytes, (dwFlags & HEAP_ZERO_MEMORY) != 0u);
}

LPVOID WINAPI shim_HeapReAlloc(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem, SIZE_T dwBytes) noexcept {
    (void)hHeap;
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return nullptr;
    }
    return ctx->impl_raw()->heap_realloc_impl(lpMem, dwBytes, (dwFlags & HEAP_ZERO_MEMORY) != 0u);
}

BOOL WINAPI shim_HeapFree(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem) noexcept {
    (void)hHeap;
    (void)dwFlags;
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    return ctx->impl_raw()->heap_free_impl(lpMem) ? TRUE : FALSE;
}

LPVOID WINAPI shim_VirtualAlloc(LPVOID lpAddress, SIZE_T dwSize, DWORD flAllocationType, DWORD flProtect) noexcept {
    (void)lpAddress;
    (void)flAllocationType;
    if ((flProtect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0u) {
        // Strict W^X (ADR-014): guest VirtualAlloc may not allocate executable pages.
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedPeFeature,
            core::ErrorCategory::PermissionDenied,
            "pz_exec::Win32ShimContext",
            "guest VirtualAlloc requested executable page protection (forbidden under ADR-014 W^X)",
            flProtect);
        t_guest_last_error = ERROR_ACCESS_DENIED;
        return nullptr;
    }
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr) {
        t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
        return nullptr;
    }
    return ctx->impl_raw()->virtual_alloc_impl(dwSize);
}

BOOL WINAPI shim_VirtualFree(LPVOID lpAddress, SIZE_T dwSize, DWORD dwFreeType) noexcept {
    (void)dwSize;
    (void)dwFreeType;
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr) {
        t_guest_last_error = ERROR_INVALID_PARAMETER;
        return FALSE;
    }
    return ctx->impl_raw()->virtual_free_impl(lpAddress) ? TRUE : FALSE;
}

void* __cdecl shim_malloc(std::size_t sz) noexcept {
    Win32ShimContext* ctx = active_context();
    return (ctx != nullptr) ? ctx->impl_raw()->heap_alloc_impl(sz, false) : nullptr;
}

void* __cdecl shim_calloc(std::size_t count, std::size_t sz) noexcept {
    const auto total = core::checked_mul<std::uint64_t>(count, sz);
    if (!total.has_value()) {
        return nullptr;
    }
    Win32ShimContext* ctx = active_context();
    return (ctx != nullptr)
               ? ctx->impl_raw()->heap_alloc_impl(static_cast<std::size_t>(total.value()), true)
               : nullptr;
}

void* __cdecl shim_realloc(void* p, std::size_t sz) noexcept {
    Win32ShimContext* ctx = active_context();
    return (ctx != nullptr) ? ctx->impl_raw()->heap_realloc_impl(p, sz, false) : nullptr;
}

void __cdecl shim_free(void* p) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        (void)ctx->impl_raw()->heap_free_impl(p);
    }
}

HANDLE WINAPI shim_CreateEventW(
    LPSECURITY_ATTRIBUTES lpEventAttributes,
    BOOL bManualReset,
    BOOL bInitialState,
    LPCWSTR lpName) noexcept {
    (void)lpEventAttributes;
    (void)lpName;
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr) {
        t_guest_last_error = ERROR_NOT_SUPPORTED;
        return nullptr;
    }
    ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    if (ctx->impl_raw()->deps.enable_host_d3d12_com_bridge || ctx->impl_raw()->deps.host_event_handles) {
        // ADR-052: create a real unnamed OS Event handle so Windows ID3D12Fence::SetEventOnCompletion
        // accepts it natively, while tracking ownership strictly in `handles`.
        HANDLE real_ev = CreateEventW(nullptr, bManualReset, bInitialState, nullptr);
        if (real_ev == nullptr) {
            t_guest_last_error = GetLastError();
            return nullptr;
        }
        try {
            std::unique_lock lock{ctx->impl_raw()->mutex};
            ctx->impl_raw()->handles.emplace(
                reinterpret_cast<std::uintptr_t>(real_ev),
                Win32ShimContext::Impl::ShimHandleRecord{
                    .kind = Win32ShimContext::Impl::ShimHandleKind::HostBridgeEvent,
                    .host_event_handle = real_ev,
                });
            return real_ev;
        } catch (...) {
            (void)CloseHandle(real_ev);
            t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
            return nullptr;
        }
    }
    if (ctx->impl_raw()->deps.kernel_runtime == nullptr) {
        t_guest_last_error = ERROR_NOT_SUPPORTED;
        return nullptr;
    }
    try {
        kernel::KernelObjectRef<kernel::KernelEvent> ev{new kernel::KernelEvent(
            bManualReset != FALSE ? kernel::EventType::ManualReset : kernel::EventType::AutoReset,
            bInitialState != FALSE)};
        const auto hres = ctx->impl_raw()->deps.kernel_runtime->handles().insert(ev, kernel::kAccessAll);
        if (!hres.has_value()) {
            t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
            return nullptr;
        }
        std::unique_lock lock{ctx->impl_raw()->mutex};
        const std::uint64_t sid = ctx->impl_raw()->next_shim_handle++;
        ctx->impl_raw()->handles.emplace(
            sid,
            Win32ShimContext::Impl::ShimHandleRecord{
                .kind = Win32ShimContext::Impl::ShimHandleKind::Event,
                .kernel_handle = hres.value(),
            });
        return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(sid));
    } catch (...) {
        t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
        return nullptr;
    }
}

HANDLE WINAPI shim_CreateEventA(
    LPSECURITY_ATTRIBUTES lpEventAttributes,
    BOOL bManualReset,
    BOOL bInitialState,
    LPCSTR lpName) noexcept {
    (void)lpName;
    return shim_CreateEventW(lpEventAttributes, bManualReset, bInitialState, nullptr);
}

HANDLE WINAPI shim_CreateEventExW(
    LPSECURITY_ATTRIBUTES lpEventAttributes,
    LPCWSTR lpName,
    DWORD dwFlags,
    DWORD dwDesiredAccess) noexcept {
    (void)dwDesiredAccess;
    const BOOL manual_reset = (dwFlags & CREATE_EVENT_MANUAL_RESET) != 0u ? TRUE : FALSE;
    const BOOL initial_set = (dwFlags & CREATE_EVENT_INITIAL_SET) != 0u ? TRUE : FALSE;
    return shim_CreateEventW(lpEventAttributes, manual_reset, initial_set, lpName);
}

BOOL WINAPI shim_SetEvent(HANDLE hEvent) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    kernel::GuestHandle kh{};
    HANDLE host_ev = nullptr;
    {
        std::unique_lock lock{ctx->impl_raw()->mutex};
        const auto it = ctx->impl_raw()->handles.find(reinterpret_cast<std::uintptr_t>(hEvent));
        if (it == ctx->impl_raw()->handles.end()) {
            t_guest_last_error = ERROR_INVALID_HANDLE;
            return FALSE;
        }
        if (it->second.kind == Win32ShimContext::Impl::ShimHandleKind::HostBridgeEvent) {
            host_ev = it->second.host_event_handle;
        } else if (it->second.kind == Win32ShimContext::Impl::ShimHandleKind::Event) {
            kh = it->second.kernel_handle;
        } else {
            t_guest_last_error = ERROR_INVALID_HANDLE;
            return FALSE;
        }
    }
    if (host_ev != nullptr) {
        if (SetEvent(host_ev) == FALSE) {
            t_guest_last_error = GetLastError();
            return FALSE;
        }
        return TRUE;
    }
    if (ctx->impl_raw()->deps.kernel_runtime == nullptr) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    const auto obj = ctx->impl_raw()->deps.kernel_runtime->handles().resolve_as<kernel::KernelEvent>(
        kh, kernel::KernelObjectType::Event, kernel::kAccessAll);
    if (!obj.has_value()) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    obj.value()->set();
    return TRUE;
}

BOOL WINAPI shim_ResetEvent(HANDLE hEvent) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    kernel::GuestHandle kh{};
    HANDLE host_ev = nullptr;
    {
        std::unique_lock lock{ctx->impl_raw()->mutex};
        const auto it = ctx->impl_raw()->handles.find(reinterpret_cast<std::uintptr_t>(hEvent));
        if (it == ctx->impl_raw()->handles.end()) {
            t_guest_last_error = ERROR_INVALID_HANDLE;
            return FALSE;
        }
        if (it->second.kind == Win32ShimContext::Impl::ShimHandleKind::HostBridgeEvent) {
            host_ev = it->second.host_event_handle;
        } else if (it->second.kind == Win32ShimContext::Impl::ShimHandleKind::Event) {
            kh = it->second.kernel_handle;
        } else {
            t_guest_last_error = ERROR_INVALID_HANDLE;
            return FALSE;
        }
    }
    if (host_ev != nullptr) {
        if (ResetEvent(host_ev) == FALSE) {
            t_guest_last_error = GetLastError();
            return FALSE;
        }
        return TRUE;
    }
    if (ctx->impl_raw()->deps.kernel_runtime == nullptr) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    const auto obj = ctx->impl_raw()->deps.kernel_runtime->handles().resolve_as<kernel::KernelEvent>(
        kh, kernel::KernelObjectType::Event, kernel::kAccessAll);
    if (!obj.has_value()) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    obj.value()->reset();
    return TRUE;
}

DWORD WINAPI shim_WaitForSingleObject(HANDLE hHandle, DWORD dwMilliseconds) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return WAIT_FAILED;
    }
    ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    kernel::GuestHandle kh{};
    HANDLE host_ev = nullptr;
    {
        std::unique_lock lock{ctx->impl_raw()->mutex};
        const auto it = ctx->impl_raw()->handles.find(reinterpret_cast<std::uintptr_t>(hHandle));
        if (it == ctx->impl_raw()->handles.end()) {
            t_guest_last_error = ERROR_INVALID_HANDLE;
            return WAIT_FAILED;
        }
        if (it->second.kind == Win32ShimContext::Impl::ShimHandleKind::HostBridgeEvent) {
            host_ev = it->second.host_event_handle;
        } else if (it->second.kind == Win32ShimContext::Impl::ShimHandleKind::Event) {
            kh = it->second.kernel_handle;
        } else {
            t_guest_last_error = ERROR_INVALID_HANDLE;
            return WAIT_FAILED;
        }
    }
    if (host_ev != nullptr) {
        return WaitForSingleObject(host_ev, dwMilliseconds);
    }
    if (ctx->impl_raw()->deps.kernel_runtime == nullptr) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return WAIT_FAILED;
    }
    std::optional<core::Duration> timeout{};
    if (dwMilliseconds != INFINITE) {
        timeout = core::Duration{static_cast<std::uint64_t>(dwMilliseconds) * 1'000'000ULL};
    }
    const auto wres = kernel::WaitService::wait_handle(
        ctx->impl_raw()->deps.kernel_runtime->handles(),
        kh,
        static_cast<std::uint64_t>(GetCurrentThreadId()),
        timeout);
    if (!wres.has_value()) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return WAIT_FAILED;
    }
    if (wres->status == kernel::WaitStatus::Signaled) {
        return WAIT_OBJECT_0;
    }
    if (wres->status == kernel::WaitStatus::Timeout) {
        return WAIT_TIMEOUT;
    }
    return WAIT_FAILED;
}

void WINAPI shim_InitializeSRWLock(PSRWLOCK srw) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    InitializeSRWLock(srw);
}

void WINAPI shim_AcquireSRWLockExclusive(PSRWLOCK srw) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    AcquireSRWLockExclusive(srw);
}

void WINAPI shim_ReleaseSRWLockExclusive(PSRWLOCK srw) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(srw);
}

void WINAPI shim_AcquireSRWLockShared(PSRWLOCK srw) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    AcquireSRWLockShared(srw);
}

void WINAPI shim_ReleaseSRWLockShared(PSRWLOCK srw) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    ReleaseSRWLockShared(srw);
}

void WINAPI shim_InitializeCriticalSection(LPCRITICAL_SECTION cs) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    InitializeCriticalSection(cs);
}

BOOL WINAPI shim_InitializeCriticalSectionAndSpinCount(LPCRITICAL_SECTION cs, DWORD spin) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    return InitializeCriticalSectionAndSpinCount(cs, spin);
}

void WINAPI shim_EnterCriticalSection(LPCRITICAL_SECTION cs) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    EnterCriticalSection(cs);
}

void WINAPI shim_LeaveCriticalSection(LPCRITICAL_SECTION cs) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    LeaveCriticalSection(cs);
}

void WINAPI shim_DeleteCriticalSection(LPCRITICAL_SECTION cs) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->sync_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    DeleteCriticalSection(cs);
}

DWORD WINAPI shim_TlsAlloc() noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->tls_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    const auto slot = ExecutionContext::guest_tls().allocate_slot();
    if (!slot.has_value()) {
        t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
        return TLS_OUT_OF_INDEXES;
    }
    return slot->value();
}

LPVOID WINAPI shim_TlsGetValue(DWORD dwTlsIndex) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->tls_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    const auto val = ExecutionContext::guest_tls().get_thread_value(GuestTlsSlot{dwTlsIndex});
    if (!val.has_value()) {
        t_guest_last_error = ERROR_INVALID_PARAMETER;
        return nullptr;
    }
    t_guest_last_error = 0;
    return reinterpret_cast<LPVOID>(static_cast<std::uintptr_t>(val.value()));
}

BOOL WINAPI shim_TlsSetValue(DWORD dwTlsIndex, LPVOID lpTlsValue) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->tls_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    const auto st = ExecutionContext::guest_tls().set_thread_value(
        GuestTlsSlot{dwTlsIndex}, static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(lpTlsValue)));
    if (!st.has_value()) {
        t_guest_last_error = ERROR_INVALID_PARAMETER;
        return FALSE;
    }
    return TRUE;
}

BOOL WINAPI shim_TlsFree(DWORD dwTlsIndex) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->tls_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    const auto st = ExecutionContext::guest_tls().free_slot(GuestTlsSlot{dwTlsIndex});
    if (!st.has_value()) {
        t_guest_last_error = ERROR_INVALID_PARAMETER;
        return FALSE;
    }
    return TRUE;
}

BOOL WINAPI shim_QueryPerformanceCounter(LARGE_INTEGER* out) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->clock_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    return QueryPerformanceCounter(out);
}

BOOL WINAPI shim_QueryPerformanceFrequency(LARGE_INTEGER* out) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->clock_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    return QueryPerformanceFrequency(out);
}

void WINAPI shim_GetSystemTimeAsFileTime(LPFILETIME ft) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->clock_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    GetSystemTimeAsFileTime(ft);
}

DWORD WINAPI shim_GetCurrentThreadId() noexcept {
    return GetCurrentThreadId();
}

DWORD WINAPI shim_GetLastError() noexcept {
    return t_guest_last_error;
}

void WINAPI shim_SetLastError(DWORD err) noexcept {
    t_guest_last_error = err;
}

void WINAPI shim_Sleep(DWORD ms) noexcept {
    Sleep(ms);
}

BOOL WINAPI shim_SwitchToThread() noexcept {
    return SwitchToThread();
}

HANDLE WINAPI shim_CreateFileW(
    LPCWSTR lpFileName,
    DWORD dwDesiredAccess,
    DWORD dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes,
    DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes,
    HANDLE hTemplateFile) noexcept {
    (void)dwShareMode;
    (void)lpSecurityAttributes;
    (void)dwFlagsAndAttributes;
    (void)hTemplateFile;

    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr || lpFileName == nullptr) {
        t_guest_last_error = ERROR_INVALID_PARAMETER;
        return INVALID_HANDLE_VALUE;
    }
    ctx->impl_raw()->file_open_calls.fetch_add(1ULL, std::memory_order_relaxed);

    try {
        const std::string utf8 = wide_to_utf8(lpFileName);
        const std::string norm = normalize_slashes(utf8);
        if (path_has_escape_syntax(norm)) {
            ctx->impl_raw()->file_rejected_escapes.fetch_add(1ULL, std::memory_order_relaxed);
            core::CompatibilityDiagnostics::instance().record(
                core::DiagnosticCategory::UnsupportedPeFeature,
                core::ErrorCategory::PermissionDenied,
                "pz_exec::Win32ShimContext",
                "CreateFileW rejected unsafe/escaped host path: " + norm);
            t_guest_last_error = ERROR_ACCESS_DENIED;
            return INVALID_HANDLE_VALUE;
        }

        // Route 1: assets/... -> strictly read-only SandboxedFileSystem (ADR-022 / ADR-045).
        if (iequals_prefix(norm, "assets/")) {
            if ((dwDesiredAccess & GENERIC_WRITE) != 0u ||
                dwCreationDisposition == CREATE_ALWAYS ||
                dwCreationDisposition == CREATE_NEW ||
                dwCreationDisposition == TRUNCATE_EXISTING) {
                ctx->impl_raw()->file_rejected_escapes.fetch_add(1ULL, std::memory_order_relaxed);
                t_guest_last_error = ERROR_ACCESS_DENIED;
                return INVALID_HANDLE_VALUE;
            }
            if (ctx->impl_raw()->deps.asset_fs == nullptr) {
                t_guest_last_error = ERROR_PATH_NOT_FOUND;
                return INVALID_HANDLE_VALUE;
            }
            const std::string_view rel = std::string_view{norm}.substr(7u);
            auto f_res = ctx->impl_raw()->deps.asset_fs->open_file_read_only(rel);
            if (!f_res.has_value()) {
                if (f_res.error().category == core::ErrorCategory::PermissionDenied) {
                    ctx->impl_raw()->file_rejected_escapes.fetch_add(1ULL, std::memory_order_relaxed);
                    t_guest_last_error = ERROR_ACCESS_DENIED;
                } else {
                    t_guest_last_error = ERROR_FILE_NOT_FOUND;
                }
                return INVALID_HANDLE_VALUE;
            }
            std::unique_lock lock{ctx->impl_raw()->mutex};
            const std::uint64_t sid = ctx->impl_raw()->next_shim_handle++;
            ctx->impl_raw()->handles.emplace(
                sid,
                Win32ShimContext::Impl::ShimHandleRecord{
                    .kind = Win32ShimContext::Impl::ShimHandleKind::AssetFile,
                    .asset_file = std::move(f_res.value()),
                    .file_cursor = 0,
                    .writable = false,
                });
            return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(sid));
        }

        // Route 2: saves/... -> transactional SaveContainerService (ADR-040 / ADR-045).
        if (iequals_prefix(norm, "saves/")) {
            if (ctx->impl_raw()->deps.save_service == nullptr) {
                t_guest_last_error = ERROR_PATH_NOT_FOUND;
                return INVALID_HANDLE_VALUE;
            }
            const std::string_view rest = std::string_view{norm}.substr(6u);
            std::string container = "default";
            std::string key{};
            const std::size_t slash = rest.find('/');
            if (slash == std::string_view::npos) {
                key = std::string{rest};
            } else {
                container = std::string{rest.substr(0u, slash)};
                key = std::string{rest.substr(slash + 1u)};
            }
            if (key.empty() || key.find('/') != std::string::npos) {
                ctx->impl_raw()->file_rejected_escapes.fetch_add(1ULL, std::memory_order_relaxed);
                t_guest_last_error = ERROR_ACCESS_DENIED;
                return INVALID_HANDLE_VALUE;
            }

            const bool want_write = (dwDesiredAccess & GENERIC_WRITE) != 0u;
            std::vector<std::byte> buf{};
            if (dwCreationDisposition == OPEN_EXISTING || dwCreationDisposition == OPEN_ALWAYS) {
                auto rd = ctx->impl_raw()->deps.save_service->read_blob(container, key);
                if (rd.has_value()) {
                    buf = std::move(rd.value());
                } else if (dwCreationDisposition == OPEN_EXISTING) {
                    if (rd.error().category == core::ErrorCategory::PermissionDenied) {
                        ctx->impl_raw()->file_rejected_escapes.fetch_add(1ULL, std::memory_order_relaxed);
                        t_guest_last_error = ERROR_ACCESS_DENIED;
                    } else {
                        t_guest_last_error = ERROR_FILE_NOT_FOUND;
                    }
                    return INVALID_HANDLE_VALUE;
                }
            }

            std::unique_lock lock{ctx->impl_raw()->mutex};
            const std::uint64_t sid = ctx->impl_raw()->next_shim_handle++;
            ctx->impl_raw()->handles.emplace(
                sid,
                Win32ShimContext::Impl::ShimHandleRecord{
                    .kind = Win32ShimContext::Impl::ShimHandleKind::SaveFile,
                    .save_container = std::move(container),
                    .save_key = std::move(key),
                    .save_buffer = std::move(buf),
                    .file_cursor = 0,
                    .writable = want_write,
                    .dirty = (want_write && (dwCreationDisposition == CREATE_ALWAYS ||
                                             dwCreationDisposition == CREATE_NEW)),
                });
            return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(sid));
        }

        // Any path outside assets/... and saves/... is strictly rejected!
        ctx->impl_raw()->file_rejected_escapes.fetch_add(1ULL, std::memory_order_relaxed);
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedPeFeature,
            core::ErrorCategory::PermissionDenied,
            "pz_exec::Win32ShimContext",
            "CreateFileW rejected path outside assets/ and saves/ sandbox: " + norm);
        t_guest_last_error = ERROR_ACCESS_DENIED;
        return INVALID_HANDLE_VALUE;
    } catch (...) {
        t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
        return INVALID_HANDLE_VALUE;
    }
}

BOOL WINAPI shim_ReadFile(
    HANDLE hFile,
    LPVOID lpBuffer,
    DWORD nNumberOfBytesToRead,
    LPDWORD lpNumberOfBytesRead,
    LPOVERLAPPED lpOverlapped) noexcept {
    (void)lpOverlapped;
    if (lpNumberOfBytesRead != nullptr) {
        *lpNumberOfBytesRead = 0;
    }
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr || (lpBuffer == nullptr && nNumberOfBytesToRead > 0u)) {
        t_guest_last_error = ERROR_INVALID_PARAMETER;
        return FALSE;
    }
    ctx->impl_raw()->file_read_calls.fetch_add(1ULL, std::memory_order_relaxed);

    std::unique_lock lock{ctx->impl_raw()->mutex};
    const auto it = ctx->impl_raw()->handles.find(reinterpret_cast<std::uintptr_t>(hFile));
    if (it == ctx->impl_raw()->handles.end()) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    auto& rec = it->second;
    if (rec.kind == Win32ShimContext::Impl::ShimHandleKind::SaveFile) {
        if (rec.file_cursor >= rec.save_buffer.size() || nNumberOfBytesToRead == 0u) {
            return TRUE;
        }
        const std::uint64_t avail = rec.save_buffer.size() - rec.file_cursor;
        const DWORD to_copy = static_cast<DWORD>((std::min<std::uint64_t>)(avail, nNumberOfBytesToRead));
        std::memcpy(lpBuffer, rec.save_buffer.data() + rec.file_cursor, to_copy);
        rec.file_cursor += to_copy;
        if (lpNumberOfBytesRead != nullptr) {
            *lpNumberOfBytesRead = to_copy;
        }
        return TRUE;
    }
    if (rec.kind == Win32ShimContext::Impl::ShimHandleKind::AssetFile && rec.asset_file) {
        HANDLE native_h = static_cast<HANDLE>(rec.asset_file->native_handle());
        const std::uint64_t cursor = rec.file_cursor;
        const std::uint64_t fsz = rec.asset_file->file_size();
        if (cursor >= fsz || nNumberOfBytesToRead == 0u) {
            return TRUE;
        }
        const DWORD req = static_cast<DWORD>((std::min<std::uint64_t>)(fsz - cursor, nNumberOfBytesToRead));
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(cursor & 0xFFFF'FFFFULL);
        ov.OffsetHigh = static_cast<DWORD>(cursor >> 32u);
        DWORD got = 0;
        if (ReadFile(native_h, lpBuffer, req, &got, &ov) == FALSE) {
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                if (GetOverlappedResult(native_h, &ov, &got, TRUE) == FALSE) {
                    t_guest_last_error = GetLastError();
                    return FALSE;
                }
            } else if (err != ERROR_HANDLE_EOF) {
                t_guest_last_error = err;
                return FALSE;
            }
        }
        rec.file_cursor += got;
        if (lpNumberOfBytesRead != nullptr) {
            *lpNumberOfBytesRead = got;
        }
        return TRUE;
    }

    t_guest_last_error = ERROR_INVALID_HANDLE;
    return FALSE;
}

BOOL WINAPI shim_WriteFile(
    HANDLE hFile,
    LPCVOID lpBuffer,
    DWORD nNumberOfBytesToWrite,
    LPDWORD lpNumberOfBytesWritten,
    LPOVERLAPPED lpOverlapped) noexcept {
    (void)lpOverlapped;
    if (lpNumberOfBytesWritten != nullptr) {
        *lpNumberOfBytesWritten = 0;
    }
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr || (lpBuffer == nullptr && nNumberOfBytesToWrite > 0u)) {
        t_guest_last_error = ERROR_INVALID_PARAMETER;
        return FALSE;
    }
    ctx->impl_raw()->file_write_calls.fetch_add(1ULL, std::memory_order_relaxed);
    if (reinterpret_cast<std::uintptr_t>(hFile) == kSyntheticStdOutHandle) {
        if (lpNumberOfBytesWritten != nullptr) {
            *lpNumberOfBytesWritten = nNumberOfBytesToWrite;
        }
        return TRUE;
    }

    std::unique_lock lock{ctx->impl_raw()->mutex};
    const auto it = ctx->impl_raw()->handles.find(reinterpret_cast<std::uintptr_t>(hFile));
    if (it == ctx->impl_raw()->handles.end()) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    auto& rec = it->second;
    if (rec.kind != Win32ShimContext::Impl::ShimHandleKind::SaveFile || !rec.writable) {
        ctx->impl_raw()->file_rejected_escapes.fetch_add(1ULL, std::memory_order_relaxed);
        t_guest_last_error = ERROR_ACCESS_DENIED;
        return FALSE;
    }
    const std::uint64_t end_pos = rec.file_cursor + nNumberOfBytesToWrite;
    if (ctx->impl_raw()->deps.save_service != nullptr &&
        end_pos > ctx->impl_raw()->deps.save_service->quota_config().max_blob_bytes) {
        t_guest_last_error = ERROR_DISK_FULL;
        return FALSE;
    }
    try {
        if (end_pos > rec.save_buffer.size()) {
            rec.save_buffer.resize(static_cast<std::size_t>(end_pos));
        }
        if (nNumberOfBytesToWrite > 0u) {
            std::memcpy(rec.save_buffer.data() + rec.file_cursor, lpBuffer, nNumberOfBytesToWrite);
        }
        rec.file_cursor = end_pos;
        rec.dirty = true;
        if (lpNumberOfBytesWritten != nullptr) {
            *lpNumberOfBytesWritten = nNumberOfBytesToWrite;
        }
        return TRUE;
    } catch (...) {
        t_guest_last_error = ERROR_NOT_ENOUGH_MEMORY;
        return FALSE;
    }
}

BOOL WINAPI shim_GetFileSizeEx(HANDLE hFile, PLARGE_INTEGER lpFileSize) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr || lpFileSize == nullptr) {
        t_guest_last_error = ERROR_INVALID_PARAMETER;
        return FALSE;
    }
    std::unique_lock lock{ctx->impl_raw()->mutex};
    const auto it = ctx->impl_raw()->handles.find(reinterpret_cast<std::uintptr_t>(hFile));
    if (it == ctx->impl_raw()->handles.end()) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    if (it->second.kind == Win32ShimContext::Impl::ShimHandleKind::AssetFile &&
        it->second.asset_file) {
        lpFileSize->QuadPart = static_cast<LONGLONG>(it->second.asset_file->file_size());
        return TRUE;
    }
    if (it->second.kind == Win32ShimContext::Impl::ShimHandleKind::SaveFile) {
        lpFileSize->QuadPart = static_cast<LONGLONG>(it->second.save_buffer.size());
        return TRUE;
    }
    t_guest_last_error = ERROR_INVALID_HANDLE;
    return FALSE;
}

BOOL WINAPI shim_SetFilePointerEx(
    HANDLE hFile,
    LARGE_INTEGER liDistanceToMove,
    PLARGE_INTEGER lpNewFilePointer,
    DWORD dwMoveMethod) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    std::unique_lock lock{ctx->impl_raw()->mutex};
    const auto it = ctx->impl_raw()->handles.find(reinterpret_cast<std::uintptr_t>(hFile));
    if (it == ctx->impl_raw()->handles.end()) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    auto& rec = it->second;
    std::uint64_t fsz = 0;
    if (rec.kind == Win32ShimContext::Impl::ShimHandleKind::AssetFile && rec.asset_file) {
        fsz = rec.asset_file->file_size();
    } else if (rec.kind == Win32ShimContext::Impl::ShimHandleKind::SaveFile) {
        fsz = rec.save_buffer.size();
    } else {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }

    constexpr std::int64_t kMaxInt64 = (std::numeric_limits<std::int64_t>::max)();
    std::int64_t base = 0;
    if (dwMoveMethod == FILE_BEGIN) {
        base = 0;
    } else if (dwMoveMethod == FILE_CURRENT) {
        if (rec.file_cursor > static_cast<std::uint64_t>(kMaxInt64)) {
            t_guest_last_error = ERROR_INVALID_PARAMETER;
            return FALSE;
        }
        base = static_cast<std::int64_t>(rec.file_cursor);
    } else if (dwMoveMethod == FILE_END) {
        if (fsz > static_cast<std::uint64_t>(kMaxInt64)) {
            t_guest_last_error = ERROR_INVALID_PARAMETER;
            return FALSE;
        }
        base = static_cast<std::int64_t>(fsz);
    } else {
        t_guest_last_error = ERROR_INVALID_PARAMETER;
        return FALSE;
    }

    const std::int64_t delta = liDistanceToMove.QuadPart;
    if (delta > 0 && delta > kMaxInt64 - base) {
        t_guest_last_error = ERROR_INVALID_PARAMETER;
        return FALSE;
    }
    if (delta < 0 && delta < -base) {
        t_guest_last_error = ERROR_NEGATIVE_SEEK;
        return FALSE;
    }
    const std::int64_t target = base + delta;
    rec.file_cursor = static_cast<std::uint64_t>(target);
    if (lpNewFilePointer != nullptr) {
        lpNewFilePointer->QuadPart = target;
    }
    return TRUE;
}

BOOL WINAPI shim_CloseHandle(HANDLE hObject) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr) {
        t_guest_last_error = ERROR_INVALID_HANDLE;
        return FALSE;
    }
    Win32ShimContext::Impl::ShimHandleRecord rec{};
    {
        std::unique_lock lock{ctx->impl_raw()->mutex};
        const auto it = ctx->impl_raw()->handles.find(reinterpret_cast<std::uintptr_t>(hObject));
        if (it == ctx->impl_raw()->handles.end()) {
            t_guest_last_error = ERROR_INVALID_HANDLE;
            return FALSE;
        }
        rec = std::move(it->second);
        ctx->impl_raw()->handles.erase(it);
    }

    if (rec.kind == Win32ShimContext::Impl::ShimHandleKind::HostBridgeEvent) {
        return (rec.host_event_handle != nullptr && CloseHandle(rec.host_event_handle) != FALSE)
                   ? TRUE
                   : FALSE;
    }
    if (rec.kind == Win32ShimContext::Impl::ShimHandleKind::Event) {
        if (ctx->impl_raw()->deps.kernel_runtime != nullptr && rec.kernel_handle.is_valid()) {
            return ctx->impl_raw()->deps.kernel_runtime->handles().close(rec.kernel_handle).has_value()
                       ? TRUE
                       : FALSE;
        }
        return TRUE;
    }
    if (rec.kind == Win32ShimContext::Impl::ShimHandleKind::SaveFile && rec.dirty &&
        ctx->impl_raw()->deps.save_service != nullptr) {
        const auto st = ctx->impl_raw()->deps.save_service->write_blob(
            rec.save_container, rec.save_key, rec.save_buffer);
        if (!st.has_value()) {
            t_guest_last_error = (st.error().category == core::ErrorCategory::PermissionDenied)
                                     ? ERROR_ACCESS_DENIED
                                     : ERROR_WRITE_FAULT;
            return FALSE;
        }
    }
    return TRUE;
}

DWORD WINAPI shim_XInputGetState(DWORD dwUserIndex, PzXInputState* pState) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr || ctx->impl_raw()->deps.input_service == nullptr) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    if (pState == nullptr) {
        return ERROR_BAD_ARGUMENTS;
    }
    ctx->impl_raw()->xinput_calls.fetch_add(1ULL, std::memory_order_relaxed);
    const auto snap = ctx->impl_raw()->deps.input_service->poll_port(dwUserIndex);
    if (!snap.has_value() || !snap->connected) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    auto to_i16 = [](float v) noexcept -> std::int16_t {
        const float c = (std::max)(-1.0f, (std::min)(1.0f, v));
        return static_cast<std::int16_t>(c * 32767.0f);
    };
    auto to_u8 = [](float v) noexcept -> std::uint8_t {
        const float c = (std::max)(0.0f, (std::min)(1.0f, v));
        return static_cast<std::uint8_t>(c * 255.0f);
    };
    pState->dwPacketNumber = static_cast<std::uint32_t>(snap->sequence & 0xFFFF'FFFFULL);
    pState->Gamepad.wButtons = static_cast<std::uint16_t>(snap->buttons_mask & 0xFFFFu);
    pState->Gamepad.bLeftTrigger = to_u8(snap->left_trigger);
    pState->Gamepad.bRightTrigger = to_u8(snap->right_trigger);
    pState->Gamepad.sThumbLX = to_i16(snap->thumb_lx);
    pState->Gamepad.sThumbLY = to_i16(snap->thumb_ly);
    pState->Gamepad.sThumbRX = to_i16(snap->thumb_rx);
    pState->Gamepad.sThumbRY = to_i16(snap->thumb_ry);
    return ERROR_SUCCESS;
}

DWORD WINAPI shim_XInputSetState(DWORD dwUserIndex, PzXInputVibration* pVib) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr || ctx->impl_raw()->deps.input_service == nullptr) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    if (pVib == nullptr) {
        return ERROR_BAD_ARGUMENTS;
    }
    ctx->impl_raw()->xinput_calls.fetch_add(1ULL, std::memory_order_relaxed);
    const auto st = ctx->impl_raw()->deps.input_service->set_vibration(
        dwUserIndex,
        services::VibrationState{
            .low_freq_motor = static_cast<float>(pVib->wLeftMotorSpeed) / 65535.0f,
            .high_freq_motor = static_cast<float>(pVib->wRightMotorSpeed) / 65535.0f,
        });
    return st.has_value() ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
}

HANDLE WINAPI shim_GetStdHandle(DWORD nStdHandle) noexcept {
    if (nStdHandle == STD_OUTPUT_HANDLE || nStdHandle == STD_ERROR_HANDLE) {
        return reinterpret_cast<HANDLE>(kSyntheticStdOutHandle);
    }
    return INVALID_HANDLE_VALUE;
}

DWORD WINAPI shim_GetCurrentProcessId() noexcept {
    return GetCurrentProcessId();
}

ULONGLONG WINAPI shim_GetTickCount64() noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->clock_calls.fetch_add(1ULL, std::memory_order_relaxed);
    }
    return GetTickCount64();
}

void WINAPI shim_ExitProcess(UINT uExitCode) noexcept {
    if (Win32ShimContext* ctx = active_context(); ctx != nullptr) {
        ctx->impl_raw()->last_guest_exit_code.store(uExitCode, std::memory_order_relaxed);
    }
}

// ADR-052: Documented Windows d3d12.dll / dxgi.dll COM bridge (loaded dynamically so pz_win32_shim
// stays decoupled from d3d12.lib / dxgi.lib and distinguishes Windows COM from Xbox console DLLs).
using FnD3D12CreateDevice = HRESULT(WINAPI*)(void*, UINT, const void*, void**);
using FnD3D12SerializeRootSignature = HRESULT(WINAPI*)(const void*, UINT, void**, void**);
using FnD3D12SerializeVersionedRootSignature = HRESULT(WINAPI*)(const void*, void**, void**);
using FnD3D12GetDebugInterface = HRESULT(WINAPI*)(const void*, void**);
using FnCreateDXGIFactory1 = HRESULT(WINAPI*)(const void*, void**);
using FnCreateDXGIFactory2 = HRESULT(WINAPI*)(UINT, const void*, void**);

HMODULE load_system_dll_once(const wchar_t* name) noexcept {
    HMODULE mod = GetModuleHandleW(name);
    if (mod == nullptr) {
        mod = LoadLibraryW(name);
    }
    return mod;
}

HRESULT WINAPI shim_D3D12CreateDevice(
    void* pAdapter,
    UINT MinimumFeatureLevel,
    const void* riid,
    void** ppDevice) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr || !ctx->impl_raw()->deps.enable_host_d3d12_com_bridge) {
        return E_NOTIMPL;
    }
    ctx->impl_raw()->d3d12_com_bridge_calls.fetch_add(1ULL, std::memory_order_relaxed);
    HMODULE mod = load_system_dll_once(L"d3d12.dll");
    if (mod == nullptr) {
        return E_NOINTERFACE;
    }
    auto fn = reinterpret_cast<FnD3D12CreateDevice>(GetProcAddress(mod, "D3D12CreateDevice"));
    if (fn == nullptr) {
        return E_NOINTERFACE;
    }
    return fn(pAdapter, MinimumFeatureLevel, riid, ppDevice);
}

HRESULT WINAPI shim_D3D12SerializeRootSignature(
    const void* pRootSignature,
    UINT Version,
    void** ppBlob,
    void** ppErrorBlob) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr || !ctx->impl_raw()->deps.enable_host_d3d12_com_bridge) {
        return E_NOTIMPL;
    }
    ctx->impl_raw()->d3d12_com_bridge_calls.fetch_add(1ULL, std::memory_order_relaxed);
    HMODULE mod = load_system_dll_once(L"d3d12.dll");
    if (mod == nullptr) {
        return E_NOINTERFACE;
    }
    auto fn = reinterpret_cast<FnD3D12SerializeRootSignature>(
        GetProcAddress(mod, "D3D12SerializeRootSignature"));
    return (fn != nullptr) ? fn(pRootSignature, Version, ppBlob, ppErrorBlob) : E_NOINTERFACE;
}

HRESULT WINAPI shim_D3D12SerializeVersionedRootSignature(
    const void* pRootSignature,
    void** ppBlob,
    void** ppErrorBlob) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr || !ctx->impl_raw()->deps.enable_host_d3d12_com_bridge) {
        return E_NOTIMPL;
    }
    ctx->impl_raw()->d3d12_com_bridge_calls.fetch_add(1ULL, std::memory_order_relaxed);
    HMODULE mod = load_system_dll_once(L"d3d12.dll");
    if (mod == nullptr) {
        return E_NOINTERFACE;
    }
    auto fn = reinterpret_cast<FnD3D12SerializeVersionedRootSignature>(
        GetProcAddress(mod, "D3D12SerializeVersionedRootSignature"));
    return (fn != nullptr) ? fn(pRootSignature, ppBlob, ppErrorBlob) : E_NOINTERFACE;
}

HRESULT WINAPI shim_D3D12GetDebugInterface(const void* riid, void** ppvDebug) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr || !ctx->impl_raw()->deps.enable_host_d3d12_com_bridge) {
        return E_NOTIMPL;
    }
    ctx->impl_raw()->d3d12_com_bridge_calls.fetch_add(1ULL, std::memory_order_relaxed);
    HMODULE mod = load_system_dll_once(L"d3d12.dll");
    if (mod == nullptr) {
        return E_NOINTERFACE;
    }
    auto fn = reinterpret_cast<FnD3D12GetDebugInterface>(
        GetProcAddress(mod, "D3D12GetDebugInterface"));
    return (fn != nullptr) ? fn(riid, ppvDebug) : E_NOINTERFACE;
}

HRESULT WINAPI shim_CreateDXGIFactory1(const void* riid, void** ppFactory) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr || !ctx->impl_raw()->deps.enable_host_d3d12_com_bridge) {
        return E_NOTIMPL;
    }
    ctx->impl_raw()->d3d12_com_bridge_calls.fetch_add(1ULL, std::memory_order_relaxed);
    HMODULE mod = load_system_dll_once(L"dxgi.dll");
    if (mod == nullptr) {
        return E_NOINTERFACE;
    }
    auto fn = reinterpret_cast<FnCreateDXGIFactory1>(GetProcAddress(mod, "CreateDXGIFactory1"));
    return (fn != nullptr) ? fn(riid, ppFactory) : E_NOINTERFACE;
}

HRESULT WINAPI shim_CreateDXGIFactory2(UINT Flags, const void* riid, void** ppFactory) noexcept {
    Win32ShimContext* ctx = active_context();
    if (ctx == nullptr || !ctx->impl_raw()->deps.enable_host_d3d12_com_bridge) {
        return E_NOTIMPL;
    }
    ctx->impl_raw()->d3d12_com_bridge_calls.fetch_add(1ULL, std::memory_order_relaxed);
    HMODULE mod = load_system_dll_once(L"dxgi.dll");
    if (mod == nullptr) {
        return E_NOINTERFACE;
    }
    auto fn = reinterpret_cast<FnCreateDXGIFactory2>(GetProcAddress(mod, "CreateDXGIFactory2"));
    return (fn != nullptr) ? fn(Flags, riid, ppFactory) : E_NOINTERFACE;
}

}  // namespace

void Win32ShimContext::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

Win32ShimContext::ScopedActiveContext::ScopedActiveContext(Win32ShimContext& ctx) noexcept
    : previous_(t_active_shim_ctx) {
    t_active_shim_ctx = &ctx;
}

Win32ShimContext::ScopedActiveContext::~ScopedActiveContext() noexcept {
    t_active_shim_ctx = previous_;
}

Win32ShimContext::Win32ShimContext(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

Win32ShimContext::~Win32ShimContext() noexcept {
    clear_default_context();
    shutdown();
}

core::Result<std::unique_ptr<Win32ShimContext>> Win32ShimContext::create(
    const Win32ShimDeps& deps) noexcept {
    if (deps.va_manager == nullptr || deps.physical_memory == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "Win32ShimContext requires non-null GuestVaManager and PhysicalMemoryManager"));
    }
    try {
        std::unique_ptr<Impl, ImplDeleter> impl(new Impl{});
        impl->deps = deps;
        return std::unique_ptr<Win32ShimContext>(new Win32ShimContext(std::move(impl)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM creating Win32ShimContext"));
    }
}

core::Status Win32ShimContext::register_into(HostImportRegistry& registry) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "Win32ShimContext not initialized"));
    }
    try {
        auto reg_kernel_pair = [&](std::string_view name, auto fn) -> core::Status {
            if (const auto s1 = registry.register_typed("KERNEL32.dll", name, fn); !s1.has_value()) {
                return s1;
            }
            return registry.register_typed("KERNELBASE.dll", name, fn);
        };

        if (const auto s = reg_kernel_pair("GetProcessHeap", &shim_GetProcessHeap); !s) return s;
        if (const auto s = reg_kernel_pair("HeapAlloc", &shim_HeapAlloc); !s) return s;
        if (const auto s = reg_kernel_pair("HeapReAlloc", &shim_HeapReAlloc); !s) return s;
        if (const auto s = reg_kernel_pair("HeapFree", &shim_HeapFree); !s) return s;
        if (const auto s = reg_kernel_pair("VirtualAlloc", &shim_VirtualAlloc); !s) return s;
        if (const auto s = reg_kernel_pair("VirtualFree", &shim_VirtualFree); !s) return s;

        if (const auto s = reg_kernel_pair("CreateEventW", &shim_CreateEventW); !s) return s;
        if (const auto s = reg_kernel_pair("CreateEventA", &shim_CreateEventA); !s) return s;
        if (const auto s = reg_kernel_pair("CreateEventExW", &shim_CreateEventExW); !s) return s;
        if (const auto s = reg_kernel_pair("SetEvent", &shim_SetEvent); !s) return s;
        if (const auto s = reg_kernel_pair("ResetEvent", &shim_ResetEvent); !s) return s;
        if (const auto s = reg_kernel_pair("WaitForSingleObject", &shim_WaitForSingleObject); !s) return s;
        if (const auto s = reg_kernel_pair("CloseHandle", &shim_CloseHandle); !s) return s;

        if (const auto s = reg_kernel_pair("InitializeSRWLock", &shim_InitializeSRWLock); !s) return s;
        if (const auto s = reg_kernel_pair("AcquireSRWLockExclusive", &shim_AcquireSRWLockExclusive); !s) return s;
        if (const auto s = reg_kernel_pair("ReleaseSRWLockExclusive", &shim_ReleaseSRWLockExclusive); !s) return s;
        if (const auto s = reg_kernel_pair("AcquireSRWLockShared", &shim_AcquireSRWLockShared); !s) return s;
        if (const auto s = reg_kernel_pair("ReleaseSRWLockShared", &shim_ReleaseSRWLockShared); !s) return s;

        if (const auto s = reg_kernel_pair("InitializeCriticalSection", &shim_InitializeCriticalSection); !s) return s;
        if (const auto s = reg_kernel_pair("InitializeCriticalSectionAndSpinCount", &shim_InitializeCriticalSectionAndSpinCount); !s) return s;
        if (const auto s = reg_kernel_pair("EnterCriticalSection", &shim_EnterCriticalSection); !s) return s;
        if (const auto s = reg_kernel_pair("LeaveCriticalSection", &shim_LeaveCriticalSection); !s) return s;
        if (const auto s = reg_kernel_pair("DeleteCriticalSection", &shim_DeleteCriticalSection); !s) return s;

        if (const auto s = reg_kernel_pair("TlsAlloc", &shim_TlsAlloc); !s) return s;
        if (const auto s = reg_kernel_pair("TlsGetValue", &shim_TlsGetValue); !s) return s;
        if (const auto s = reg_kernel_pair("TlsSetValue", &shim_TlsSetValue); !s) return s;
        if (const auto s = reg_kernel_pair("TlsFree", &shim_TlsFree); !s) return s;

        if (const auto s = reg_kernel_pair("QueryPerformanceCounter", &shim_QueryPerformanceCounter); !s) return s;
        if (const auto s = reg_kernel_pair("QueryPerformanceFrequency", &shim_QueryPerformanceFrequency); !s) return s;
        if (const auto s = reg_kernel_pair("GetSystemTimeAsFileTime", &shim_GetSystemTimeAsFileTime); !s) return s;
        if (const auto s = reg_kernel_pair("GetTickCount64", &shim_GetTickCount64); !s) return s;
        if (const auto s = reg_kernel_pair("GetCurrentThreadId", &shim_GetCurrentThreadId); !s) return s;
        if (const auto s = reg_kernel_pair("GetCurrentProcessId", &shim_GetCurrentProcessId); !s) return s;
        if (const auto s = reg_kernel_pair("GetLastError", &shim_GetLastError); !s) return s;
        if (const auto s = reg_kernel_pair("SetLastError", &shim_SetLastError); !s) return s;
        if (const auto s = reg_kernel_pair("Sleep", &shim_Sleep); !s) return s;
        if (const auto s = reg_kernel_pair("SwitchToThread", &shim_SwitchToThread); !s) return s;

        if (const auto s = reg_kernel_pair("CreateFileW", &shim_CreateFileW); !s) return s;
        if (const auto s = reg_kernel_pair("ReadFile", &shim_ReadFile); !s) return s;
        if (const auto s = reg_kernel_pair("WriteFile", &shim_WriteFile); !s) return s;
        if (const auto s = reg_kernel_pair("GetFileSizeEx", &shim_GetFileSizeEx); !s) return s;
        if (const auto s = reg_kernel_pair("SetFilePointerEx", &shim_SetFilePointerEx); !s) return s;
        if (const auto s = reg_kernel_pair("GetStdHandle", &shim_GetStdHandle); !s) return s;

        auto reg_crt_pair = [&](std::string_view name, auto fn) -> core::Status {
            if (const auto s1 = registry.register_typed("ucrtbase.dll", name, fn); !s1.has_value()) {
                return s1;
            }
            return registry.register_typed("VCRUNTIME140.dll", name, fn);
        };
        if (const auto s = reg_crt_pair("malloc", &shim_malloc); !s) return s;
        if (const auto s = reg_crt_pair("calloc", &shim_calloc); !s) return s;
        if (const auto s = reg_crt_pair("realloc", &shim_realloc); !s) return s;
        if (const auto s = reg_crt_pair("free", &shim_free); !s) return s;

        if (const auto s = registry.register_typed("XInput1_4.dll", "XInputGetState", &shim_XInputGetState); !s) return s;
        if (const auto s = registry.register_typed("XInput1_4.dll", "XInputSetState", &shim_XInputSetState); !s) return s;

        // ADR-052: Standard Windows API-set forwarders routing strictly to our documented
        // KERNEL32.dll / ucrtbase.dll shims (never bypassing sandbox or budget controls).
        auto fwd_k32 = [&](std::string_view apiset, std::string_view sym) -> core::Status {
            return registry.register_forwarder(apiset, sym, "KERNEL32.dll", sym);
        };
        auto fwd_crt = [&](std::string_view apiset, std::string_view sym) -> core::Status {
            return registry.register_forwarder(apiset, sym, "ucrtbase.dll", sym);
        };

        for (const auto* s : {"CreateEventW", "CreateEventA", "CreateEventExW", "SetEvent",
                              "ResetEvent", "WaitForSingleObject", "InitializeSRWLock",
                              "AcquireSRWLockExclusive", "ReleaseSRWLockExclusive",
                              "AcquireSRWLockShared", "ReleaseSRWLockShared",
                              "InitializeCriticalSection", "InitializeCriticalSectionAndSpinCount",
                              "EnterCriticalSection", "LeaveCriticalSection",
                              "DeleteCriticalSection", "Sleep"}) {
            if (const auto st = fwd_k32("api-ms-win-core-synch-l1-1-0.dll", s); !st) return st;
            if (const auto st = fwd_k32("api-ms-win-core-synch-l1-2-0.dll", s); !st) return st;
        }
        if (const auto st = fwd_k32("api-ms-win-core-handle-l1-1-0.dll", "CloseHandle"); !st) return st;
        if (const auto st = fwd_k32("api-ms-win-core-processenvironment-l1-1-0.dll", "GetStdHandle"); !st) return st;
        for (const auto* s : {"GetProcessHeap", "HeapAlloc", "HeapReAlloc", "HeapFree"}) {
            if (const auto st = fwd_k32("api-ms-win-core-heap-l1-1-0.dll", s); !st) return st;
            if (const auto st = fwd_k32("api-ms-win-core-heap-l2-1-0.dll", s); !st) return st;
        }
        for (const auto* s : {"VirtualAlloc", "VirtualFree"}) {
            if (const auto st = fwd_k32("api-ms-win-core-memory-l1-1-0.dll", s); !st) return st;
        }
        for (const auto* s : {"QueryPerformanceCounter", "QueryPerformanceFrequency"}) {
            if (const auto st = fwd_k32("api-ms-win-core-profile-l1-1-0.dll", s); !st) return st;
        }
        for (const auto* s : {"CreateFileW", "ReadFile", "WriteFile", "GetFileSizeEx", "SetFilePointerEx"}) {
            if (const auto st = fwd_k32("api-ms-win-core-file-l1-1-0.dll", s); !st) return st;
        }
        for (const auto* s : {"GetCurrentThreadId", "GetCurrentProcessId", "TlsAlloc",
                              "TlsGetValue", "TlsSetValue", "TlsFree", "SwitchToThread"}) {
            if (const auto st = fwd_k32("api-ms-win-core-processthreads-l1-1-0.dll", s); !st) return st;
            if (const auto st = fwd_k32("api-ms-win-core-processthreads-l1-1-1.dll", s); !st) return st;
        }
        for (const auto* s : {"GetLastError", "SetLastError"}) {
            if (const auto st = fwd_k32("api-ms-win-core-errorhandling-l1-1-0.dll", s); !st) return st;
        }
        for (const auto* s : {"GetSystemTimeAsFileTime", "GetTickCount64"}) {
            if (const auto st = fwd_k32("api-ms-win-core-sysinfo-l1-1-0.dll", s); !st) return st;
        }
        for (const auto* s : {"malloc", "calloc", "realloc", "free"}) {
            if (const auto st = fwd_crt("api-ms-win-crt-heap-l1-1-0.dll", s); !st) return st;
        }

        // ADR-052: Opt-in host Windows d3d12.dll / dxgi.dll COM bridge for unmodified standard
        // Windows <d3d12.h> binaries (never enabled unless caller explicitly sets flag).
        if (impl_->deps.enable_host_d3d12_com_bridge) {
            if (const auto s = reg_kernel_pair("ExitProcess", &shim_ExitProcess); !s) return s;
            if (const auto s = fwd_k32("api-ms-win-core-processthreads-l1-1-0.dll", "ExitProcess"); !s) return s;
            if (const auto s = registry.register_typed("d3d12.dll", "D3D12CreateDevice", &shim_D3D12CreateDevice); !s) return s;
            // Windows SDK 10.0.22621.0 d3d12.lib imports D3D12CreateDevice by ordinal 101.
            if (const auto s = registry.register_typed_ordinal("d3d12.dll", 101u, &shim_D3D12CreateDevice); !s) return s;
            if (const auto s = registry.register_typed("d3d12.dll", "D3D12SerializeRootSignature", &shim_D3D12SerializeRootSignature); !s) return s;
            if (const auto s = registry.register_typed("d3d12.dll", "D3D12SerializeVersionedRootSignature", &shim_D3D12SerializeVersionedRootSignature); !s) return s;
            if (const auto s = registry.register_typed("d3d12.dll", "D3D12GetDebugInterface", &shim_D3D12GetDebugInterface); !s) return s;
            if (const auto s = registry.register_typed("dxgi.dll", "CreateDXGIFactory1", &shim_CreateDXGIFactory1); !s) return s;
            if (const auto s = registry.register_typed("dxgi.dll", "CreateDXGIFactory2", &shim_CreateDXGIFactory2); !s) return s;
        }
        return core::Status{};
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM registering Win32 shim symbols"));
    }
}

void Win32ShimContext::set_as_default_context() noexcept {
    g_default_shim_ctx.store(this, std::memory_order_release);
}

void Win32ShimContext::clear_default_context() noexcept {
    Win32ShimContext* expected = this;
    (void)g_default_shim_ctx.compare_exchange_strong(
        expected, nullptr, std::memory_order_acq_rel, std::memory_order_relaxed);
    if (t_active_shim_ctx == this) {
        t_active_shim_ctx = nullptr;
    }
}

Win32ShimMetrics Win32ShimContext::metrics() const noexcept {
    Win32ShimMetrics m{};
    if (!impl_) {
        return m;
    }
    m.heap_alloc_calls = impl_->heap_alloc_calls.load(std::memory_order_relaxed);
    m.heap_realloc_calls = impl_->heap_realloc_calls.load(std::memory_order_relaxed);
    m.heap_free_calls = impl_->heap_free_calls.load(std::memory_order_relaxed);
    m.heap_live_bytes = impl_->heap_live_bytes.load(std::memory_order_relaxed);
    m.virtual_alloc_calls = impl_->virtual_alloc_calls.load(std::memory_order_relaxed);
    m.virtual_free_calls = impl_->virtual_free_calls.load(std::memory_order_relaxed);
    m.virtual_live_bytes = impl_->virtual_live_bytes.load(std::memory_order_relaxed);
    m.sync_calls = impl_->sync_calls.load(std::memory_order_relaxed);
    m.tls_calls = impl_->tls_calls.load(std::memory_order_relaxed);
    m.file_open_calls = impl_->file_open_calls.load(std::memory_order_relaxed);
    m.file_read_calls = impl_->file_read_calls.load(std::memory_order_relaxed);
    m.file_write_calls = impl_->file_write_calls.load(std::memory_order_relaxed);
    m.file_rejected_escapes = impl_->file_rejected_escapes.load(std::memory_order_relaxed);
    m.xinput_calls = impl_->xinput_calls.load(std::memory_order_relaxed);
    m.clock_calls = impl_->clock_calls.load(std::memory_order_relaxed);
    m.d3d12_com_bridge_calls = impl_->d3d12_com_bridge_calls.load(std::memory_order_relaxed);
    return m;
}

void Win32ShimContext::shutdown() noexcept {
    if (impl_) {
        impl_->shutdown_internal();
    }
}

// ---------------------------------------------------------------------------------------------
// shim_internal: narrow interface for Subsystem 12 providers (see win32_shim_internal.hpp).
// ---------------------------------------------------------------------------------------------
namespace shim_internal {

void set_thread_active_context(Win32ShimContext* ctx) noexcept {
    t_active_shim_ctx = ctx;
    t_mirror_last_error =
        (ctx != nullptr && ctx->impl_raw() != nullptr && ctx->impl_raw()->deps.mirror_last_error_to_host);
}

Win32ShimContext* active_context() noexcept {
    return pz::exec::active_context();
}

void* heap_alloc(Win32ShimContext& ctx, std::size_t size, bool zero) noexcept {
    return (ctx.impl_raw() != nullptr) ? ctx.impl_raw()->heap_alloc_impl(size, zero) : nullptr;
}

bool heap_free(Win32ShimContext& ctx, void* p) noexcept {
    if (p == nullptr) {
        return true;
    }
    if (ctx.impl_raw() == nullptr || !heap_block_size(ctx, p).has_value()) {
        return false;
    }
    return ctx.impl_raw()->heap_free_impl(p);
}

std::optional<std::size_t> heap_block_size(Win32ShimContext& ctx, const void* p) noexcept {
    if (p == nullptr || ctx.impl_raw() == nullptr) {
        return std::nullopt;
    }
    std::unique_lock lock{ctx.impl_raw()->mutex};
    const auto it = ctx.impl_raw()->heap_blocks.find(reinterpret_cast<std::uintptr_t>(p));
    if (it == ctx.impl_raw()->heap_blocks.end()) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(it->second.requested_size);
}

void* heap_realloc(Win32ShimContext& ctx, void* p, std::size_t new_size) noexcept {
    return (ctx.impl_raw() != nullptr) ? ctx.impl_raw()->heap_realloc_impl(p, new_size, false) : nullptr;
}

core::Result<void*> open_asset_handle(Win32ShimContext& ctx, std::string_view relative_utf8_path) noexcept {
    Win32ShimContext::Impl* const impl = ctx.impl_raw();
    if (impl == nullptr || impl->deps.asset_fs == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "shim context has no asset file system"));
    }
    impl->file_open_calls.fetch_add(1ULL, std::memory_order_relaxed);
    auto f_res = impl->deps.asset_fs->open_file_read_only(relative_utf8_path);
    if (!f_res.has_value()) {
        if (f_res.error().category == core::ErrorCategory::PermissionDenied) {
            impl->file_rejected_escapes.fetch_add(1ULL, std::memory_order_relaxed);
        }
        return std::unexpected(f_res.error());
    }
    try {
        std::unique_lock lock{impl->mutex};
        const std::uint64_t sid = impl->next_shim_handle++;
        impl->handles.emplace(
            sid,
            Win32ShimContext::Impl::ShimHandleRecord{
                .kind = Win32ShimContext::Impl::ShimHandleKind::AssetFile,
                .asset_file = std::move(f_res.value()),
                .file_cursor = 0,
                .writable = false,
            });
        return reinterpret_cast<void*>(static_cast<std::uintptr_t>(sid));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "out of memory registering shim asset handle"));
    }
}

bool is_file_handle(Win32ShimContext& ctx, const void* h) noexcept {
    if (ctx.impl_raw() == nullptr) {
        return false;
    }
    std::unique_lock lock{ctx.impl_raw()->mutex};
    const auto it = ctx.impl_raw()->handles.find(reinterpret_cast<std::uintptr_t>(h));
    return it != ctx.impl_raw()->handles.end() &&
           (it->second.kind == Win32ShimContext::Impl::ShimHandleKind::AssetFile ||
            it->second.kind == Win32ShimContext::Impl::ShimHandleKind::SaveFile);
}

void* host_event_for(Win32ShimContext& ctx, const void* h) noexcept {
    if (ctx.impl_raw() == nullptr) {
        return nullptr;
    }
    std::unique_lock lock{ctx.impl_raw()->mutex};
    const auto it = ctx.impl_raw()->handles.find(reinterpret_cast<std::uintptr_t>(h));
    if (it != ctx.impl_raw()->handles.end() &&
        it->second.kind == Win32ShimContext::Impl::ShimHandleKind::HostBridgeEvent) {
        return it->second.host_event_handle;
    }
    return nullptr;
}

std::size_t open_handle_count(Win32ShimContext& ctx) noexcept {
    if (ctx.impl_raw() == nullptr) {
        return 0u;
    }
    std::unique_lock lock{ctx.impl_raw()->mutex};
    return ctx.impl_raw()->handles.size();
}

void set_guest_last_error(std::uint32_t code) noexcept {
    t_guest_last_error = static_cast<DWORD>(code);
}

}  // namespace shim_internal

}  // namespace pz::exec
