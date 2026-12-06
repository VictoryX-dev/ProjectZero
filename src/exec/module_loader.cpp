// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/exec/module_loader.hpp"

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
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"
#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/scope.hpp"
#include "pz/exec/security_policy.hpp"

namespace pz::exec {

namespace {

constexpr std::uint32_t kTlsReasonProcessDetach = 0u;
constexpr std::uint32_t kTlsReasonProcessAttach = 1u;
constexpr std::uint32_t kTlsReasonThreadAttach = 2u;
constexpr std::uint32_t kTlsReasonThreadDetach = 3u;
constexpr std::size_t kMaxStaticTlsCallbacks = 64u;

// Globally unique monotonic module ID across all ModuleLoader instances so
// thread-local fast-path caches can never experience ABA across loader recreation.
std::atomic<std::uint64_t> g_global_module_id{1ULL};

struct MappedRegionPlan {
    std::string name{};
    std::uint64_t rva_offset{0};
    std::uint64_t mapped_size{0};
    std::uint64_t raw_file_offset{0};
    std::uint64_t raw_copy_size{0};
    platform::vm::PageAccess final_access{platform::vm::PageAccess::NoAccess};
    platform::vm::PageAccess backing_max_access{platform::vm::PageAccess::ReadWrite};
    bool enforce_wx{false};
    bool is_section{false};
    memory::PhysicalAllocationId backing_id{};
};

bool rva_is_covered_by_regions(
    const std::vector<MappedRegionPlan>& regions,
    std::uint64_t rva,
    std::uint64_t width) noexcept {
    for (const auto& r : regions) {
        if (rva >= r.rva_offset &&
            core::validate_subrange(r.mapped_size, rva - r.rva_offset, width).has_value()) {
            return true;
        }
    }
    return false;
}

const MappedRegionPlan* find_region_covering(
    const std::vector<MappedRegionPlan>& regions,
    std::uint64_t rva,
    std::uint64_t width) noexcept {
    for (const auto& r : regions) {
        if (rva >= r.rva_offset &&
            core::validate_subrange(r.mapped_size, rva - r.rva_offset, width).has_value()) {
            return &r;
        }
    }
    return nullptr;
}

struct AttachedTlsModule {
    ModuleLoader* loader{nullptr};
    ModuleHandle handle{};
    std::uint32_t slot_index{0};
    std::uint64_t generation{0};
};

struct ThreadFastTlsCache {
    struct SlotTag {
        const ModuleLoader* loader{nullptr};
        std::uint64_t module_id{0};
        std::uint64_t generation{0};
    };
    std::array<SlotTag, kStaticTlsDonorSlotCount> slots{};
    const ModuleLoader* last_non_tls_loader{nullptr};
    std::uint64_t last_non_tls_module_id{0};
};

// Zero-lock L1-resident thread-local fast cache (< 2 ns steady-state check).
thread_local ThreadFastTlsCache t_fast_tls_cache{};

struct ThreadFlsDetachList {
    std::vector<AttachedTlsModule> entries{};
};

// Process-lifetime leaky registry preventing UAF if a host OS thread exits via FLS
// concurrently with ~ModuleLoader(). Leaf lock only; never held across callbacks.
struct LiveLoaderRegistry {
    struct Entry {
        std::uint32_t active_fls_detaches{0};
        bool destroying{false};
    };

    std::mutex mutex{};
    std::condition_variable cv{};
    std::unordered_map<ModuleLoader*, Entry> loaders{};

    static LiveLoaderRegistry& instance() noexcept {
        static auto* reg = new LiveLoaderRegistry();
        return *reg;
    }

    void register_loader(ModuleLoader* loader) noexcept {
        std::scoped_lock lock(mutex);
        try {
            loaders.emplace(loader, Entry{});
        } catch (...) {
        }
    }

    void unregister_loader_and_drain(ModuleLoader* loader) noexcept {
        std::unique_lock lock(mutex);
        auto it = loaders.find(loader);
        if (it == loaders.end()) {
            return;
        }
        it->second.destroying = true;
        cv.wait(lock, [&]() noexcept {
            auto cur = loaders.find(loader);
            return cur == loaders.end() || cur->second.active_fls_detaches == 0u;
        });
        loaders.erase(loader);
    }

    [[nodiscard]] bool try_pin_for_fls(ModuleLoader* loader) noexcept {
        std::scoped_lock lock(mutex);
        auto it = loaders.find(loader);
        if (it == loaders.end() || it->second.destroying) {
            return false;
        }
        ++it->second.active_fls_detaches;
        return true;
    }

