// SPDX-License-Identifier: GPL-3.0-or-later
// ADR-063 / ADR-064: xmem.dll - the console's title-facing memory calls.
//
// Adapted from ReVIctory (GPL-3.0-or-later, commit 22c60db, crates/victory-hle/src/modules/xmem.rs):
// which calls a title makes and what their arguments carry - the console's additions to the host's
// allocation types (0x20000000 2 MiB pages; with 0x00400000 as well, 64 KiB pages), its additions to the
// protection (0x200 uncached and 0x400 write-combined as the CPU reaches the memory, 0x800..0x10000 GPU
// access, 0x20000 coherent), the XMem flags (bits 0-1 the memory type, bit 2 an address below 4 GiB,
// bits 12-14 the highest address bit as 47 - field, none meaning 40 bits), the XMemAlloc attributes
// (log2 of the alignment in 5 bits at bit 24, bit 33 an address below 4 GiB), the allocation hooks a
// title exports as __XMemAllocationHooks__, the layouts of the query and working-set structures, and the
// title-memory figures of the two consoles (title_memory()).
//
// What this runtime does with them (its own, not ReVIctory's):
// - Virtual memory is the guest's own: every reservation and commit goes through the guest's kernel32
//   VirtualAlloc (src/abi/core/private_win32.cpp), so it is a tracked guest reservation charged against
//   the guest's virtual-memory limit, which the guest's VirtualFree releases, with the same refusals
//   (executable protections, memory the guest did not reserve). The console's address constraints are
//   honoured by choosing a free stretch of host address space inside them, at the alignment of the page
//   size, and reserving exactly there (a stretch taken meanwhile by another thread is looked for again).
//   The console bits are taken off the host call: page size -> alignment; the CPU caching bits and the
//   GPU access bits change nothing on the host (the host GPU reaches title memory through this runtime's
//   copies); they are kept with the region and XMemVirtualQuery reports the flags.
// - A reservation of 64 KiB pages without a commit is one that takes physical pages later
//   (XMemMapPhysicalPages). Physical pages and those reservations are the guest's own too
//   (src/abi/core/guest_physical_memory.hpp, private_win32.cpp; adapted from the same file of ReVIctory:
//   pages are slices of pagefile-backed sections mapped as views in place of host placeholders, so a page
//   mapped at two addresses is one memory), charged against the guest's limit and released at guest exit.
//   Their pages are mapped with the reservation's protection, PAGE_READWRITE or PAGE_READONLY; another one,
//   a reservation in place of part of a split one (MEM_REPLACE_PLACEHOLDER) and other allocation-type bits
//   fail with ERROR_NOT_SUPPORTED and are recorded as gaps. XMemMapPhysicalPagesScatter maps one page at
//   each address it is given, every address and page checked before anything changes.
// - XMemAllocDefault serves blocks from the host process heap (with the requested alignment) and
//   32-bit blocks from XMemVirtualAlloc; blocks the title leaves are freed at guest exit.
// - XMemGetWorkingSetStatistics reports the title-accessible budget of the configured console profile
//   (console.profile; ADR-033 decimal GB) as the title limit, less what the title transferred to the
//   system, and the process's private commit (the runtime's own memory included) as its use.

#include "console_memory.hpp"

#include "../core/guest_physical_memory.hpp"

#include <windows.h>

#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <utility>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/exec/host_imports.hpp"
#include "pz/exec/win32_shim_internal.hpp"
#include "pz/memory/memory_budget.hpp"

