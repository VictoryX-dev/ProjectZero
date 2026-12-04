// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/exec/module_loader.hpp"

#include <algorithm>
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
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"
#include "pz/core/scope.hpp"
#include "pz/exec/security_policy.hpp"

namespace pz::exec {

namespace {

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
    : va_mgr_(va_mgr), phys_mgr_(phys_mgr), unwind_registry_(unwind_registry) {}

ModuleLoader::~ModuleLoader() noexcept {
    std::vector<LoadedModuleRecord> leftovers;
    {
        std::scoped_lock lock(mutex_);
        leftovers.reserve(modules_.size());
        for (auto& [key, rec] : modules_) {
            leftovers.push_back(std::move(rec));
        }
        modules_.clear();
    }
    for (auto& rec : leftovers) {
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

        if (!parsed.features.supported_for_execution) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature, parsed.features.unsupported_reason));
        }

        // Pre-validate and resolve every PE import strictly against deny-by-default HostImportRegistry.
        struct ResolvedImport {
            std::uint32_t iat_rva{0};
            core::HostVirtAddr target{0};
        };
        std::vector<ResolvedImport> resolved_imports;
        for (const auto& mod : parsed.imports) {
            for (const auto& sym : mod.symbols) {
                if (sym.by_ordinal) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::UnsupportedFeature,
                        "PE ordinal imports are unsupported"));
                }
                const auto resolved = imports.resolve(mod.module_name, sym.name);
                if (!resolved.has_value()) {
                    return std::unexpected(resolved.error());
                }
                resolved_imports.push_back(ResolvedImport{
                    .iat_rva = sym.iat_rva.value,
                    .target = resolved.value(),
                });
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

        // Transactional rollback guard for all allocated VA/physical/unwind resources.
        memory::VaHandle image_va_handle{};
        UnwindTableHandle unwind_handle{};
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
        });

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
        const ModuleHandle mod_handle{next_module_id_.fetch_add(1, std::memory_order_relaxed)};

        LoadedModuleRecord rec{};
        rec.handle = mod_handle;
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

        for (const auto& exp : parsed.exports) {
            if (!exp.is_forwarded && !exp.name.empty()) {
                rec.exports.emplace(
                    exp.name,
                    core::GuestVirtAddr{actual_guest_base.value() + exp.target_rva.value});
            }
        }

        {
            std::scoped_lock lock(mutex_);
            modules_.emplace(mod_handle.value(), std::move(rec));
        }

        cleanup.release();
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
        extracted = std::move(it->second);
        modules_.erase(it);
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
        .preferred_base = r.preferred_base,
        .actual_guest_base = r.actual_guest_base,
        .actual_host_base = r.actual_host_base,
        .mapped_size = r.mapped_size,
        .entry_point = r.entry_point,
        .was_relocated = r.was_relocated,
        .has_registered_unwind = r.unwind_handle.is_valid(),
        .active_execution_count = r.active_execution_count,
        .sections = r.sections,
    };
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