    void unpin_for_fls(ModuleLoader* loader) noexcept {
        std::unique_lock lock(mutex);
        auto it = loaders.find(loader);
        if (it == loaders.end()) {
            return;
        }
        if (it->second.active_fls_detaches > 0u) {
            --it->second.active_fls_detaches;
        }
        if (it->second.active_fls_detaches == 0u && it->second.destroying) {
            cv.notify_all();
        }
    }
};

std::once_flag g_fls_init_once{};
DWORD g_fls_index = FLS_OUT_OF_INDEXES;

thread_local const AttachedTlsModule* t_fls_pending_entry = nullptr;

void NTAPI on_thread_fls_destroy(PVOID data) noexcept {
    auto* list = static_cast<ThreadFlsDetachList*>(data);
    if (list == nullptr) {
        return;
    }

    auto& reg = LiveLoaderRegistry::instance();
    while (!list->entries.empty()) {
        const AttachedTlsModule entry = list->entries.back();
        list->entries.pop_back();
        if (entry.loader == nullptr) {
            continue;
        }
        if (reg.try_pin_for_fls(entry.loader)) {
            t_fls_pending_entry = &entry;
            entry.loader->notify_current_thread_exit();
            t_fls_pending_entry = nullptr;
            reg.unpin_for_fls(entry.loader);
        }
    }
    delete list;
}

DWORD get_or_alloc_fls_index() noexcept {
    std::call_once(g_fls_init_once, []() noexcept {
        g_fls_index = FlsAlloc(&on_thread_fls_destroy);
    });
    return g_fls_index;
}

ThreadFlsDetachList* get_or_create_thread_fls_list() noexcept {
    const DWORD idx = get_or_alloc_fls_index();
    if (idx == FLS_OUT_OF_INDEXES) {
        return nullptr;
    }
    auto* list = static_cast<ThreadFlsDetachList*>(FlsGetValue(idx));
    if (list != nullptr) {
        return list;
    }
    auto* created = new (std::nothrow) ThreadFlsDetachList{};
    if (created == nullptr) {
        return nullptr;
    }
    if (FlsSetValue(idx, created) == FALSE) {
        delete created;
        return nullptr;
    }
    return created;
}

// Lays out one thread's static-TLS block for a guest module inside its donor slot exactly as the
// Windows loader would (ADR-060 item 2): template bytes at offset 0, then SizeOfZeroFill zero
// bytes. Every remaining byte of the donor block [template + zero fill, slot_block_bytes) is zeroed
// as well, so code that addresses storage beyond its declared block can never observe bytes left in
// the slot by an earlier module (or by the donor's own template) on this thread. Returns false,
// writing nothing, if the module block does not fit the donor block.
[[nodiscard]] bool initialize_donor_block_memory(
    void* block_ptr,
    std::span<const std::byte> tls_template,
    std::uint32_t zero_fill_bytes,
    std::uint64_t slot_block_bytes) noexcept {
    const auto module_bytes =
        core::checked_add<std::uint64_t>(tls_template.size(), static_cast<std::uint64_t>(zero_fill_bytes));
    if (block_ptr == nullptr || !module_bytes.has_value() || module_bytes.value() > slot_block_bytes ||
        slot_block_bytes > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        return false;
    }
    auto* dst = static_cast<std::byte*>(block_ptr);
    if (!tls_template.empty()) {
        std::memcpy(dst, tls_template.data(), tls_template.size());
    }
    const std::size_t zero_from = tls_template.size();
    const std::size_t zero_bytes = static_cast<std::size_t>(slot_block_bytes) - zero_from;
    if (zero_bytes > 0u) {
        std::memset(dst + zero_from, 0, zero_bytes);
    }
    return true;
}

}  // namespace

ModuleExecutionLease::ModuleExecutionLease(
    ModuleLoader* loader,
    ModuleHandle handle,
    memory::VaPinGuard pin) noexcept
    : loader_(loader), handle_(handle), va_pin_(std::move(pin)) {}

ModuleExecutionLease::~ModuleExecutionLease() noexcept {
    release();
}

ModuleExecutionLease::ModuleExecutionLease(ModuleExecutionLease&& other) noexcept
    : loader_(std::exchange(other.loader_, nullptr)),
      handle_(std::exchange(other.handle_, ModuleHandle{})),
      va_pin_(std::move(other.va_pin_)) {}

ModuleExecutionLease& ModuleExecutionLease::operator=(ModuleExecutionLease&& other) noexcept {
    if (this != &other) {
        release();
        loader_ = std::exchange(other.loader_, nullptr);
        handle_ = std::exchange(other.handle_, ModuleHandle{});
        va_pin_ = std::move(other.va_pin_);
    }
    return *this;
}

void ModuleExecutionLease::release() noexcept {
    // Release VaPinGuard BEFORE decrementing active_execution_count so any concurrent
    // unload_module() that observes active_execution_count == 0 is guaranteed pin_count == 0!
    va_pin_.release();
    if (loader_ != nullptr && handle_.is_valid()) {
        loader_->release_execution_lease(handle_);
    }
    loader_ = nullptr;
    handle_ = ModuleHandle{};
}

ModuleLoader::ModuleLoader(
    memory::GuestVaManager& va_mgr,
    memory::PhysicalMemoryManager& phys_mgr,
    UnwindRegistry& unwind_registry) noexcept
    : va_mgr_(va_mgr), phys_mgr_(phys_mgr), unwind_registry_(unwind_registry) {
    LiveLoaderRegistry::instance().register_loader(this);
}

ModuleLoader::~ModuleLoader() noexcept {
    LiveLoaderRegistry::instance().unregister_loader_and_drain(this);

    std::vector<LoadedModuleRecord> leftovers;
    {
        std::scoped_lock lock(mutex_);
        leftovers.reserve(modules_.size());
        for (auto& [key, rec] : modules_) {
            (void)key;
            leftovers.push_back(std::move(rec));
        }
        modules_.clear();
    }
    for (auto& rec : leftovers) {
        if (rec.has_static_tls && !rec.tls_callbacks.empty() && rec.va_handle.is_valid() &&
            !rec.defer_process_tls_callbacks) {
            void* const dll_base = rec.actual_host_base.as_ptr();
            // Table order, as the Windows loader does for every notification (measured).
            for (void* cb : rec.tls_callbacks) {
                (void)StaticTlsSlotBank::invoke_callback_seh_guarded(
                    cb, dll_base, kTlsReasonProcessDetach);
            }
        }
        cleanup_module_unlocked(rec);
    }
}

void ModuleLoader::cleanup_module_unlocked(LoadedModuleRecord& rec) noexcept {
    // Deregister OS unwind table BEFORE unmapping module pages (ADR-017).
    if (rec.unwind_handle.is_valid()) {
        (void)unwind_registry_.unregister_table(rec.unwind_handle);
        rec.unwind_handle = UnwindTableHandle{};
    }
    if (rec.va_handle.is_valid()) {
        (void)va_mgr_.release(rec.va_handle);
        rec.va_handle = memory::VaHandle{};
    }
    for (const auto id : rec.all_backings) {
        if (id.is_valid()) {
            (void)phys_mgr_.release(id);
        }
    }
    rec.all_backings.clear();

    if (rec.has_static_tls) {
        if (rec.tls_slot.is_valid()) {
            StaticTlsSlotBank::instance().release_slot(rec.tls_slot);
            rec.tls_slot = StaticTlsSlotLease{};
        }
        rec.has_static_tls = false;
        active_static_tls_modules_.fetch_sub(1u, std::memory_order_acq_rel);
    }
}

core::Result<ModuleHandle> ModuleLoader::load_module(
    std::span<const std::byte> pe_file_bytes,
    const HostImportRegistry& imports,
    const ModuleLoadOptions& options) noexcept {
    try {
        // ADR-013: Native x86-64 execution strictly requires DirectIdentity addressing.
        if (va_mgr_.addressing_mode() != memory::AddressingMode::DirectIdentity) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "native x86-64 execution requires DirectIdentity addressing"));
        }

        const auto parsed_res = parse_pe_image(pe_file_bytes);
        if (!parsed_res.has_value()) {
            return std::unexpected(parsed_res.error());
        }
        const ParsedPeImage& parsed = parsed_res.value();

        const bool opt_in_features_permitted =
            (!parsed.features.has_ordinal_imports || options.allow_ordinal_imports) &&
            (!parsed.features.has_delay_imports || options.allow_delay_imports) &&
            (!parsed.features.has_forwarded_exports || options.allow_forwarded_exports);
        const bool supported_by_loader =
            parsed.features.supported_for_execution ||
            (parsed.features.supported_with_extended_loader && opt_in_features_permitted);
        if (!supported_by_loader) {
            core::CompatibilityDiagnostics::instance().record(
                core::DiagnosticCategory::UnsupportedPeFeature,
                core::ErrorCategory::UnsupportedFeature,
                "pz_exec::ModuleLoader",
                parsed.features.unsupported_reason);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature, parsed.features.unsupported_reason));
        }

        const bool has_static_tls = parsed.features.has_static_tls;
        if (has_static_tls && !options.allow_static_tls) {
            core::CompatibilityDiagnostics::instance().record(
                core::DiagnosticCategory::UnsupportedPeFeature,
                core::ErrorCategory::UnsupportedFeature,
                "pz_exec::ModuleLoader",
                "PE static TLS disabled by ModuleLoadOptions::allow_static_tls == false");
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "PE static TLS disabled by ModuleLoadOptions::allow_static_tls == false"));
        }
        if (has_static_tls && !parsed.tls.well_formed_for_static_tls) {
            const std::string_view reason =
                parsed.tls.tls_rejection_reason.empty()
                    ? std::string_view{"malformed PE static TLS directory"}
                    : std::string_view{parsed.tls.tls_rejection_reason};
            core::CompatibilityDiagnostics::instance().record(
                core::DiagnosticCategory::UnsupportedPeFeature,
                core::ErrorCategory::UnsupportedFeature,
                "pz_exec::ModuleLoader",
                reason);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature, reason));
        }

        // Pre-validate and resolve every PE import (eager + delay-load) against HostImportRegistry.
        struct ResolvedImport {
            std::uint32_t iat_rva{0};
            core::HostVirtAddr target{0};
        };
        std::vector<ResolvedImport> resolved_imports;
        auto resolve_import_list = [&](std::string_view mod_name,
                                       const std::vector<PeImportSymbol>& syms,
                                       bool is_delay) -> core::Status {
            for (const auto& sym : syms) {
                if (sym.by_ordinal) {
                    if (!options.allow_ordinal_imports) {
                        core::CompatibilityDiagnostics::instance().record(
                            core::DiagnosticCategory::UnresolvedImportSymbol,
                            core::ErrorCategory::UnsupportedFeature,
                            "pz_exec::ModuleLoader",
                            std::string{mod_name} + ":#" + std::to_string(sym.ordinal),
                            sym.ordinal);
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::UnsupportedFeature,
                            "PE ordinal imports are unsupported"));
                    }
                    const auto resolved = imports.resolve_ordinal(mod_name, sym.ordinal);
                    if (!resolved.has_value()) {
                        core::CompatibilityDiagnostics::instance().record(
                            core::DiagnosticCategory::UnresolvedImportSymbol,
                            is_delay ? core::ErrorCategory::UnsupportedFeature : resolved.error().category,
                            "pz_exec::ModuleLoader",
                            std::string{mod_name} + ":#" + std::to_string(sym.ordinal),
                            sym.ordinal);
                        if (is_delay && resolved.error().category == core::ErrorCategory::PermissionDenied) {
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::UnsupportedFeature, resolved.error().message));
                        }
                        return std::unexpected(resolved.error());
                    }
                    resolved_imports.push_back(ResolvedImport{
                        .iat_rva = sym.iat_rva.value,
                        .target = resolved.value(),
                    });
                    continue;
                }
                const auto resolved = imports.resolve(mod_name, sym.name);
                if (!resolved.has_value()) {
                    core::CompatibilityDiagnostics::instance().record(
                        core::DiagnosticCategory::UnresolvedImportSymbol,
                        is_delay ? core::ErrorCategory::UnsupportedFeature : resolved.error().category,
                        "pz_exec::ModuleLoader",
                        std::string{mod_name} + "!" + sym.name);
                    if (is_delay && resolved.error().category == core::ErrorCategory::PermissionDenied) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::UnsupportedFeature, resolved.error().message));
                    }
                    return std::unexpected(resolved.error());
                }
                resolved_imports.push_back(ResolvedImport{
                    .iat_rva = sym.iat_rva.value,
                    .target = resolved.value(),
                });
            }
            return core::Status{};
        };

        for (const auto& mod : parsed.imports) {
            if (const auto st = resolve_import_list(mod.module_name, mod.symbols, false);
                !st.has_value()) {
                return std::unexpected(st.error());
            }
        }
        std::size_t delay_import_count = 0;
        if (options.allow_delay_imports && !parsed.delay_imports.empty()) {
            for (const auto& dmod : parsed.delay_imports) {
                delay_import_count += dmod.symbols.size();
                if (const auto st = resolve_import_list(dmod.module_name, dmod.symbols, true);
                    !st.has_value()) {
                    return std::unexpected(st.error());
                }
            }
        }

        const std::uint64_t page_sz = platform::vm::system_page_size();
        const std::uint64_t alloc_gran = platform::vm::system_allocation_granularity();

        const auto mapped_size_res = core::align_up(parsed.size_of_image, page_sz);
        if (!mapped_size_res.has_value()) {
            return std::unexpected(mapped_size_res.error());
        }
        const core::ByteSize mapped_size{mapped_size_res.value()};

        // Plan per-region physical backings (headers + each PE section).
        std::vector<MappedRegionPlan> regions;
        regions.reserve(parsed.sections.size() + 1u);

        const auto hdr_mapped_res = core::align_up(parsed.size_of_headers, page_sz);
        if (!hdr_mapped_res.has_value()) {
            return std::unexpected(hdr_mapped_res.error());
        }
        if (!parsed.sections.empty() &&
            hdr_mapped_res.value() > parsed.sections.front().virtual_address.value) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "PE headers mapped size overlaps first section"));
        }

        regions.push_back(MappedRegionPlan{
            .name = ".headers",
            .rva_offset = 0,
            .mapped_size = hdr_mapped_res.value(),
            .raw_file_offset = 0,
            .raw_copy_size = parsed.size_of_headers,
            .final_access = platform::vm::PageAccess::ReadOnly,
            .backing_max_access = platform::vm::PageAccess::ReadWrite,
            .enforce_wx = false,
            .is_section = false,
        });

        for (const auto& sec : parsed.sections) {
            if (sec.writable && sec.executable) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PermissionDenied,
                    "W+X PE section is forbidden under ADR-014"));
            }

            const std::uint64_t eff_vsize =
                std::max<std::uint64_t>(sec.virtual_size, sec.raw_data_size);
            const auto sec_mapped = core::align_up(eff_vsize, page_sz);
            if (!sec_mapped.has_value()) {
                return std::unexpected(sec_mapped.error());
            }

            platform::vm::PageAccess final_acc = platform::vm::PageAccess::NoAccess;
            platform::vm::PageAccess max_acc = platform::vm::PageAccess::ReadWrite;
            bool wx = false;

            if (sec.executable) {
                final_acc = platform::vm::PageAccess::ExecuteRead;
                max_acc = platform::vm::PageAccess::ExecuteReadWrite;
                wx = true;
            } else if (sec.writable) {
                final_acc = platform::vm::PageAccess::ReadWrite;
                max_acc = platform::vm::PageAccess::ReadWrite;
                wx = false;
            } else if (sec.readable) {
                final_acc = platform::vm::PageAccess::ReadOnly;
                max_acc = platform::vm::PageAccess::ReadWrite;
                wx = false;
            }

            regions.push_back(MappedRegionPlan{
                .name = std::string{sec.name},
                .rva_offset = sec.virtual_address.value,
                .mapped_size = sec_mapped.value(),
                .raw_file_offset = sec.raw_data_offset,
                .raw_copy_size = sec.raw_data_size,
                .final_access = final_acc,
                .backing_max_access = max_acc,
                .enforce_wx = wx,
                .is_section = true,
            });
        }

        // Verify all relocations and IAT entries land inside planned mapped regions.
        for (const auto& rel : parsed.relocations) {
            if (!rva_is_covered_by_regions(regions, rel.target_rva.value, 8u)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds,
                    "PE relocation target falls outside mapped sections"));
            }
        }
        for (const auto& imp : resolved_imports) {
            if (!rva_is_covered_by_regions(regions, imp.iat_rva, 8u)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds,
                    "PE IAT entry falls outside mapped sections"));
            }
        }

        // Validate static-TLS directory RVAs against planned mapped regions before allocation.
        std::uint64_t tls_idx_rva = 0;
        std::uint64_t tls_start_rva = 0;
        std::uint64_t tls_cb_rva = 0;
        const MappedRegionPlan* tls_cb_region = nullptr;
        if (has_static_tls) {
            if (parsed.tls.address_of_index < parsed.preferred_image_base) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds,
                    "PE TLS AddressOfIndex is below preferred image base"));
            }
            tls_idx_rva = parsed.tls.address_of_index - parsed.preferred_image_base;
            const MappedRegionPlan* idx_reg = find_region_covering(regions, tls_idx_rva, 4u);
            if (idx_reg == nullptr || idx_reg->final_access != platform::vm::PageAccess::ReadWrite) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PermissionDenied,
                    "PE TLS AddressOfIndex must reside in a writable non-executable section"));
            }

            if (parsed.tls.raw_template_bytes > 0u) {
                if (parsed.tls.start_address_of_raw_data < parsed.preferred_image_base) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfBounds,
                        "PE TLS StartAddressOfRawData is below preferred image base"));
                }
                tls_start_rva = parsed.tls.start_address_of_raw_data - parsed.preferred_image_base;
                if (!rva_is_covered_by_regions(regions, tls_start_rva, parsed.tls.raw_template_bytes)) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfBounds,
                        "PE TLS raw template range falls outside mapped sections"));
                }
            }

            if (parsed.tls.address_of_callbacks != 0u) {
                if (parsed.tls.address_of_callbacks < parsed.preferred_image_base) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfBounds,
                        "PE TLS AddressOfCallBacks is below preferred image base"));
                }
                tls_cb_rva = parsed.tls.address_of_callbacks - parsed.preferred_image_base;
                tls_cb_region = find_region_covering(regions, tls_cb_rva, 8u);
                if (tls_cb_region == nullptr) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfBounds,
                        "PE TLS AddressOfCallBacks falls outside mapped sections"));
                }
            }
        }

        // Transactional rollback guard for all allocated VA/physical/unwind/TLS resources.
        memory::VaHandle image_va_handle{};
        UnwindTableHandle unwind_handle{};
        StaticTlsSlotLease tls_slot{};
        auto cleanup = core::make_scope_exit([&]() noexcept {
            if (unwind_handle.is_valid()) {
                (void)unwind_registry_.unregister_table(unwind_handle);
            }
            if (image_va_handle.is_valid()) {
                (void)va_mgr_.release(image_va_handle);
            }
            for (auto& r : regions) {
                if (r.backing_id.is_valid()) {
                    (void)phys_mgr_.release(r.backing_id);
                    r.backing_id = memory::PhysicalAllocationId{};
                }
            }
            if (tls_slot.is_valid()) {
                StaticTlsSlotBank::instance().release_slot(tls_slot);
                tls_slot = StaticTlsSlotLease{};
            }
        });

        if (has_static_tls) {
            const auto slot_res = StaticTlsSlotBank::instance().acquire_slot();
            if (!slot_res.has_value()) {
                return std::unexpected(slot_res.error());
            }
            tls_slot = slot_res.value();
        }

        // Reserve contiguous 64 KiB-aligned image VA allocation in DirectIdentity aperture.
        const std::uint64_t ap_start = va_mgr_.guest_aperture_base().value();
        const std::uint64_t ap_end = ap_start + va_mgr_.aperture_size().value();

        if (options.explicit_guest_base.value() != 0ULL) {
            const auto res = va_mgr_.reserve(memory::VaReserveParams{
                .size = mapped_size,
                .fixed_guest_address = options.explicit_guest_base,
                .alignment = alloc_gran,
            });
            if (!res.has_value()) {
                return std::unexpected(res.error());
            }
            image_va_handle = res.value();
        } else {
            bool reserved_at_preferred = false;
            if (options.prefer_preferred_base && parsed.preferred_image_base != 0ULL &&
                parsed.preferred_image_base >= ap_start &&
                parsed.preferred_image_base <= ap_end &&
                (ap_end - parsed.preferred_image_base) >= mapped_size.value()) {
                const auto pref_res = va_mgr_.reserve(memory::VaReserveParams{
                    .size = mapped_size,
                    .fixed_guest_address = core::GuestVirtAddr{parsed.preferred_image_base},
                    .alignment = alloc_gran,
                });
                if (pref_res.has_value()) {
                    image_va_handle = pref_res.value();
                    reserved_at_preferred = true;
                }
            }

            if (!reserved_at_preferred) {
                if (!options.allow_relocation) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidState,
                        "preferred image base unavailable and allow_relocation is false"));
                }
                if (parsed.features.relocs_stripped) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::UnsupportedFeature,
                        "cannot relocate PE image with IMAGE_FILE_RELOCS_STRIPPED"));
                }

                const auto rel_res = va_mgr_.reserve(memory::VaReserveParams{
                    .size = mapped_size,
                    .fixed_guest_address = core::GuestVirtAddr{0},
                    .alignment = alloc_gran,
                });
                if (!rel_res.has_value()) {
                    return std::unexpected(rel_res.error());
                }
                image_va_handle = rel_res.value();
            }
        }

        const auto alloc_info = va_mgr_.query_allocation(image_va_handle);
        if (!alloc_info.has_value()) {
            return std::unexpected(alloc_info.error());
        }
        const core::GuestVirtAddr actual_guest_base = alloc_info.value().guest_base;
        const core::HostVirtAddr actual_host_base = alloc_info.value().host_base;
        if (actual_guest_base.value() != actual_host_base.value()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "DirectIdentity invariant violated: guest_base != host_base"));
        }

        const bool was_relocated = (actual_guest_base.value() != parsed.preferred_image_base);
        if (was_relocated) {
            if (!options.allow_relocation) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState,
                    "explicit base differs from preferred_image_base while allow_relocation is false"));
            }
            if (parsed.features.relocs_stripped) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::UnsupportedFeature,
                    "cannot relocate PE image with IMAGE_FILE_RELOCS_STRIPPED"));
            }
        }

        // Allocate separate per-region PhysicalAllocationIds (ADR-014).
        for (auto& r : regions) {
            const auto bid = phys_mgr_.allocate(memory::PhysicalBackingDesc{
                .size = core::ByteSize{r.mapped_size},
                .max_access = r.backing_max_access,
                .domain = memory::BackingDomain::HostRamSection,
                .charge_title_budget = true,
                .enforce_wx = r.enforce_wx,
            });
            if (!bid.has_value()) {
                return std::unexpected(bid.error());
            }
            r.backing_id = bid.value();
        }

        // Phase 1 (W^X Staging): Map all regions as temporary ReadWrite (non-executable) views,
        // copy raw bytes, zero BSS tails, apply DIR64 relocations, and patch IAT entries.
        for (const auto& r : regions) {
            if (const auto map_st = va_mgr_.map_physical(
                    image_va_handle,
                    core::ByteSize{r.rva_offset},
                    core::ByteSize{r.mapped_size},
                    r.backing_id,
                    core::ByteSize{0},
                    platform::vm::PageAccess::ReadWrite);
                !map_st.has_value()) {
                return std::unexpected(map_st.error());
            }
        }

        std::byte* const base_ptr = actual_host_base.as_byte_ptr();

        for (const auto& r : regions) {
            std::byte* const dst = base_ptr + r.rva_offset;
            if (r.raw_copy_size > 0) {
                std::memcpy(
                    dst,
                    pe_file_bytes.data() + static_cast<std::size_t>(r.raw_file_offset),
                    static_cast<std::size_t>(r.raw_copy_size));
            }
            if (r.mapped_size > r.raw_copy_size) {
                std::memset(
                    dst + r.raw_copy_size,
                    0,
                    static_cast<std::size_t>(r.mapped_size - r.raw_copy_size));
            }
        }

        if (was_relocated && !parsed.relocations.empty()) {
            const std::uint64_t delta = actual_guest_base.value() - parsed.preferred_image_base;
            for (const auto& rel : parsed.relocations) {
                if (rel.type != 10u) {
                    continue;
                }
                std::uint64_t val = 0;
                std::memcpy(&val, base_ptr + rel.target_rva.value, sizeof(val));
                val += delta;
                std::memcpy(base_ptr + rel.target_rva.value, &val, sizeof(val));
            }
        }

        for (const auto& imp : resolved_imports) {
            const std::uint64_t fn_addr = imp.target.value();
            std::memcpy(base_ptr + imp.iat_rva, &fn_addr, sizeof(fn_addr));
        }

        // Static-TLS Phase 1 staging (ADR-032): write OS-allocated donor _tls_index,
        // snapshot relocated .tls raw template, and validate/snapshot relocated callbacks.
        std::vector<std::byte> tls_template{};
        std::vector<void*> tls_callbacks{};
        if (has_static_tls) {
            const std::uint32_t os_tls_index = tls_slot.os_tls_index;
            std::memcpy(base_ptr + tls_idx_rva, &os_tls_index, sizeof(os_tls_index));

            if (parsed.tls.raw_template_bytes > 0u) {
                tls_template.resize(static_cast<std::size_t>(parsed.tls.raw_template_bytes));
                std::memcpy(
                    tls_template.data(),
                    base_ptr + tls_start_rva,
                    tls_template.size());
            }

            if (tls_cb_region != nullptr) {
                const std::uint64_t reg_end_rva =
                    tls_cb_region->rva_offset + tls_cb_region->mapped_size;
                bool found_null = false;
                for (std::size_t i = 0; i <= kMaxStaticTlsCallbacks; ++i) {
                    const std::uint64_t entry_rva = tls_cb_rva + static_cast<std::uint64_t>(i) * 8u;
                    if (entry_rva + 8u > reg_end_rva) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::OutOfBounds,
                            "PE TLS callback array is not null-terminated within its section"));
                    }
                    std::uint64_t cb_va = 0;
                    std::memcpy(&cb_va, base_ptr + entry_rva, sizeof(cb_va));
                    if (cb_va == 0u) {
                        found_null = true;
                        break;
                    }
                    if (i == kMaxStaticTlsCallbacks) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::UnsupportedFeature,
                            "PE TLS callback array exceeds 64-callback security cap"));
                    }
                    if (cb_va < actual_host_base.value() ||
                        cb_va >= actual_host_base.value() + mapped_size.value()) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::PermissionDenied,
                            "PE TLS callback pointer escapes mapped module bounds"));
                    }
                    const std::uint64_t cb_target_rva = cb_va - actual_host_base.value();
                    const MappedRegionPlan* target_reg =
                        find_region_covering(regions, cb_target_rva, 1u);
                    if (target_reg == nullptr ||
                        target_reg->final_access != platform::vm::PageAccess::ExecuteRead) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::PermissionDenied,
                            "PE TLS callback target does not reside in an ExecuteRead section"));
                    }
                    void* cb_ptr = nullptr;
                    const auto cb_uptr = static_cast<std::uintptr_t>(cb_va);
                    std::memcpy(&cb_ptr, &cb_uptr, sizeof(cb_ptr));
                    tls_callbacks.push_back(cb_ptr);
                }
                if (!found_null) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidArgument,
                        "PE TLS callback array missing null terminator"));
                }
            }
        }

        // Phase 2 (W^X Seal): Unmap ALL temporary ReadWrite views for non-writable regions so
        // writable_view_count == 0 before ANY ExecuteRead or ReadOnly final view is mapped!
        for (const auto& r : regions) {
            if (r.final_access != platform::vm::PageAccess::ReadWrite) {
                if (const auto unmap_st = va_mgr_.unmap_range(
                        image_va_handle,
                        core::ByteSize{r.rva_offset},
                        core::ByteSize{r.mapped_size});
                    !unmap_st.has_value()) {
                    return std::unexpected(unmap_st.error());
                }
            }
        }

        // Phase 3 (Final Mapping): Map ReadOnly / ExecuteRead / NoAccess final views (ZERO RWX!).
        for (const auto& r : regions) {
            if (r.final_access != platform::vm::PageAccess::ReadWrite) {
                if (const auto map_st = va_mgr_.map_physical(
                        image_va_handle,
                        core::ByteSize{r.rva_offset},
                        core::ByteSize{r.mapped_size},
                        r.backing_id,
                        core::ByteSize{0},
                        r.final_access);
                    !map_st.has_value()) {
                    return std::unexpected(map_st.error());
                }
            }
        }

        // Flush host instruction cache for every executable region before publishing module.
        for (const auto& r : regions) {
            if (r.final_access == platform::vm::PageAccess::ExecuteRead) {
                const auto ic_st = flush_instruction_cache(
                    core::HostVirtAddr{actual_host_base.value() + r.rva_offset},
                    core::ByteSize{r.mapped_size});
                if (!ic_st.has_value()) {
                    return std::unexpected(ic_st.error());
                }
            }
        }

        // Validate and register .pdata / UNWIND_INFO metadata with Windows via UnwindRegistry.
        if (!parsed.runtime_functions.empty()) {
            // Ensure mapped image [0, mapped_size) is contiguously mapped with zero NoAccess
            // regions so neither validate_unwind_metadata nor RtlVirtualUnwind can AV on gaps.
            std::uint64_t covered_cursor = 0;
            for (const auto& r : regions) {
                if (r.rva_offset != covered_cursor ||
                    r.final_access == platform::vm::PageAccess::NoAccess) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidArgument,
                        "PE with .pdata unwind metadata must not contain unmapped gaps or NoAccess sections"));
                }
                covered_cursor += r.mapped_size;
            }
            if (covered_cursor != mapped_size.value()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "PE with .pdata unwind metadata has unmapped tail gap inside SizeOfImage"));
            }

            const std::span<const std::byte> mapped_span{
                actual_host_base.as_byte_ptr(), static_cast<std::size_t>(mapped_size.value())};
            if (const auto val_st = validate_unwind_metadata(mapped_span, parsed);
                !val_st.has_value()) {
                return std::unexpected(val_st.error());
            }
            const auto reg_res = unwind_registry_.register_table(
                actual_host_base, mapped_size, parsed.runtime_functions);
            if (!reg_res.has_value()) {
                return std::unexpected(reg_res.error());
            }
            unwind_handle = reg_res.value();
        }

        // Build final module record and publish under Level 1.5 lock.
        const ModuleHandle mod_handle{
            g_global_module_id.fetch_add(1ULL, std::memory_order_relaxed)};
        (void)next_module_id_.fetch_add(1ULL, std::memory_order_relaxed);

        LoadedModuleRecord rec{};
        rec.handle = mod_handle;
        rec.is_dll = parsed.is_dll;
        rec.va_handle = image_va_handle;
        rec.preferred_base = core::GuestVirtAddr{parsed.preferred_image_base};
        rec.actual_guest_base = actual_guest_base;
        rec.actual_host_base = actual_host_base;
        rec.mapped_size = mapped_size;
        rec.entry_point =
            (parsed.entry_point_rva.value != 0u)
                ? core::GuestVirtAddr{actual_guest_base.value() + parsed.entry_point_rva.value}
                : core::GuestVirtAddr{0};
        rec.was_relocated = was_relocated;
        rec.unwind_handle = unwind_handle;
        rec.active_execution_count = 0;
        rec.dependent_module_count = 0;
        rec.has_static_tls = has_static_tls;
        rec.tls_slot = tls_slot;
        rec.tls_size_of_zero_fill = has_static_tls ? parsed.tls.size_of_zero_fill : 0u;
        rec.tls_total_bytes = has_static_tls ? parsed.tls.total_tls_bytes : 0u;

        // Deduplicate required guest module dependencies.
        for (const ModuleHandle dep : options.required_guest_modules) {
            if (!dep.is_valid()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "invalid ModuleHandle in required_guest_modules"));
            }
            if (std::find(rec.required_dependencies.begin(), rec.required_dependencies.end(), dep) ==
                rec.required_dependencies.end()) {
                rec.required_dependencies.push_back(dep);
            }
        }

        // Keep local copies for calling-thread initialization and DLL_PROCESS_ATTACH outside mutex_.
        const std::vector<std::byte> init_template = tls_template;
        const std::vector<void*> init_callbacks = tls_callbacks;
        const std::uint32_t init_zero_fill = rec.tls_size_of_zero_fill;
        rec.tls_template = std::move(tls_template);
        rec.tls_callbacks = std::move(tls_callbacks);
        rec.defer_process_tls_callbacks = options.defer_process_tls_callbacks;

        rec.all_backings.reserve(regions.size());
        rec.sections.reserve(parsed.sections.size());
        for (const auto& r : regions) {
            rec.all_backings.push_back(r.backing_id);
            if (r.is_section) {
                rec.sections.push_back(LoadedSectionInfo{
                    .name = r.name,
                    .guest_base = core::GuestVirtAddr{actual_guest_base.value() + r.rva_offset},
                    .host_base = core::HostVirtAddr{actual_host_base.value() + r.rva_offset},
                    .mapped_size = core::ByteSize{r.mapped_size},
                    .access = r.final_access,
                    .backing_id = r.backing_id,
                });
            }
        }

        rec.delay_import_count = delay_import_count;
        for (const auto& exp : parsed.exports) {
            if (exp.is_forwarded) {
                if (!options.allow_forwarded_exports) {
                    continue;
                }
                const std::size_t dot = exp.forwarder_target.rfind('.');
                if (dot == std::string::npos || dot == 0u ||
                    dot + 1u >= exp.forwarder_target.size()) {
                    core::CompatibilityDiagnostics::instance().record(
                        core::DiagnosticCategory::UnsupportedPeFeature,
                        core::ErrorCategory::InvalidArgument,
                        "pz_exec::ModuleLoader",
                        "malformed PE forwarded export target: " + exp.forwarder_target);
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidArgument,
                        "malformed PE forwarded export target syntax"));
                }
                rec.forwarded_exports.push_back(LoadedModuleRecord::ForwardedExportRecord{
                    .name = exp.name,
                    .ordinal = exp.ordinal,
                    .target_module = exp.forwarder_target.substr(0u, dot),
                    .target_symbol_or_ordinal = exp.forwarder_target.substr(dot + 1u),
                });
                continue;
            }
            const core::GuestVirtAddr target_va{actual_guest_base.value() + exp.target_rva.value};
            if (!exp.name.empty()) {
                rec.exports.emplace(exp.name, target_va);
            }
            if (exp.ordinal != 0u) {
                rec.ordinal_exports.emplace(exp.ordinal, target_va);
            }
        }

        {
            std::scoped_lock lock(mutex_);
            for (const ModuleHandle dep : rec.required_dependencies) {
                const auto dit = modules_.find(dep.value());
                if (dit == modules_.end()) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidState,
                        "required guest dependency module is not loaded"));
                }
                if (dit->second.dependent_module_count ==
                    std::numeric_limits<std::uint32_t>::max()) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::ArithmeticOverflow,
                        "dependent_module_count overflow"));
                }
            }
            for (const ModuleHandle dep : rec.required_dependencies) {
                ++modules_[dep.value()].dependent_module_count;
            }
            modules_.emplace(mod_handle.value(), std::move(rec));
            if (has_static_tls) {
                active_static_tls_modules_.fetch_add(1u, std::memory_order_release);
            }
        }

        cleanup.release();

        // Initialize the loading thread's donor TLS block and dispatch DLL_PROCESS_ATTACH
        // strictly outside ModuleLoader::mutex_ while holding a temporary ModuleExecutionLease.
        if (has_static_tls) {
            auto rollback_published_module = [&]() noexcept {
                if (tls_slot.slot_index < kStaticTlsDonorSlotCount) {
                    auto& tag = t_fast_tls_cache.slots[tls_slot.slot_index];
                    if (tag.loader == this && tag.module_id == mod_handle.value()) {
                        tag = ThreadFastTlsCache::SlotTag{};
                    }
                }
                LoadedModuleRecord extracted{};
                bool found = false;
                {
                    std::scoped_lock lock(mutex_);
                    if (const auto it = modules_.find(mod_handle.value()); it != modules_.end()) {
                        for (const ModuleHandle dep : it->second.required_dependencies) {
                            if (const auto dit = modules_.find(dep.value());
                                dit != modules_.end() && dit->second.dependent_module_count > 0u) {
                                --dit->second.dependent_module_count;
                            }
                        }
                        extracted = std::move(it->second);
                        modules_.erase(it);
                        found = true;
                    }
                }
                if (found) {
                    cleanup_module_unlocked(extracted);
                }
            };

            void* const block =
                StaticTlsSlotBank::instance().current_thread_block(tls_slot.slot_index);
            if (block == nullptr) {
                rollback_published_module();
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState,
                    "host static-TLS donor returned null block during load_module"));
            }

            if (!initialize_donor_block_memory(
                    block, init_template, init_zero_fill,
                    StaticTlsSlotBank::instance().slot_block_bytes(tls_slot.slot_index))) {
                rollback_published_module();
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState,
                    "guest static-TLS block does not fit its host donor block during load_module"));
            }
            t_fast_tls_cache.slots[tls_slot.slot_index] = ThreadFastTlsCache::SlotTag{
                .loader = this,
                .module_id = mod_handle.value(),
                .generation = tls_slot.generation,
            };

            // WP-E3 (W2A-6): a deferred module's DLL_PROCESS_ATTACH runs on the embedder's chosen
            // guest thread (ensure_current_thread_tls(handle, TlsAttachReason::Process)).
            if (!init_callbacks.empty() && !options.defer_process_tls_callbacks) {
                auto lease_res = acquire_execution_lease(mod_handle);
                if (!lease_res.has_value()) {
                    rollback_published_module();
                    return std::unexpected(lease_res.error());
                }

                void* const dll_base = actual_host_base.as_ptr();
                for (void* cb : init_callbacks) {
                    const TlsCallbackInvokeResult cb_res =
                        StaticTlsSlotBank::invoke_callback_seh_guarded(
                            cb, dll_base, kTlsReasonProcessAttach);
                    if (cb_res.faulted) {
                        lease_res->release();
                        rollback_published_module();
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidState,
                            "guest static-TLS DLL_PROCESS_ATTACH callback faulted",
                            cb_res.seh_exception_code));
                    }
                }
            }
        }

        return mod_handle;
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "out of memory while loading PE module"));
    }
}