namespace pz::abi::console_memory {

namespace {

constexpr std::string_view kSubsystem = "pz.abi.console";
constexpr std::size_t kMaxGaps = 64u;

constexpr std::uintptr_t kMiB = std::uintptr_t{1} << 20u;
constexpr std::uintptr_t kGranule = 0x10000u;  // host allocation granularity; console 64 KiB page
constexpr std::uintptr_t kHostPage = 0x1000u;

// Allocation-type additions (xmem.rs PAGES_2M, PAGES_64K_BIT).
constexpr DWORD kPages2M = 0x20000000u;
constexpr DWORD kPages64KBit = 0x00400000u;
constexpr DWORD kPages64K = kPages2M | kPages64KBit;
// The host's protection constants and PAGE_GUARD; everything above is a console addition.
constexpr DWORD kHostProtection = 0x1ffu;
// XMem flags (xmem.rs GRAPHICS, ADDRESS_32BIT).
constexpr std::uint64_t kGraphics = 3u;
constexpr std::uint64_t kAddress32 = 4u;
// XMemAlloc attributes (xmem.rs ALIGNMENT_SHIFT, ALLOC_32BIT).
constexpr unsigned kAlignmentShift = 24u;
constexpr std::uint64_t kAlloc32 = std::uint64_t{1} << 33u;
// XMemTransferMemory kinds: title -> system is the only one without tools memory.
constexpr std::uint32_t kTitleToSystem = 0u;

// xmem.rs BasicInformation: MEMORY_BASIC_INFORMATION, then the XMem flags and tag.
struct BasicInformation {
    MEMORY_BASIC_INFORMATION host;
    std::uint64_t flags;
    std::uint32_t tag_code;
    std::uint8_t tag[4];
};
static_assert(sizeof(MEMORY_BASIC_INFORMATION) == 0x30);
static_assert(offsetof(BasicInformation, flags) == 0x30);
static_assert(sizeof(BasicInformation) == 0x40);

// xmem.rs WorkingSet.
struct WorkingSet {
    std::uint64_t title_limit;
    std::uint64_t title_used;
    std::uint64_t tools_limit;
    std::uint64_t tools_used;
    std::uint32_t stack_used;
    std::uint32_t physical_pages;
    std::uint64_t gpu_optimal_limit;
    std::uint64_t gpu_optimal_used;
    std::uint64_t tools_gpu_optimal_limit;
    std::uint64_t tools_gpu_optimal_used;
    std::uint32_t kernel_pool_used;
    std::uint32_t kernel_pool_limit;
};
static_assert(offsetof(WorkingSet, gpu_optimal_limit) == 0x28);
static_assert(sizeof(WorkingSet) == 0x50);

using VirtualAllocFn = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
using VirtualFreeFn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD);
using VirtualQueryFn = SIZE_T(WINAPI*)(LPCVOID, PMEMORY_BASIC_INFORMATION, SIZE_T);
using GetModuleHandleWFn = HMODULE(WINAPI*)(LPCWSTR);
using AllocHook = void*(WINAPI*)(SIZE_T, std::uint64_t);
using FreeHook = void(WINAPI*)(void*, std::uint64_t);

void set_error(DWORD e) noexcept {
    exec::shim_internal::set_guest_last_error(e);
    ::SetLastError(e);
}

}  // namespace

struct ConsoleMemory::Impl {
    exec::HostImportRegistry* registry{nullptr};
    TitleMemory figures{};

    mutable std::mutex mu;  // guards everything below; never held while calling guest code
    MemoryStats stats{};
    std::vector<std::string> gaps;
    bool kernel_looked_up{false};
    VirtualAllocFn virtual_alloc{nullptr};
    VirtualFreeFn virtual_free{nullptr};
    VirtualQueryFn virtual_query{nullptr};
    GetModuleHandleWFn get_module_handle{nullptr};
    // The guest's physical pages (private_win32.cpp), when the private runtime serves them.
    guest_physical_memory::ReserveFn phys_reserve{nullptr};
    guest_physical_memory::AllocateFn phys_allocate{nullptr};
    guest_physical_memory::FreeFn phys_free{nullptr};
    guest_physical_memory::MapFn phys_map{nullptr};
    guest_physical_memory::MapScatterFn phys_map_scatter{nullptr};
    bool hooks_looked_up{false};
    AllocHook alloc_hook{nullptr};
    FreeHook free_hook{nullptr};
    // XMemVirtualAlloc reservations: allocation base -> the XMem flags they were asked with.
    std::map<std::uintptr_t, std::uint64_t> regions;
    // XMemAllocDefault heap blocks: the pointer handed out -> the host heap block it lies in.
    std::map<std::uintptr_t, void*> blocks;
    std::uint64_t transferred{0};  // standard title memory handed to the system (XMemTransferMemory)
};