core::Status ModuleLoader::unload_module(ModuleHandle handle) noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid ModuleHandle"));
    }

    LoadedModuleRecord extracted{};
    {
        std::scoped_lock lock(mutex_);
        const auto it = modules_.find(handle.value());
        if (it == modules_.end()) {
            return std::unexpected(
                core::Error::make(core::ErrorCategory::InvalidArgument, "unknown ModuleHandle"));
        }
        if (it->second.active_execution_count > 0) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "cannot unload module while execution lease is active"));
        }
        if (it->second.dependent_module_count > 0) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "cannot unload guest provider module while dependent modules remain loaded"));
        }
        for (const ModuleHandle dep : it->second.required_dependencies) {
            if (const auto dit = modules_.find(dep.value());
                dit != modules_.end() && dit->second.dependent_module_count > 0u) {
                --dit->second.dependent_module_count;
            }
        }
        extracted = std::move(it->second);
        modules_.erase(it);
    }

    // Dispatch DLL_PROCESS_DETACH (in TLS-table order, as natively) strictly outside mutex_ while
    // VA & unwind tables remain mapped/registered (ADR-032).
    if (extracted.has_static_tls) {
        if (extracted.tls_slot.slot_index < kStaticTlsDonorSlotCount) {
            auto& tag = t_fast_tls_cache.slots[extracted.tls_slot.slot_index];
            if (tag.loader == this && tag.module_id == extracted.handle.value()) {
                tag = ThreadFastTlsCache::SlotTag{};
            }
        }
        if (!extracted.tls_callbacks.empty() && extracted.va_handle.is_valid() &&
            !extracted.defer_process_tls_callbacks) {
            void* const dll_base = extracted.actual_host_base.as_ptr();
            for (void* cb : extracted.tls_callbacks) {
                (void)StaticTlsSlotBank::invoke_callback_seh_guarded(
                    cb, dll_base, kTlsReasonProcessDetach);
            }
        }
    }

    cleanup_module_unlocked(extracted);
    return core::Status{};
}

core::Result<core::GuestVirtAddr> ModuleLoader::resolve_export(
    ModuleHandle handle,
    std::string_view export_name) const noexcept {
    if (!handle.is_valid() || export_name.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid ModuleHandle or empty export_name"));
    }

    std::scoped_lock lock(mutex_);
    const auto it = modules_.find(handle.value());
    if (it == modules_.end()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown ModuleHandle"));
    }
    const auto exp_it = it->second.exports.find(export_name);
    if (exp_it == it->second.exports.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "export symbol not found in module"));
    }
    return exp_it->second;
}

core::Result<core::GuestVirtAddr> ModuleLoader::resolve_export_by_ordinal(
    ModuleHandle handle,
    std::uint16_t ordinal) const noexcept {
    if (!handle.is_valid() || ordinal == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid ModuleHandle or zero ordinal"));
    }

    std::scoped_lock lock(mutex_);
    const auto it = modules_.find(handle.value());
    if (it == modules_.end()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown ModuleHandle"));
    }
    const auto ord_it = it->second.ordinal_exports.find(ordinal);
    if (ord_it == it->second.ordinal_exports.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "export ordinal not found in module"));
    }
    return ord_it->second;
}

core::Result<std::size_t> ModuleLoader::export_module_symbols_to_registry(
    ModuleHandle provider,
    std::string_view import_dll_name,
    HostImportRegistry& registry) const noexcept {
    if (!provider.is_valid() || import_dll_name.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "provider ModuleHandle and import_dll_name must be valid/non-empty"));
    }

    std::vector<std::pair<std::string, core::HostVirtAddr>> named_copy{};
    std::vector<std::pair<std::uint16_t, core::HostVirtAddr>> ordinal_copy{};
    std::vector<LoadedModuleRecord::ForwardedExportRecord> forwarded_copy{};
    try {
        std::scoped_lock lock(mutex_);
        const auto it = modules_.find(provider.value());
        if (it == modules_.end()) {
            return std::unexpected(
                core::Error::make(core::ErrorCategory::InvalidArgument, "unknown provider ModuleHandle"));
        }
        named_copy.reserve(it->second.exports.size());
        for (const auto& [name, gva] : it->second.exports) {
            named_copy.emplace_back(name, core::HostVirtAddr{gva.value()});
        }
        ordinal_copy.reserve(it->second.ordinal_exports.size());
        for (const auto& [ord, gva] : it->second.ordinal_exports) {
            ordinal_copy.emplace_back(ord, core::HostVirtAddr{gva.value()});
        }
        forwarded_copy = it->second.forwarded_exports;
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM copying provider module export tables"));
    }

    // Register strictly outside ModuleLoader::mutex_ to preserve lock hierarchy.
    std::size_t registered = 0u;
    try {
        for (const auto& [name, hva] : named_copy) {
            if (const auto st = registry.register_symbol(import_dll_name, name, hva);
                !st.has_value()) {
                return std::unexpected(st.error());
            }
            ++registered;
        }
        for (const auto& [ord, hva] : ordinal_copy) {
            if (const auto st = registry.register_ordinal(import_dll_name, ord, hva);
                !st.has_value()) {
                return std::unexpected(st.error());
            }
            ++registered;
        }
        for (const auto& fwd : forwarded_copy) {
            if (const auto st = registry.register_forwarder(
                    import_dll_name,
                    fwd.name,
                    fwd.target_module,
                    fwd.target_symbol_or_ordinal,
                    fwd.ordinal);
                !st.has_value()) {
                return std::unexpected(st.error());
            }
            ++registered;
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM registering guest module symbols"));
    }
    return registered;
}