namespace {

using Impl = ConsoleMemory::Impl;

std::atomic<Impl*> g_active{nullptr};

Impl* active() noexcept {
    return g_active.load(std::memory_order_acquire);
}

// Records `text` once and counts the call; also reported to the compatibility diagnostics.
void record_gap(Impl& im, const char* call, const char* what) noexcept {
    try {
        char text[256]{};
        (void)std::snprintf(text, sizeof(text), "xmem.dll %s: %s is not implemented", call, what);
        bool fresh = false;
        {
            std::lock_guard lk{im.mu};
            ++im.stats.method_gap_calls;
            if (im.gaps.size() < kMaxGaps && std::find(im.gaps.begin(), im.gaps.end(), text) == im.gaps.end()) {
                im.gaps.emplace_back(text);
                fresh = true;
            }
        }
        if (fresh) {
            core::CompatibilityDiagnostics::instance().record(core::DiagnosticCategory::UnresolvedImportSymbol,
                                                              core::ErrorCategory::UnsupportedFeature, kSubsystem,
                                                              std::string{text});
        }
    } catch (...) {
    }
}

// The guest's own kernel32 memory calls (the bindings the guest's imports get).
void look_up_kernel_locked(Impl& im) noexcept {
    if (im.kernel_looked_up) {
        return;
    }
    im.kernel_looked_up = true;
    if (im.registry == nullptr) {
        return;
    }
    const auto get = [&](std::string_view name) noexcept -> void* {
        if (auto a = im.registry->resolve("kernel32.dll", name); a.has_value()) {
            return a->as_ptr();
        }
        return nullptr;
    };
    im.virtual_alloc = reinterpret_cast<VirtualAllocFn>(get("VirtualAlloc"));
    im.virtual_free = reinterpret_cast<VirtualFreeFn>(get("VirtualFree"));
    im.virtual_query = reinterpret_cast<VirtualQueryFn>(get("VirtualQuery"));
    im.get_module_handle = reinterpret_cast<GetModuleHandleWFn>(get("GetModuleHandleW"));
    namespace gpm = guest_physical_memory;
    const auto phys = [&](std::string_view name) noexcept -> void* {
        if (auto a = im.registry->resolve(gpm::kModule, name); a.has_value()) {
            return a->as_ptr();
        }
        return nullptr;
    };
    im.phys_reserve = reinterpret_cast<gpm::ReserveFn>(phys(gpm::kReserve));
    im.phys_allocate = reinterpret_cast<gpm::AllocateFn>(phys(gpm::kAllocate));
    im.phys_free = reinterpret_cast<gpm::FreeFn>(phys(gpm::kFree));
    im.phys_map = reinterpret_cast<gpm::MapFn>(phys(gpm::kMap));
    im.phys_map_scatter = reinterpret_cast<gpm::MapScatterFn>(phys(gpm::kMapScatter));
}

struct Kernel {
    VirtualAllocFn virtual_alloc;
    VirtualFreeFn virtual_free;
    VirtualQueryFn virtual_query;
    GetModuleHandleWFn get_module_handle;
    guest_physical_memory::ReserveFn phys_reserve;
    guest_physical_memory::AllocateFn phys_allocate;
    guest_physical_memory::FreeFn phys_free;
    guest_physical_memory::MapFn phys_map;
    guest_physical_memory::MapScatterFn phys_map_scatter;
};

Kernel kernel(Impl& im) noexcept {
    std::lock_guard lk{im.mu};
    look_up_kernel_locked(im);
    return Kernel{im.virtual_alloc, im.virtual_free, im.virtual_query, im.get_module_handle,
                  im.phys_reserve, im.phys_allocate, im.phys_free, im.phys_map, im.phys_map_scatter};
}

// The address of the export `name` of the mapped image at `base` (0: none, a forwarder, or a malformed
// image). Reads only inside the image's SizeOfImage.
std::uintptr_t image_export(std::uintptr_t base, std::string_view name) noexcept {
    if (base == 0u) {
        return 0u;
    }
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return 0u;
    }
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<std::uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXPORT) {
        return 0u;
    }
    const std::uint64_t image = nt->OptionalHeader.SizeOfImage;
    const IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    const auto inside = [image](std::uint64_t rva, std::uint64_t len) noexcept { return rva <= image && len <= image - rva; };
    if (dir.VirtualAddress == 0u || dir.Size < sizeof(IMAGE_EXPORT_DIRECTORY) || !inside(dir.VirtualAddress, dir.Size)) {
        return 0u;
    }
    const auto* const ed = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    if (!inside(ed->AddressOfNames, std::uint64_t{ed->NumberOfNames} * 4u) ||
        !inside(ed->AddressOfNameOrdinals, std::uint64_t{ed->NumberOfNames} * 2u) ||
        !inside(ed->AddressOfFunctions, std::uint64_t{ed->NumberOfFunctions} * 4u)) {
        return 0u;
    }
    const auto* const names = reinterpret_cast<const std::uint32_t*>(base + ed->AddressOfNames);
    const auto* const ordinals = reinterpret_cast<const std::uint16_t*>(base + ed->AddressOfNameOrdinals);
    const auto* const functions = reinterpret_cast<const std::uint32_t*>(base + ed->AddressOfFunctions);
    for (std::uint32_t i = 0; i < ed->NumberOfNames; ++i) {
        if (!inside(names[i], name.size() + 1u)) {
            continue;
        }
        const char* const n = reinterpret_cast<const char*>(base + names[i]);
        if (std::memcmp(n, name.data(), name.size()) != 0 || n[name.size()] != '\0') {
            continue;
        }
        if (ordinals[i] >= ed->NumberOfFunctions) {
            return 0u;
        }
        const std::uint32_t rva = functions[ordinals[i]];
        if (rva == 0u || rva >= image || (rva >= dir.VirtualAddress && rva - dir.VirtualAddress < dir.Size)) {
            return 0u;  // none, outside the image, or a forwarder string
        }
        return base + rva;
    }
    return 0u;
}