core::Result<core::GuestVirtAddr> ModuleLoader::resolve_export_with_forwarding(
    ModuleHandle handle,
    std::string_view export_name,
    const HostImportRegistry& registry,
    std::uint32_t max_depth) const noexcept {
    if (!handle.is_valid() || export_name.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid ModuleHandle or empty export_name"));
    }
    if (max_depth == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "max_depth must be >= 1"));
    }

    std::string target_mod{};
    std::string target_sym{};
    {
        std::scoped_lock lock(mutex_);
        const auto it = modules_.find(handle.value());
        if (it == modules_.end()) {
            return std::unexpected(
                core::Error::make(core::ErrorCategory::InvalidArgument, "unknown ModuleHandle"));
        }
        if (const auto exp_it = it->second.exports.find(export_name);
            exp_it != it->second.exports.end()) {
            return exp_it->second;
        }
        bool found_fwd = false;
        for (const auto& fwd : it->second.forwarded_exports) {
            if (fwd.name == export_name) {
                try {
                    target_mod = fwd.target_module;
                    target_sym = fwd.target_symbol_or_ordinal;
                } catch (...) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfMemory, "OOM copying forwarder target"));
                }
                found_fwd = true;
                break;
            }
        }
        if (!found_fwd) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "export symbol not found in module"));
        }
    }

    if (!target_sym.empty() && target_sym.front() == '#') {
        unsigned long parsed = 0;
        try {
            parsed = std::stoul(target_sym.substr(1u));
        } catch (...) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "invalid forwarded ordinal syntax"));
        }
        if (parsed == 0 || parsed > 65535) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "forwarded ordinal out of 16-bit range"));
        }
        const auto resolved = registry.resolve_ordinal(target_mod, static_cast<std::uint16_t>(parsed));
        if (!resolved.has_value()) {
            return std::unexpected(resolved.error());
        }
        return core::GuestVirtAddr{resolved->value()};
    }

    const auto resolved = registry.resolve(target_mod, target_sym);
    if (!resolved.has_value()) {
        return std::unexpected(resolved.error());
    }
    return core::GuestVirtAddr{resolved->value()};
}