// xmem.rs `hooks`: the title's exe may export __XMemAllocationHooks__, two routine pointers that
// XMemAlloc and XMemFree call (the ...Default exports do not). Looked up once, on a guest thread.
std::pair<AllocHook, FreeHook> hooks(Impl& im) noexcept {
    GetModuleHandleWFn get_module_handle = nullptr;
    {
        std::lock_guard lk{im.mu};
        if (im.hooks_looked_up) {
            return {im.alloc_hook, im.free_hook};
        }
        look_up_kernel_locked(im);
        get_module_handle = im.get_module_handle;
    }
    std::uintptr_t at = 0u;
    if (get_module_handle != nullptr) {
        at = image_export(reinterpret_cast<std::uintptr_t>(get_module_handle(nullptr)), "__XMemAllocationHooks__");
    }
    void* routines[2]{};
    if (at != 0u) {
        std::memcpy(routines, reinterpret_cast<const void*>(at), sizeof(routines));
    }
    std::lock_guard lk{im.mu};
    if (!im.hooks_looked_up) {
        im.hooks_looked_up = true;
        im.alloc_hook = reinterpret_cast<AllocHook>(routines[0]);
        im.free_hook = reinterpret_cast<FreeHook>(routines[1]);
    }
    return {im.alloc_hook, im.free_hook};
}

// xmem.rs `address_range`: the lowest and highest address the XMem flags allow.
std::pair<std::uintptr_t, std::uintptr_t> address_range(std::uint64_t flags) noexcept {
    if ((flags & kAddress32) != 0u) {
        return {0u, 0xFFFFFFFFu};
    }
    const std::uint64_t field = (flags >> 12u) & 7u;
    const unsigned bits = field == 0u ? 40u : static_cast<unsigned>(47u - field);
    return {std::uintptr_t{1} << 32u, (std::uintptr_t{1} << bits) - 1u};
}

// The lowest free stretch of host address space of `size` bytes inside [lo, hi] starting at a multiple
// of `align` (0: none). A snapshot: another thread may take it before it is reserved.
std::uintptr_t free_stretch(std::uintptr_t lo, std::uintptr_t hi, std::size_t size, std::uintptr_t align) noexcept {
    if (size == 0u || size > ~std::uintptr_t{0} - kHostPage) {
        return 0u;
    }
    const std::uintptr_t need = (size + kHostPage - 1u) & ~(kHostPage - 1u);
    std::uintptr_t cur = std::max(lo, kGranule);
    while (cur <= hi) {
        MEMORY_BASIC_INFORMATION q{};
        if (::VirtualQuery(reinterpret_cast<const void*>(cur), &q, sizeof(q)) < sizeof(q) || q.RegionSize == 0u) {
            return 0u;  // past the highest user address
        }
        const auto start = reinterpret_cast<std::uintptr_t>(q.BaseAddress);
        const std::uintptr_t end = start + q.RegionSize;
        if (q.State == MEM_FREE) {
            const std::uintptr_t from = std::max(cur, start);
            if (from <= ~std::uintptr_t{0} - (align - 1u)) {
                const std::uintptr_t at = (from + align - 1u) & ~(align - 1u);
                if (at >= from && at < end && need <= end - at && need - 1u <= hi - at) {
                    return at;
                }
            }
        }
        if (end <= cur) {
            return 0u;
        }
        cur = end;
    }
    return 0u;
}

void note_region(Impl& im, void* at, std::uint64_t flags) noexcept {
    MEMORY_BASIC_INFORMATION q{};
    if (::VirtualQuery(at, &q, sizeof(q)) < sizeof(q) || q.AllocationBase == nullptr) {
        return;
    }
    try {
        std::lock_guard lk{im.mu};
        im.regions[reinterpret_cast<std::uintptr_t>(q.AllocationBase)] = flags;
    } catch (...) {
    }
}

void count(Impl& im, std::uint64_t MemoryStats::* field) noexcept {
    std::lock_guard lk{im.mu};
    ++(im.stats.*field);
}

void* refuse_virtual(Impl& im, const char* what) noexcept {
    record_gap(im, "XMemVirtualAlloc", what);
    count(im, &MemoryStats::virtual_refused);
    set_error(ERROR_NOT_SUPPORTED);
    return nullptr;
}