core::Result<LoadedModuleInfo> ModuleLoader::query_module(ModuleHandle handle) const {
    if (!handle.is_valid()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid ModuleHandle"));
    }

    std::scoped_lock lock(mutex_);
    const auto it = modules_.find(handle.value());
    if (it == modules_.end()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown ModuleHandle"));
    }

    const auto& r = it->second;
    return LoadedModuleInfo{
        .handle = r.handle,
        .is_dll = r.is_dll,
        .preferred_base = r.preferred_base,
        .actual_guest_base = r.actual_guest_base,
        .actual_host_base = r.actual_host_base,
        .mapped_size = r.mapped_size,
        .entry_point = r.entry_point,
        .was_relocated = r.was_relocated,
        .has_registered_unwind = r.unwind_handle.is_valid(),
        .active_execution_count = r.active_execution_count,
        .dependent_module_count = r.dependent_module_count,
        .has_static_tls = r.has_static_tls,
        .assigned_tls_index = r.has_static_tls ? r.tls_slot.os_tls_index : 0u,
        .total_tls_bytes = r.tls_total_bytes,
        .delay_import_count = r.delay_import_count,
        .forwarded_export_count = r.forwarded_exports.size(),
        .sections = r.sections,
        .tls_callback_count = r.tls_callbacks.size(),
        .process_tls_callbacks_deferred = r.defer_process_tls_callbacks,
        .process_attach_callbacks_run = r.process_attach_callbacks_run,
        .process_attach_host_thread_id = r.process_attach_host_thread_id,
        .process_detach_callbacks_run = r.process_detach_callbacks_run,
        .process_detach_host_thread_id = r.process_detach_host_thread_id,
        .detach_callback_faults = r.detach_callback_faults,
        .first_detach_callback_fault_code = r.first_detach_callback_fault_code,
    };
}