// XMemVirtualAlloc of 64 KiB pages without a commit: a reservation that takes physical pages later
// (XMemMapPhysicalPages), the guest's own (guest_physical_memory.hpp), at the title's address or at a free
// stretch the XMem flags allow.
void* physical_reservation(Impl& im, const Kernel& k, void* base, SIZE_T size, DWORD kind, std::uint64_t flags,
                           DWORD protect) noexcept {
    if (k.phys_reserve == nullptr) {
        return refuse_virtual(im, "a reservation of 64 KiB pages for physical pages without the guest's physical "
                                  "pages (not the private runtime)");
    }
    if ((kind & MEM_REPLACE_PLACEHOLDER) != 0u) {
        return refuse_virtual(im, "a reservation of 64 KiB pages in place of part of a split one "
                                  "(MEM_REPLACE_PLACEHOLDER)");
    }
    if ((kind & ~(kPages64K | MEM_RESERVE | MEM_TOP_DOWN)) != 0u) {
        return refuse_virtual(im, "a reservation of 64 KiB pages with other allocation-type bits");
    }
    const DWORD host_protect = protect & kHostProtection;
    if (host_protect != PAGE_READWRITE && host_protect != PAGE_READONLY) {
        return refuse_virtual(im, "a reservation of 64 KiB pages whose pages are neither PAGE_READWRITE nor "
                                  "PAGE_READONLY");
    }
    void* at = nullptr;
    if (base != nullptr) {
        at = k.phys_reserve(base, size, host_protect);
    } else {
        const auto [lo, hi] = address_range(flags);
        for (int attempt = 0; attempt < 8 && at == nullptr; ++attempt) {
            const std::uintptr_t where = free_stretch(lo, hi, size, kGranule);
            if (where == 0u) {
                set_error(size == 0u ? ERROR_INVALID_PARAMETER : ERROR_NOT_ENOUGH_MEMORY);
                break;
            }
            at = k.phys_reserve(reinterpret_cast<void*>(where), size, host_protect);
            if (at == nullptr && ::GetLastError() != ERROR_INVALID_ADDRESS) {
                break;  // the guest's own refusal (its limit, the arguments)
            }
        }
    }
    if (at == nullptr) {
        count(im, &MemoryStats::virtual_refused);
        return nullptr;
    }
    note_region(im, at, flags);
    count(im, &MemoryStats::virtual_allocations);
    return at;
}

// ---- xmem.dll ------------------------------------------------------------------------------------------