core::Status ModuleLoader::ensure_current_thread_tls(ModuleHandle handle) noexcept {
    return ensure_current_thread_tls(handle, TlsAttachReason::Thread);
}

core::Status ModuleLoader::ensure_current_thread_tls(ModuleHandle handle, TlsAttachReason reason) noexcept {
    const bool process_attach = reason == TlsAttachReason::Process;
    if (!handle.is_valid()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid ModuleHandle"));
    }

    // Zero-lock L1 fast path (< 2 ns): check thread-local 8-slot cache & last non-TLS hit.
    if (t_fast_tls_cache.last_non_tls_module_id == handle.value() &&
        t_fast_tls_cache.last_non_tls_loader == this) {
        return core::Status{};
    }
    for (const auto& tag : t_fast_tls_cache.slots) {
        if (tag.module_id == handle.value() && tag.loader == this) {
            if (process_attach) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState,
                    "DLL_PROCESS_ATTACH requested on a thread whose static-TLS block is already initialized"));
            }
            return core::Status{};
        }
    }

    // Slow path (first call on this OS thread for this module): snapshot TLS metadata under mutex_.
    StaticTlsSlotLease slot{};
    std::uint32_t zero_fill = 0;
    core::HostVirtAddr host_base{0};
    std::vector<std::byte> tls_template{};
    std::vector<void*> tls_callbacks{};
    {
        std::scoped_lock lock(mutex_);
        const auto it = modules_.find(handle.value());
        if (it == modules_.end()) {
            return std::unexpected(
                core::Error::make(core::ErrorCategory::InvalidArgument, "unknown ModuleHandle"));
        }
        LoadedModuleRecord& rec = it->second;
        if (!rec.has_static_tls) {
            t_fast_tls_cache.last_non_tls_loader = this;
            t_fast_tls_cache.last_non_tls_module_id = handle.value();
            return core::Status{};
        }
        if (process_attach) {
            if (!rec.defer_process_tls_callbacks) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "DLL_PROCESS_ATTACH on a guest thread requires defer_process_tls_callbacks"));
            }
            if (rec.process_attach_started) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState, "the module's DLL_PROCESS_ATTACH already ran"));
            }
            rec.process_attach_started = true;
        }
        slot = rec.tls_slot;
        zero_fill = rec.tls_size_of_zero_fill;
        host_base = rec.actual_host_base;
        try {
            tls_template = rec.tls_template;
            tls_callbacks = rec.tls_callbacks;
        } catch (const std::bad_alloc&) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "out of memory snapshotting static-TLS template/callbacks"));
        }
    }

    if (!slot.is_valid() || slot.slot_index >= kStaticTlsDonorSlotCount) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "module has invalid static-TLS donor slot"));
    }

    void* const block = StaticTlsSlotBank::instance().current_thread_block(slot.slot_index);
    if (block == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "host static-TLS donor returned null block for current thread"));
    }

    if (!initialize_donor_block_memory(
            block, tls_template, zero_fill, StaticTlsSlotBank::instance().slot_block_bytes(slot.slot_index))) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "guest static-TLS block does not fit its host donor block"));
    }

    t_fast_tls_cache.slots[slot.slot_index] = ThreadFastTlsCache::SlotTag{
        .loader = this,
        .module_id = handle.value(),
        .generation = slot.generation,
    };

    // Register on this thread's FLS detach list so DLL_THREAD_DETACH runs even on raw host threads.
    if (ThreadFlsDetachList* fls_list = get_or_create_thread_fls_list(); fls_list != nullptr) {
        try {
            fls_list->entries.push_back(AttachedTlsModule{
                .loader = this,
                .handle = handle,
                .slot_index = slot.slot_index,
                .generation = slot.generation,
            });
        } catch (...) {
        }
    }

    // Dispatch DLL_THREAD_ATTACH (or the deferred DLL_PROCESS_ATTACH) callbacks in forward order
    // strictly outside mutex_.
    void* const dll_base = host_base.as_ptr();
    std::uint32_t invoked = 0;
    auto record_process_attach = [&]() noexcept {
        if (!process_attach) {
            return;
        }
        std::scoped_lock lock(mutex_);
        if (const auto it = modules_.find(handle.value()); it != modules_.end()) {
            it->second.process_attach_callbacks_run = invoked;
            it->second.process_attach_host_thread_id = GetCurrentThreadId();
        }
    };
    for (void* cb : tls_callbacks) {
        ++invoked;
        const TlsCallbackInvokeResult cb_res = StaticTlsSlotBank::invoke_callback_seh_guarded(
            cb, dll_base, process_attach ? kTlsReasonProcessAttach : kTlsReasonThreadAttach);
        if (cb_res.ended) {
            // X4: the callback ended the thread under a guest-callback anchor (an exit path or a
            // cancellation point): no further callback runs; the caller ends the thread (it armed the anchor).
            break;
        }
        if (cb_res.faulted) {
            record_process_attach();
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                process_attach ? "guest static-TLS DLL_PROCESS_ATTACH callback faulted"
                               : "guest static-TLS DLL_THREAD_ATTACH callback faulted",
                cb_res.seh_exception_code));
        }
    }
    record_process_attach();

    return core::Status{};
}