void* WINAPI x_XMemVirtualAlloc(void* base, SIZE_T size, DWORD kind, std::uint64_t flags, DWORD protect) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        set_error(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    const DWORD pages = kind & kPages64K;
    if (pages == kPages64KBit) {
        // The 64 KiB bit alone is the host's MEM_PHYSICAL (AWE), which the console does not give a title.
        record_gap(*im, "XMemVirtualAlloc", "the allocation type 0x00400000 without 0x20000000 (host AWE memory)");
        count(*im, &MemoryStats::virtual_refused);
        set_error(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    const Kernel k = kernel(*im);
    if (pages == kPages64K && (kind & MEM_COMMIT) == 0u) {
        return physical_reservation(*im, k, base, size, kind, flags, protect);
    }
    if (k.virtual_alloc == nullptr) {
        record_gap(*im, "XMemVirtualAlloc", "virtual memory without the guest's kernel32 VirtualAlloc");
        count(*im, &MemoryStats::virtual_refused);
        set_error(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    DWORD host_kind = kind & ~kPages64K;
    DWORD host_protect = protect & kHostProtection;
    if (host_protect == 0u) {
        host_protect = PAGE_NOACCESS;
    }
    if (base == nullptr) {
        host_kind |= MEM_RESERVE;
    }
    if ((host_kind & MEM_RESERVE) != 0u) {
        // Every reservation is write-watched, so a host-side copy of title memory can learn which pages the title
        // wrote (GuestProcessServices::harvest_guest_written_pages); the title sees no difference.
        host_kind |= MEM_WRITE_WATCH;
    }
    void* at = nullptr;
    if (base != nullptr) {
        // At the title's address: inside one of its reservations, or a new one there.
        at = k.virtual_alloc(base, size, host_kind, host_protect);
    } else {
        const auto [lo, hi] = address_range(flags);
        const std::uintptr_t align = pages == kPages2M ? 2u * kMiB : kGranule;
        for (int attempt = 0; attempt < 8 && at == nullptr; ++attempt) {
            const std::uintptr_t where = free_stretch(lo, hi, size, align);
            if (where == 0u) {
                set_error(size == 0u ? ERROR_INVALID_PARAMETER : ERROR_NOT_ENOUGH_MEMORY);
                break;
            }
            at = k.virtual_alloc(reinterpret_cast<void*>(where), size, host_kind, host_protect);
            if (at == nullptr && ::GetLastError() != ERROR_INVALID_ADDRESS) {
                break;  // the guest's own refusal (its limit, the protection, the arguments)
            }
        }
    }
    if (at == nullptr) {
        count(*im, &MemoryStats::virtual_refused);
        return nullptr;
    }
    if ((host_kind & MEM_RESERVE) != 0u) {
        note_region(*im, at, flags);
    }
    count(*im, &MemoryStats::virtual_allocations);
    return at;
}

BOOL WINAPI x_XMemVirtualQuery(HANDLE process, const void* address, BasicInformation* out) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        set_error(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    if (process != ::GetCurrentProcess()) {
        record_gap(*im, "XMemVirtualQuery", "a query of another process");
        set_error(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    const Kernel k = kernel(*im);
    if (k.virtual_query == nullptr) {
        record_gap(*im, "XMemVirtualQuery", "a query without the guest's kernel32 VirtualQuery");
        set_error(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    if (out == nullptr) {
        set_error(ERROR_NOACCESS);
        return FALSE;
    }
    if (k.virtual_query(address, &out->host, sizeof(out->host)) < sizeof(out->host)) {
        return FALSE;  // the guest's VirtualQuery set the error
    }
    std::uint64_t flags = 0u;
    if (out->host.State != MEM_FREE) {
        std::lock_guard lk{im->mu};
        if (const auto it = im->regions.find(reinterpret_cast<std::uintptr_t>(out->host.AllocationBase));
            it != im->regions.end()) {
            flags = it->second;
        }
    }
    out->flags = flags;
    out->tag_code = 0u;
    std::memset(out->tag, 0, sizeof(out->tag));
    return TRUE;
}

void* WINAPI x_XMemAllocDefault(SIZE_T size, std::uint64_t attributes) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        return nullptr;
    }
    if ((attributes & kAlloc32) != 0u) {
        void* const at = x_XMemVirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, kGraphics | kAddress32, PAGE_READWRITE);
        if (at != nullptr) {
            count(*im, &MemoryStats::blocks_allocated);
        }
        return at;
    }
    // At least 16: the alignment leaves room for nothing else here, but keeps blocks 16-byte aligned.
    const unsigned shift = std::max(static_cast<unsigned>((attributes >> kAlignmentShift) & 0x1fu), 4u);
    const std::size_t align = std::size_t{1} << shift;
    if (size > ~std::size_t{0} - align) {
        return nullptr;
    }
    void* const raw = ::HeapAlloc(::GetProcessHeap(), 0u, size + align);
    if (raw == nullptr) {
        return nullptr;
    }
    const std::uintptr_t user = (reinterpret_cast<std::uintptr_t>(raw) + align - 1u) & ~(align - 1u);
    try {
        std::lock_guard lk{im->mu};
        im->blocks.emplace(user, raw);
        ++im->stats.blocks_allocated;
        ++im->stats.blocks_open;
    } catch (...) {
        (void)::HeapFree(::GetProcessHeap(), 0u, raw);
        return nullptr;
    }
    return reinterpret_cast<void*>(user);
}

void WINAPI x_XMemFreeDefault(void* address, std::uint64_t attributes) noexcept {
    Impl* const im = active();
    if (im == nullptr || address == nullptr) {
        return;
    }
    if ((attributes & kAlloc32) != 0u) {
        const Kernel k = kernel(*im);
        if (k.virtual_free != nullptr) {
            (void)k.virtual_free(address, 0u, MEM_RELEASE);
        }
        return;
    }
    void* raw = nullptr;
    {
        std::lock_guard lk{im->mu};
        if (const auto it = im->blocks.find(reinterpret_cast<std::uintptr_t>(address)); it != im->blocks.end()) {
            raw = it->second;
            im->blocks.erase(it);
            --im->stats.blocks_open;
        }
    }
    if (raw == nullptr) {
        // Not a block of XMemAllocDefault: freeing it would corrupt the host heap.
        record_gap(*im, "XMemFreeDefault", "freeing memory XMemAllocDefault did not hand out (or with other attributes)");
        return;
    }
    (void)::HeapFree(::GetProcessHeap(), 0u, raw);
}

void* WINAPI x_XMemAlloc(SIZE_T size, std::uint64_t attributes) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        return nullptr;
    }
    if (const AllocHook hook = hooks(*im).first; hook != nullptr) {
        count(*im, &MemoryStats::allocation_hook_calls);
        return hook(size, attributes);
    }
    return x_XMemAllocDefault(size, attributes);
}

void WINAPI x_XMemFree(void* address, std::uint64_t attributes) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        return;
    }
    if (const FreeHook hook = hooks(*im).second; hook != nullptr) {
        count(*im, &MemoryStats::allocation_hook_calls);
        hook(address, attributes);
        return;
    }
    x_XMemFreeDefault(address, attributes);
}

// A retail console has no tools memory.
BOOL WINAPI x_XMemIsToolsMemAvailable() noexcept {
    return FALSE;
}

BOOL WINAPI x_XMemGetWorkingSetStatistics(std::uint32_t /*which*/, WorkingSet* out) noexcept {
    Impl* const im = active();
    if (im == nullptr || out == nullptr) {
        set_error(im == nullptr ? ERROR_NOT_SUPPORTED : ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    PROCESS_MEMORY_COUNTERS counters{};
    counters.cb = sizeof(counters);
    (void)::K32GetProcessMemoryInfo(::GetCurrentProcess(), &counters, counters.cb);
    WorkingSet ws{};
    {
        std::lock_guard lk{im->mu};
        ws.title_limit = im->figures.title_limit - im->transferred;
        ++im->stats.working_set_queries;
    }
    ws.title_used = counters.PagefileUsage;
    ws.gpu_optimal_limit = im->figures.gpu_optimal_limit;
    std::memcpy(out, &ws, sizeof(ws));
    return TRUE;
}

// xmem.rs XMemTransferMemory: standard title memory (in 2 MiB pages) handed to the system; the other
// transfers involve tools memory, which a retail console has none of.
BOOL WINAPI x_XMemTransferMemory(std::uint32_t kind, SIZE_T size) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        return FALSE;
    }
    if (size == 0u) {
        return TRUE;
    }
    if (kind != kTitleToSystem || size > ~std::size_t{0} - (2u * kMiB - 1u)) {
        return FALSE;
    }
    const std::uint64_t moved = (size + 2u * kMiB - 1u) & ~std::uint64_t{2u * kMiB - 1u};
    std::lock_guard lk{im->mu};
    const std::uint64_t standard = im->figures.title_limit - im->figures.gpu_optimal_limit;
    if (moved > standard - im->transferred) {
        return FALSE;
    }
    im->transferred += moved;
    return TRUE;
}

// ---- physical pages (the guest's own: guest_physical_memory.hpp) ----------------------------------------
// xmem.rs: XMemAllocatePhysicalPages takes the count in and out (all or nothing) and writes the page
// numbers; XMemMapPhysicalPages maps n pages at an address in place of what is mapped there (null pages:
// unmap) and returns the address. The title's arrays are copied before the guest's routines run.

// The title's `n` page numbers, copied (empty when `pages` is null or n is 0).
bool copy_pages(const SIZE_T* pages, SIZE_T n, std::vector<std::uint64_t>& out) noexcept {
    try {
        if (pages != nullptr && n != 0u) {
            out.assign(pages, pages + n);
        }
        return true;
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return false;
    }
}

BOOL WINAPI x_XMemAllocatePhysicalPages(std::uint64_t /*flags*/, SIZE_T* count_inout, SIZE_T* pages) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        set_error(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    const Kernel k = kernel(*im);
    if (k.phys_allocate == nullptr) {
        record_gap(*im, "XMemAllocatePhysicalPages", "allocating physical pages without the guest's physical pages "
                                                     "(not the private runtime)");
        if (count_inout != nullptr) {
            *count_inout = 0u;
        }
        set_error(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    if (count_inout == nullptr || pages == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::vector<std::uint64_t> numbers;
    try {
        numbers.resize(*count_inout);
    } catch (...) {
        *count_inout = 0u;
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    if (!k.phys_allocate(numbers.size(), numbers.data())) {
        *count_inout = 0u;
        return FALSE;
    }
    std::copy(numbers.begin(), numbers.end(), pages);
    return TRUE;
}

BOOL WINAPI x_XMemFreePhysicalPages(SIZE_T n, const SIZE_T* pages) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        set_error(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    const Kernel k = kernel(*im);
    if (k.phys_free == nullptr) {
        record_gap(*im, "XMemFreePhysicalPages", "freeing physical pages without the guest's physical pages (not the "
                                                 "private runtime)");
        set_error(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    if (pages == nullptr && n != 0u) {
        set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::vector<std::uint64_t> numbers;
    if (!copy_pages(pages, n, numbers)) {
        return FALSE;
    }
    return k.phys_free(numbers.size(), numbers.data()) ? TRUE : FALSE;
}

void* WINAPI x_XMemMapPhysicalPages(void* address, SIZE_T n, const SIZE_T* pages) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        set_error(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    const Kernel k = kernel(*im);
    if (k.phys_map == nullptr) {
        record_gap(*im, "XMemMapPhysicalPages", "mapping physical pages without the guest's physical pages (not the "
                                                "private runtime)");
        set_error(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    std::vector<std::uint64_t> numbers;
    if (!copy_pages(pages, n, numbers)) {
        return nullptr;
    }
    const bool ok = k.phys_map(reinterpret_cast<std::uintptr_t>(address), n, pages != nullptr ? numbers.data() : nullptr);
    return ok ? address : nullptr;
}

// xmem.rs: one page at each of `n` addresses; a null `pages`, or a page number 0, unmaps that address.
BOOL WINAPI x_XMemMapPhysicalPagesScatter(void* const* addresses, SIZE_T n, const SIZE_T* pages) noexcept {
    Impl* const im = active();
    if (im == nullptr) {
        set_error(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    const Kernel k = kernel(*im);
    if (k.phys_map_scatter == nullptr) {
        record_gap(*im, "XMemMapPhysicalPagesScatter", "mapping physical pages without the guest's physical pages (not "
                                                       "the private runtime)");
        set_error(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    if (n == 0u) {
        return TRUE;
    }
    if (addresses == nullptr) {
        set_error(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::vector<std::uintptr_t> at;
    std::vector<std::uint64_t> numbers;
    try {
        at.reserve(n);
        for (SIZE_T i = 0; i < n; ++i) {
            at.push_back(reinterpret_cast<std::uintptr_t>(addresses[i]));
        }
    } catch (...) {
        set_error(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    if (!copy_pages(pages, n, numbers)) {
        return FALSE;
    }
    return k.phys_map_scatter(at.data(), n, pages != nullptr ? numbers.data() : nullptr) ? TRUE : FALSE;
}

template <typename F>
std::uintptr_t fp(F f) noexcept {
    return reinterpret_cast<std::uintptr_t>(f);
}

}  // namespace

ConsoleMemory::ConsoleMemory(exec::HostImportRegistry* registry, core::TargetConsoleProfile profile)
    : impl_{std::make_unique<Impl>()} {
    impl_->registry = registry;
    impl_->figures = title_memory(profile);
}

ConsoleMemory::~ConsoleMemory() {
    Impl* expected = impl_.get();
    (void)g_active.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    // Blocks the title did not free end with it (its reservations are the guest's own and are released
    // with the guest).
    for (const auto& [user, raw] : impl_->blocks) {
        (void)user;
        (void)::HeapFree(::GetProcessHeap(), 0u, raw);
    }
}

bool ConsoleMemory::activate() noexcept {
    Impl* expected = nullptr;
    return g_active.compare_exchange_strong(expected, impl_.get(), std::memory_order_acq_rel);
}

MemoryStats ConsoleMemory::stats() const {
    std::lock_guard lk{impl_->mu};
    return impl_->stats;
}

std::vector<std::string> ConsoleMemory::gaps() const {
    std::lock_guard lk{impl_->mu};
    return impl_->gaps;
}

std::span<const MemoryExport> memory_exports() noexcept {
    static const MemoryExport kExports[] = {
        {"XMemAlloc", fp(&x_XMemAlloc)},
        {"XMemFree", fp(&x_XMemFree)},
        {"XMemAllocDefault", fp(&x_XMemAllocDefault)},
        {"XMemFreeDefault", fp(&x_XMemFreeDefault)},
        {"XMemIsToolsMemAvailable", fp(&x_XMemIsToolsMemAvailable)},
        {"XMemVirtualAlloc", fp(&x_XMemVirtualAlloc)},
        {"XMemVirtualQuery", fp(&x_XMemVirtualQuery)},
        {"XMemGetWorkingSetStatistics", fp(&x_XMemGetWorkingSetStatistics)},
        {"XMemTransferMemory", fp(&x_XMemTransferMemory)},
        {"XMemAllocatePhysicalPages", fp(&x_XMemAllocatePhysicalPages)},
        {"XMemFreePhysicalPages", fp(&x_XMemFreePhysicalPages)},
        {"XMemMapPhysicalPages", fp(&x_XMemMapPhysicalPages)},
        {"XMemMapPhysicalPagesScatter", fp(&x_XMemMapPhysicalPagesScatter)},
    };
    return kExports;
}

TitleMemory title_memory(core::TargetConsoleProfile profile) noexcept {
    if (profile == core::TargetConsoleProfile::SeriesS) {
        return TitleMemory{
            .title_limit = memory::MemoryBudgetConfig::series_s_pressure_profile().title_accessible_budget.value(),
            .gpu_optimal_limit = 0u,
        };
    }
    return TitleMemory{
        .title_limit = memory::MemoryBudgetConfig::series_x_pressure_profile().title_accessible_budget.value(),
        .gpu_optimal_limit = std::uint64_t{10} << 30u,
    };
}

}  // namespace pz::abi::console_memory