void ModuleLoader::notify_current_thread_exit() noexcept {
    auto detach_one = [this](const AttachedTlsModule& entry) noexcept {
        if (entry.slot_index < kStaticTlsDonorSlotCount) {
            auto& tag = t_fast_tls_cache.slots[entry.slot_index];
            if (tag.loader == this && tag.module_id == entry.handle.value()) {
                tag = ThreadFastTlsCache::SlotTag{};
            }
        }

        // Acquire temporary ModuleExecutionLease so unload_module() cannot race DLL_THREAD_DETACH.
        auto lease_res = acquire_execution_lease(entry.handle);
        if (!lease_res.has_value()) {
            return;
        }

        core::HostVirtAddr host_base{0};
        std::vector<void*> callbacks{};
        {
            std::scoped_lock lock(mutex_);
            const auto it = modules_.find(entry.handle.value());
            if (it == modules_.end()) {
                return;
            }
            const LoadedModuleRecord& rec = it->second;
            if (!rec.has_static_tls || rec.tls_slot.slot_index != entry.slot_index ||
                rec.tls_slot.generation != entry.generation || rec.tls_callbacks.empty()) {
                return;
            }
            host_base = rec.actual_host_base;
            try {
                callbacks = rec.tls_callbacks;
            } catch (...) {
                return;
            }
        }

        void* const dll_base = host_base.as_ptr();
        // Table order, as the Windows loader does for every notification (measured).
        for (void* cb : callbacks) {
            const TlsCallbackInvokeResult cb_res = StaticTlsSlotBank::invoke_callback_seh_guarded(
                cb, dll_base, kTlsReasonThreadDetach);
            if (cb_res.ended) {
                break;  // X4: the thread ended inside its exit phase (guest-callback anchor): nothing more runs
            }
            if (cb_res.faulted) {
                // Swallowed, as by the Windows loader (the thread and the process carry on).
                note_detach_callback_fault(entry.handle, cb_res.seh_exception_code);
                break;
            }
        }
    };

    // Case 1: Invoked from Windows FLS destructor for a single popped entry.
    if (t_fls_pending_entry != nullptr && t_fls_pending_entry->loader == this) {
        detach_one(*t_fls_pending_entry);
        return;
    }

    // Case 2: Explicit pre-exit call from GuestThreadManager (or host caller).
    if (g_fls_index == FLS_OUT_OF_INDEXES) {
        return;
    }
    auto* fls_list = static_cast<ThreadFlsDetachList*>(FlsGetValue(g_fls_index));
    if (fls_list == nullptr || fls_list->entries.empty()) {
        return;
    }

    std::vector<AttachedTlsModule> to_detach{};
    try {
        // Drain matching entries in reverse attachment order and remove them from fls_list
        // so the subsequent OS FLS destructor does not double-invoke DLL_THREAD_DETACH.
        for (auto it = fls_list->entries.end(); it != fls_list->entries.begin();) {
            --it;
            if (it->loader == this) {
                to_detach.push_back(*it);
                it = fls_list->entries.erase(it);
            }
        }
    } catch (...) {
    }

    for (const auto& entry : to_detach) {
        detach_one(entry);
    }
}

void ModuleLoader::note_detach_callback_fault(ModuleHandle handle, std::uint32_t code) noexcept {
    std::scoped_lock lock(mutex_);
    if (const auto it = modules_.find(handle.value()); it != modules_.end()) {
        if (it->second.detach_callback_faults++ == 0u) {
            it->second.first_detach_callback_fault_code = code;
        }
    }
}

void ModuleLoader::discard_current_thread_exit() noexcept {
    for (auto& tag : t_fast_tls_cache.slots) {
        if (tag.loader == this) {
            tag = ThreadFastTlsCache::SlotTag{};
        }
    }
    if (g_fls_index == FLS_OUT_OF_INDEXES) {
        return;
    }
    auto* fls_list = static_cast<ThreadFlsDetachList*>(FlsGetValue(g_fls_index));
    if (fls_list == nullptr) {
        return;
    }
    std::erase_if(fls_list->entries, [this](const AttachedTlsModule& e) noexcept { return e.loader == this; });
}

TlsCallbackReport ModuleLoader::run_process_detach_on_current_thread(ModuleHandle handle) noexcept {
    TlsCallbackReport report{};
    if (!handle.is_valid()) {
        return report;
    }
    core::HostVirtAddr host_base{0};
    std::vector<void*> callbacks{};
    {
        std::scoped_lock lock(mutex_);
        const auto it = modules_.find(handle.value());
        if (it == modules_.end()) {
            return report;
        }
        LoadedModuleRecord& rec = it->second;
        if (!rec.has_static_tls || !rec.defer_process_tls_callbacks || !rec.process_attach_started ||
            rec.process_detach_started || !rec.va_handle.is_valid()) {
            return report;
        }
        rec.process_detach_started = true;
        host_base = rec.actual_host_base;
        try {
            callbacks = rec.tls_callbacks;
        } catch (...) {
            return report;
        }
    }

    // The exiting thread receives DLL_PROCESS_DETACH only: drop its DLL_THREAD_DETACH entry.
    if (g_fls_index != FLS_OUT_OF_INDEXES) {
        if (auto* fls_list = static_cast<ThreadFlsDetachList*>(FlsGetValue(g_fls_index)); fls_list != nullptr) {
            std::erase_if(fls_list->entries, [this, handle](const AttachedTlsModule& e) noexcept {
                return e.loader == this && e.handle == handle;
            });
        }
    }

    void* const dll_base = host_base.as_ptr();
    // Table order, as the Windows loader does for every notification (measured).
    for (void* cb : callbacks) {
        ++report.invoked;
        const TlsCallbackInvokeResult cb_res =
            StaticTlsSlotBank::invoke_callback_seh_guarded(cb, dll_base, kTlsReasonProcessDetach);
        if (cb_res.ended) {
            break;  // X4: only when the caller armed the guest-callback anchor
        }
        if (cb_res.faulted) {
            report.faulted = true;
            report.seh_exception_code = cb_res.seh_exception_code;
            note_detach_callback_fault(handle, cb_res.seh_exception_code);
            break;
        }
    }
    {
        std::scoped_lock lock(mutex_);
        if (const auto it = modules_.find(handle.value()); it != modules_.end()) {
            it->second.process_detach_callbacks_run = report.invoked;
            it->second.process_detach_host_thread_id = GetCurrentThreadId();
        }
    }
    return report;
}

core::Result<ModuleExecutionLease> ModuleLoader::acquire_execution_lease(
    ModuleHandle handle) noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid ModuleHandle"));
    }

    std::scoped_lock lock(mutex_);
    const auto it = modules_.find(handle.value());
    if (it == modules_.end()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown ModuleHandle"));
    }
    if (it->second.active_execution_count == std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::ArithmeticOverflow, "active_execution_count overflow"));
    }

    // Strict Level 1.5 -> Level 2 lock order (ADR-017).
    auto pin_res = va_mgr_.pin_allocation(it->second.va_handle);
    if (!pin_res.has_value()) {
        return std::unexpected(pin_res.error());
    }

    ++it->second.active_execution_count;
    return ModuleExecutionLease{this, handle, std::move(pin_res.value())};
}

void ModuleLoader::release_execution_lease(ModuleHandle handle) noexcept {
    if (!handle.is_valid()) {
        return;
    }
    std::scoped_lock lock(mutex_);
    const auto it = modules_.find(handle.value());
    if (it != modules_.end() && it->second.active_execution_count > 0) {
        --it->second.active_execution_count;
    }
}

std::size_t ModuleLoader::loaded_module_count() const noexcept {
    std::scoped_lock lock(mutex_);
    return modules_.size();
}

}  // namespace pz::exec
