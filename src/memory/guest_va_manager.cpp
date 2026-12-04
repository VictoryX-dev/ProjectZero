// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/memory/guest_va_manager.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"

namespace pz::memory {

namespace {

constexpr bool access_satisfies(
    platform::vm::PageAccess actual,
    platform::vm::PageAccess required) noexcept {
    using platform::vm::PageAccess;
    if (required == PageAccess::NoAccess) {
        return true;
    }
    switch (actual) {
        case PageAccess::NoAccess:
            return false;
        case PageAccess::ReadOnly:
            return required == PageAccess::ReadOnly;
        case PageAccess::ReadWrite:
            return required == PageAccess::ReadOnly || required == PageAccess::ReadWrite;
        case PageAccess::ExecuteRead:
            return required == PageAccess::ReadOnly || required == PageAccess::ExecuteRead;
        case PageAccess::ExecuteReadWrite:
            return true;
    }
    return false;
}

constexpr std::string_view kPoisonedErrorMsg =
    "VA range is fail-closed poisoned after irrecoverable OS rollback failure";

}  // namespace

VaPinGuard::~VaPinGuard() noexcept {
    release();
}

VaPinGuard::VaPinGuard(VaPinGuard&& other) noexcept
    : mgr_(std::exchange(other.mgr_, nullptr)),
      handle_(std::exchange(other.handle_, VaHandle{})) {}

VaPinGuard& VaPinGuard::operator=(VaPinGuard&& other) noexcept {
    if (this != &other) {
        release();
        mgr_ = std::exchange(other.mgr_, nullptr);
        handle_ = std::exchange(other.handle_, VaHandle{});
    }
    return *this;
}

void VaPinGuard::release() noexcept {
    if (mgr_ != nullptr && handle_.is_valid()) {
        mgr_->unpin_allocation(handle_);
    }
    mgr_ = nullptr;
    handle_ = VaHandle{};
}

GuestVaManager::GuestVaManager(
    AddressingMode mode,
    core::GuestVirtAddr guest_base,
    core::HostVirtAddr host_base,
    core::ByteSize aperture_size,
    MemoryBudgetTracker& budget,
    PhysicalMemoryManager& physical_mgr,
    std::shared_ptr<IOsMemoryProvider> os_provider) noexcept
    : mode_(mode),
      guest_aperture_base_(guest_base),
      host_aperture_base_(host_base),
      aperture_size_(aperture_size),
      budget_(budget),
      physical_mgr_(physical_mgr),
      os_provider_(std::move(os_provider)) {}

core::Result<std::unique_ptr<GuestVaManager>> GuestVaManager::create(
    const GuestVaConfig& config,
    MemoryBudgetTracker& budget,
    PhysicalMemoryManager& physical_mgr,
    std::shared_ptr<IOsMemoryProvider> os_provider) noexcept {
    const std::uint64_t alloc_gran = platform::vm::system_allocation_granularity();
    if (config.aperture_size.is_zero() || !core::is_aligned(config.aperture_size.value(), alloc_gran)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "aperture_size must be non-zero and aligned to allocation granularity"));
    }
    if (config.partition_count == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "partition_count must be >= 1"));
    }

    if (config.mode == AddressingMode::ApertureRebased) {
        if (!core::is_aligned(config.rebased_guest_base.value(), alloc_gran)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "rebased_guest_base must be aligned to allocation granularity"));
        }
        if (const auto end =
                core::checked_add(config.rebased_guest_base.value(), config.aperture_size.value());
            !end.has_value()) {
            return std::unexpected(end.error());
        }
    }

    std::shared_ptr<IOsMemoryProvider> provider =
        os_provider ? std::move(os_provider) : std::make_shared<Win32OsMemoryProvider>();

    const auto reserved = provider->reserve_placeholder_aperture(config.aperture_size);
    if (!reserved.has_value()) {
        return std::unexpected(reserved.error());
    }
    const core::HostVirtAddr host_base = reserved.value();
    const core::GuestVirtAddr guest_base =
        (config.mode == AddressingMode::DirectIdentity)
            ? core::GuestVirtAddr{host_base.value()}
            : config.rebased_guest_base;

    const std::uint64_t total_gran_units = config.aperture_size.value() / alloc_gran;
    const std::uint32_t effective_partitions = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(config.partition_count, total_gran_units));

    std::unique_ptr<GuestVaManager> mgr;
    try {
        mgr.reset(new GuestVaManager(
            config.mode,
            guest_base,
            host_base,
            config.aperture_size,
            budget,
            physical_mgr,
            provider));
        mgr->partitions_.reserve(effective_partitions);
    } catch (const std::bad_alloc&) {
        (void)provider->release_virtual(host_base);
        return std::unexpected(
            core::Error::make(core::ErrorCategory::OutOfMemory, "failed to allocate GuestVaManager"));
    }

    // Split root aperture placeholder into per-partition standalone placeholders so partitions
    // can split/map/unmap/coalesce independently without cross-partition OS contention.
    std::vector<std::uint64_t> split_bases;
    split_bases.reserve(effective_partitions);

    for (std::uint32_t p = 0; p < effective_partitions; ++p) {
        const std::uint64_t start_unit = (static_cast<std::uint64_t>(p) * total_gran_units) /
                                         static_cast<std::uint64_t>(effective_partitions);
        const std::uint64_t end_unit = (static_cast<std::uint64_t>(p + 1u) * total_gran_units) /
                                       static_cast<std::uint64_t>(effective_partitions);
        const std::uint64_t part_offset = start_unit * alloc_gran;
        const std::uint64_t part_size = (end_unit - start_unit) * alloc_gran;
        const std::uint64_t part_host = host_base.value() + part_offset;
        const std::uint64_t part_guest = guest_base.value() + part_offset;

        if (p + 1u < effective_partitions) {
            if (const auto sp = mgr->os_provider_->split_placeholder(
                    core::HostVirtAddr{part_host}, core::ByteSize{part_size});
                !sp.has_value()) {
                // Release every standalone placeholder created so far plus the remaining tail.
                for (const std::uint64_t b : split_bases) {
                    (void)mgr->os_provider_->release_virtual(core::HostVirtAddr{b});
                }
                (void)mgr->os_provider_->release_virtual(core::HostVirtAddr{part_host});
                // Clear partitions so ~GuestVaManager does not double-free.
                mgr->partitions_.clear();
                return std::unexpected(sp.error());
            }
        }
        split_bases.push_back(part_host);

        try {
            auto part = std::make_unique<Partition>();
            part->guest_base = part_guest;
            part->host_base = part_host;
            part->size = part_size;
            part->segments.push_back(VaSegment{
                .guest_base = part_guest,
                .size = part_size,
                .state = VaSegmentState::Free,
            });
            part->placeholders.push_back(PlaceholderSpan{
                .host_base = part_host,
                .size = part_size,
                .mapped = false,
            });
            mgr->partitions_.push_back(std::move(part));
        } catch (const std::bad_alloc&) {
            for (const std::uint64_t b : split_bases) {
                (void)mgr->os_provider_->release_virtual(core::HostVirtAddr{b});
            }
            if (p + 1u < effective_partitions) {
                (void)mgr->os_provider_->release_virtual(core::HostVirtAddr{part_host + part_size});
            }
            mgr->partitions_.clear();
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to initialize VA partitions"));
        }
    }

    return mgr;
}

GuestVaManager::~GuestVaManager() noexcept {
    // Release all active allocations' budget, unmap any active views, and release every standalone
    // placeholder so zero VA space leaks.
    for (auto& part_ptr : partitions_) {
        if (!part_ptr) {
            continue;
        }
        Partition& part = *part_ptr;
        std::unique_lock lock(part.mutex);

        for (const auto& alloc : part.allocs) {
            if (alloc.alive) {
                budget_.release_guest_va(core::ByteSize{alloc.size});
            }
        }
        part.allocs.clear();
        part.free_slots.clear();

        for (auto& ph : part.placeholders) {
            if (ph.mapped) {
                (void)os_provider_->unmap_section_view_preserve_placeholder(
                    core::HostVirtAddr{ph.host_base});
                physical_mgr_.release_mapping(ph.backing_id, ph.view_token);
                ph.mapped = false;
            }
        }

        for (const auto& ph : part.placeholders) {
            (void)os_provider_->release_virtual(core::HostVirtAddr{ph.host_base});
        }
        part.placeholders.clear();
        part.segments.clear();
    }
}

std::uint32_t GuestVaManager::partition_index_for_guest(std::uint64_t guest_addr) const noexcept {
    const std::size_t n = partitions_.size();
    std::size_t lo = 0;
    std::size_t hi = n;
    while (lo + 1 < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (partitions_[mid]->guest_base <= guest_addr) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    return static_cast<std::uint32_t>(lo);
}

core::Result<VaHandle> GuestVaManager::allocate_handle_slot(
    Partition& home,
    std::uint32_t home_idx,
    std::uint64_t guest_base,
    std::uint64_t size,
    std::uint32_t end_partition) noexcept {
    try {
        std::uint32_t slot = 0;
        if (!home.free_slots.empty()) {
            slot = home.free_slots.back();
            home.free_slots.pop_back();
            auto& rec = home.allocs[slot];
            rec.generation = (rec.generation == 0) ? 1ULL : (rec.generation + 1ULL);
            rec.guest_base = guest_base;
            rec.size = size;
            rec.end_partition = end_partition;
            rec.pin_count = 0;
            rec.alive = true;
            rec.poisoned = false;
            return make_handle(home_idx, slot, rec.generation);
        }

        slot = static_cast<std::uint32_t>(home.allocs.size());
        home.allocs.push_back(AllocationRecord{
            .generation = 1ULL,
            .guest_base = guest_base,
            .size = size,
            .end_partition = end_partition,
            .pin_count = 0,
            .alive = true,
            .poisoned = false,
        });
        return make_handle(home_idx, slot, 1ULL);
    } catch (const std::bad_alloc&) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::OutOfMemory, "failed to allocate VA handle"));
    }
}

void GuestVaManager::retire_handle_slot(Partition& home, std::uint32_t slot) noexcept {
    if (slot >= home.allocs.size()) {
        return;
    }
    auto& rec = home.allocs[slot];
    if (!rec.alive) {
        return;
    }
    rec.alive = false;
    ++rec.generation;
    try {
        home.free_slots.push_back(slot);
    } catch (...) {
        // Worst case: slot is not recycled, still safely retired.
    }
}

void GuestVaManager::replace_segments_in_range(
    std::vector<VaSegment>& segments,
    std::uint64_t range_start,
    std::uint64_t range_end,
    const VaSegment& replacement) {
    std::vector<VaSegment> out;
    out.reserve(segments.size() + 2);

    bool inserted = false;
    for (const auto& seg : segments) {
        const std::uint64_t seg_end = seg.guest_base + seg.size;
        if (seg_end <= range_start) {
            out.push_back(seg);
        } else if (seg.guest_base >= range_end) {
            if (!inserted) {
                out.push_back(replacement);
                inserted = true;
            }
            out.push_back(seg);
        } else {
            // Overlapping segment.
            if (seg.guest_base < range_start) {
                auto left = seg;
                left.size = range_start - seg.guest_base;
                out.push_back(left);
            }
            if (!inserted) {
                out.push_back(replacement);
                inserted = true;
            }
            if (seg_end > range_end) {
                auto right = seg;
                const std::uint64_t delta = range_end - seg.guest_base;
                right.guest_base = range_end;
                right.size = seg_end - range_end;
                if (right.state == VaSegmentState::Mapped) {
                    right.backing_offset += delta;
                }
                out.push_back(right);
            }
        }
    }
    if (!inserted) {
        out.push_back(replacement);
    }

    // Coalesce adjacent identical Free or identical ReservedUnmapped (same owner) segments.
    std::vector<VaSegment> merged;
    merged.reserve(out.size());
    for (const auto& s : out) {
        if (!merged.empty()) {
            auto& prev = merged.back();
            const bool same_free = (prev.state == VaSegmentState::Free && s.state == VaSegmentState::Free);
            const bool same_reserved = (prev.state == VaSegmentState::ReservedUnmapped &&
                                        s.state == VaSegmentState::ReservedUnmapped &&
                                        prev.owning_allocation == s.owning_allocation);
            if ((same_free || same_reserved) && (prev.guest_base + prev.size == s.guest_base)) {
                prev.size += s.size;
                continue;
            }
        }
        merged.push_back(s);
    }

    segments = std::move(merged);
}

bool GuestVaManager::range_is_all_state(
    const std::vector<VaSegment>& segments,
    std::uint64_t range_start,
    std::uint64_t range_end,
    VaSegmentState expected_state,
    VaHandle required_owner,
    bool check_owner) noexcept {
    std::uint64_t cursor = range_start;
    for (const auto& seg : segments) {
        const std::uint64_t seg_end = seg.guest_base + seg.size;
        if (seg_end <= cursor) {
            continue;
        }
        if (seg.guest_base > cursor) {
            return false;
        }
        if (seg.state != expected_state) {
            return false;
        }
        if (check_owner && seg.owning_allocation != required_owner) {
            return false;
        }
        cursor = std::min(seg_end, range_end);
        if (cursor >= range_end) {
            return true;
        }
    }
    return cursor >= range_end;
}

core::Result<VaHandle> GuestVaManager::reserve(const VaReserveParams& params) noexcept {
    const std::uint64_t page_sz = platform::vm::system_page_size();
    const std::uint64_t alloc_gran = platform::vm::system_allocation_granularity();

    if (params.size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "VA reserve size must be non-zero"));
    }
    if (!core::is_aligned(params.size.value(), page_sz)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation, "VA reserve size must be page-aligned"));
    }

    std::uint64_t align = params.alignment;
    if (align == 0) {
        if (params.fixed_guest_address.value() == 0 &&
            core::is_aligned(params.size.value(), alloc_gran)) {
            align = alloc_gran;
        } else {
            align = page_sz;
        }
    } else if (!core::is_power_of_two(align) || align < page_sz) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "VA reserve alignment must be a power of two >= system page size"));
    }

    const std::uint64_t ap_start = guest_aperture_base_.value();
    const std::uint64_t ap_end = ap_start + aperture_size_.value();

    // Fixed-address reservation path.
    if (params.fixed_guest_address.value() != 0) {
        const std::uint64_t req_start = params.fixed_guest_address.value();
        if (!core::is_aligned(req_start, align)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "fixed_guest_address does not satisfy requested alignment"));
        }
        const auto req_end_res = core::checked_add(req_start, params.size.value());
        if (!req_end_res.has_value()) {
            return std::unexpected(req_end_res.error());
        }
        const std::uint64_t req_end = req_end_res.value();
        if (req_start < ap_start || req_end > ap_end) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds,
                "fixed_guest_address range lies outside guest aperture"));
        }

        const std::uint32_t p_first = partition_index_for_guest(req_start);
        const std::uint32_t p_last = partition_index_for_guest(req_end - 1);

        std::vector<std::unique_lock<ContentionSharedMutex>> locks;
        locks.reserve(static_cast<std::size_t>(p_last - p_first + 1u));
        for (std::uint32_t p = p_first; p <= p_last; ++p) {
            locks.emplace_back(partitions_[p]->mutex);
        }

        for (std::uint32_t p = p_first; p <= p_last; ++p) {
            const auto& part = *partitions_[p];
            const std::uint64_t s = std::max(req_start, part.guest_base);
            const std::uint64_t e = std::min(req_end, part.guest_base + part.size);
            if (!range_is_all_state(part.segments, s, e, VaSegmentState::Free, {}, false)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState,
                    "requested fixed_guest_address range is already reserved"));
            }
        }

        if (const auto st = budget_.try_reserve_guest_va(params.size); !st.has_value()) {
            return std::unexpected(st.error());
        }

        const auto handle_res =
            allocate_handle_slot(*partitions_[p_first], p_first, req_start, params.size.value(), p_last);
        if (!handle_res.has_value()) {
            budget_.release_guest_va(params.size);
            return std::unexpected(handle_res.error());
        }

        try {
            for (std::uint32_t p = p_first; p <= p_last; ++p) {
                auto& part = *partitions_[p];
                const std::uint64_t s = std::max(req_start, part.guest_base);
                const std::uint64_t e = std::min(req_end, part.guest_base + part.size);
                replace_segments_in_range(
                    part.segments,
                    s,
                    e,
                    VaSegment{
                        .guest_base = s,
                        .size = e - s,
                        .state = VaSegmentState::ReservedUnmapped,
                        .owning_allocation = handle_res.value(),
                    });
            }
        } catch (const std::bad_alloc&) {
            retire_handle_slot(*partitions_[p_first], handle_slot(handle_res.value()));
            budget_.release_guest_va(params.size);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to update VA segment table"));
        }

        return handle_res.value();
    }

    // Fast path: probe partitions round-robin for a single-partition fit (zero global lock!).
    const std::size_t num_parts = partitions_.size();
    const std::size_t start_part =
        static_cast<std::size_t>(reserve_cursor_.fetch_add(1, std::memory_order_relaxed)) %
        num_parts;

    for (std::size_t step = 0; step < num_parts; ++step) {
        const auto p = static_cast<std::uint32_t>((start_part + step) % num_parts);
        auto& part = *partitions_[p];
        if (params.size.value() > part.size) {
            continue;
        }

        std::unique_lock lock(part.mutex);
        for (const auto& seg : part.segments) {
            if (seg.state != VaSegmentState::Free || seg.size < params.size.value()) {
                continue;
            }
            const auto aligned_res = core::align_up(seg.guest_base, align);
            if (!aligned_res.has_value()) {
                continue;
            }
            const std::uint64_t cand_start = aligned_res.value();
            const std::uint64_t seg_end = seg.guest_base + seg.size;
            if (cand_start < seg_end && (seg_end - cand_start) >= params.size.value()) {
                if (const auto st = budget_.try_reserve_guest_va(params.size); !st.has_value()) {
                    return std::unexpected(st.error());
                }
                const auto handle_res =
                    allocate_handle_slot(part, p, cand_start, params.size.value(), p);
                if (!handle_res.has_value()) {
                    budget_.release_guest_va(params.size);
                    return std::unexpected(handle_res.error());
                }
                try {
                    replace_segments_in_range(
                        part.segments,
                        cand_start,
                        cand_start + params.size.value(),
                        VaSegment{
                            .guest_base = cand_start,
                            .size = params.size.value(),
                            .state = VaSegmentState::ReservedUnmapped,
                            .owning_allocation = handle_res.value(),
                        });
                } catch (const std::bad_alloc&) {
                    retire_handle_slot(part, handle_slot(handle_res.value()));
                    budget_.release_guest_va(params.size);
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfMemory, "failed to update VA segment table"));
                }
                return handle_res.value();
            }
        }
    }

    // Slow path: multi-partition spanning reservation (lock all partitions in ascending order).
    std::vector<std::unique_lock<ContentionSharedMutex>> all_locks;
    all_locks.reserve(num_parts);
    for (std::size_t p = 0; p < num_parts; ++p) {
        all_locks.emplace_back(partitions_[p]->mutex);
    }

    bool have_run = false;
    std::uint64_t run_start = 0;
    std::uint64_t run_end = 0;

    for (std::size_t p = 0; p < num_parts; ++p) {
        for (const auto& seg : partitions_[p]->segments) {
            if (seg.state == VaSegmentState::Free) {
                if (!have_run || seg.guest_base != run_end) {
                    run_start = seg.guest_base;
                    run_end = seg.guest_base + seg.size;
                    have_run = true;
                } else {
                    run_end += seg.size;
                }

                const auto aligned_res = core::align_up(run_start, align);
                if (aligned_res.has_value() && aligned_res.value() < run_end &&
                    (run_end - aligned_res.value()) >= params.size.value()) {
                    const std::uint64_t cand_start = aligned_res.value();
                    const std::uint64_t cand_end = cand_start + params.size.value();
                    const std::uint32_t p_first = partition_index_for_guest(cand_start);
                    const std::uint32_t p_last = partition_index_for_guest(cand_end - 1);

                    if (const auto st = budget_.try_reserve_guest_va(params.size); !st.has_value()) {
                        return std::unexpected(st.error());
                    }
                    const auto handle_res = allocate_handle_slot(
                        *partitions_[p_first], p_first, cand_start, params.size.value(), p_last);
                    if (!handle_res.has_value()) {
                        budget_.release_guest_va(params.size);
                        return std::unexpected(handle_res.error());
                    }
                    try {
                        for (std::uint32_t idx = p_first; idx <= p_last; ++idx) {
                            auto& part = *partitions_[idx];
                            const std::uint64_t s = std::max(cand_start, part.guest_base);
                            const std::uint64_t e = std::min(cand_end, part.guest_base + part.size);
                            replace_segments_in_range(
                                part.segments,
                                s,
                                e,
                                VaSegment{
                                    .guest_base = s,
                                    .size = e - s,
                                    .state = VaSegmentState::ReservedUnmapped,
                                    .owning_allocation = handle_res.value(),
                                });
                        }
                    } catch (const std::bad_alloc&) {
                        retire_handle_slot(*partitions_[p_first], handle_slot(handle_res.value()));
                        budget_.release_guest_va(params.size);
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::OutOfMemory, "failed to update VA segment table"));
                    }
                    return handle_res.value();
                }
            } else {
                have_run = false;
            }
        }
    }

    return std::unexpected(core::Error::make(
        core::ErrorCategory::OutOfMemory, "insufficient contiguous guest VA space"));
}

core::Status GuestVaManager::isolate_free_placeholder(
    Partition& part,
    std::uint64_t target_host,
    std::uint64_t target_size,
    std::size_t& out_idx,
    bool& out_did_split,
    std::uint64_t& out_orig_base,
    std::uint64_t& out_orig_size) noexcept {
    out_did_split = false;
    const std::uint64_t target_end = target_host + target_size;

    for (std::size_t i = 0; i < part.placeholders.size(); ++i) {
        const auto ph = part.placeholders[i];
        const std::uint64_t ph_end = ph.host_base + ph.size;
        if (ph.host_base <= target_host && target_end <= ph_end) {
            if (ph.mapped) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState, "target placeholder is already mapped"));
            }

            out_orig_base = ph.host_base;
            out_orig_size = ph.size;

            if (ph.host_base == target_host && ph.size == target_size) {
                // Already an exact standalone placeholder — never call MEM_PRESERVE_PLACEHOLDER.
                out_idx = i;
                out_did_split = false;
                return core::Status{};
            }

            if (const auto sp = os_provider_->split_placeholder(
                    core::HostVirtAddr{target_host}, core::ByteSize{target_size});
                !sp.has_value()) {
                return sp;
            }

            std::vector<PlaceholderSpan> pieces;
            pieces.reserve(3);
            std::size_t target_offset_in_pieces = 0;
            if (target_host > ph.host_base) {
                pieces.push_back(PlaceholderSpan{
                    .host_base = ph.host_base,
                    .size = target_host - ph.host_base,
                    .mapped = false,
                });
                target_offset_in_pieces = 1;
            }
            pieces.push_back(PlaceholderSpan{
                .host_base = target_host,
                .size = target_size,
                .mapped = false,
            });
            if (target_end < ph_end) {
                pieces.push_back(PlaceholderSpan{
                    .host_base = target_end,
                    .size = ph_end - target_end,
                    .mapped = false,
                });
            }

            try {
                part.placeholders.erase(part.placeholders.begin() + static_cast<std::ptrdiff_t>(i));
                part.placeholders.insert(
                    part.placeholders.begin() + static_cast<std::ptrdiff_t>(i),
                    pieces.begin(),
                    pieces.end());
            } catch (const std::bad_alloc&) {
                (void)os_provider_->coalesce_placeholders(
                    core::HostVirtAddr{ph.host_base}, core::ByteSize{ph.size});
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfMemory, "failed to update placeholder table"));
            }

            out_idx = i + target_offset_in_pieces;
            out_did_split = true;
            return core::Status{};
        }
    }

    return std::unexpected(core::Error::make(
        core::ErrorCategory::InvalidState, "no enclosing free placeholder found"));
}

core::Status GuestVaManager::coalesce_free_placeholders_around(
    Partition& part,
    std::size_t idx) noexcept {
    if (idx >= part.placeholders.size() || part.placeholders[idx].mapped) {
        return core::Status{};
    }

    std::size_t lo = idx;
    while (lo > 0 && !part.placeholders[lo - 1].mapped) {
        --lo;
    }
    std::size_t hi = idx;
    while (hi + 1 < part.placeholders.size() && !part.placeholders[hi + 1].mapped) {
        ++hi;
    }

    if (hi == lo) {
        return core::Status{};
    }

    const std::uint64_t merged_base = part.placeholders[lo].host_base;
    const std::uint64_t merged_end = part.placeholders[hi].host_base + part.placeholders[hi].size;
    const std::uint64_t merged_size = merged_end - merged_base;

    const auto res = os_provider_->coalesce_placeholders(
        core::HostVirtAddr{merged_base}, core::ByteSize{merged_size});
    if (!res.has_value()) {
        return res;
    }

    part.placeholders[lo] = PlaceholderSpan{
        .host_base = merged_base,
        .size = merged_size,
        .mapped = false,
    };
    part.placeholders.erase(
        part.placeholders.begin() + static_cast<std::ptrdiff_t>(lo + 1),
        part.placeholders.begin() + static_cast<std::ptrdiff_t>(hi + 1));
    return core::Status{};
}

void GuestVaManager::poison_allocation_unlocked(
    std::uint32_t p_home,
    std::uint32_t slot,
    VaHandle handle) noexcept {
    auto& alloc = partitions_[p_home]->allocs[slot];
    alloc.poisoned = true;
    const std::uint64_t alloc_start = alloc.guest_base;
    const std::uint64_t alloc_end = alloc_start + alloc.size;
    for (std::uint32_t p = p_home; p <= alloc.end_partition; ++p) {
        auto& part = *partitions_[p];
        const std::uint64_t ps = std::max(alloc_start, part.guest_base);
        const std::uint64_t pe = std::min(alloc_end, part.guest_base + part.size);
        try {
            replace_segments_in_range(
                part.segments,
                ps,
                pe,
                VaSegment{
                    .guest_base = ps,
                    .size = pe - ps,
                    .state = VaSegmentState::Poisoned,
                    .access = platform::vm::PageAccess::NoAccess,
                    .owning_allocation = handle,
                });
        } catch (const std::bad_alloc&) {
            for (auto& seg : part.segments) {
                if (seg.owning_allocation == handle) {
                    seg.state = VaSegmentState::Poisoned;
                    seg.access = platform::vm::PageAccess::NoAccess;
                }
            }
        }
    }
}

core::Status GuestVaManager::map_physical(
    VaHandle handle,
    core::ByteSize allocation_offset,
    core::ByteSize size,
    PhysicalAllocationId backing_id,
    core::ByteSize backing_offset,
    platform::vm::PageAccess access) noexcept {
    if (!handle.is_valid() || !backing_id.is_valid()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid handle or backing_id"));
    }
    if (size.is_zero()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "map size must be non-zero"));
    }

    const std::uint64_t page_sz = platform::vm::system_page_size();
    const std::uint64_t alloc_gran = platform::vm::system_allocation_granularity();
    if (!core::is_aligned(size.value(), page_sz)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "map size must be aligned to system page size"));
    }
    if (!core::is_aligned(backing_offset.value(), alloc_gran)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "backing_offset must be aligned to 64 KiB allocation granularity"));
    }

    const std::uint32_t p_home = handle_home_partition(handle);
    if (p_home >= partitions_.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle partition"));
    }

    std::vector<std::unique_lock<ContentionSharedMutex>> locks;
    locks.emplace_back(partitions_[p_home]->mutex);

    const std::uint32_t slot = handle_slot(handle);
    if (slot >= partitions_[p_home]->allocs.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown VaHandle"));
    }
    const AllocationRecord alloc = partitions_[p_home]->allocs[slot];
    if (!alloc.alive || alloc.generation != handle.generation) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, "stale or released VaHandle"));
    }
    if (alloc.poisoned) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, kPoisonedErrorMsg));
    }

    if (const auto sub = core::validate_subrange(
            alloc.size, allocation_offset.value(), size.value());
        !sub.has_value()) {
        return sub;
    }

    const std::uint64_t map_guest_start = alloc.guest_base + allocation_offset.value();
    const std::uint64_t map_guest_end = map_guest_start + size.value();
    if (!core::is_aligned(guest_to_host_u64(map_guest_start), page_sz)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "mapped target address must be aligned to system page size"));
    }

    for (std::uint32_t p = p_home + 1u; p <= alloc.end_partition; ++p) {
        locks.emplace_back(partitions_[p]->mutex);
    }

    const std::uint32_t p_first = partition_index_for_guest(map_guest_start);
    const std::uint32_t p_last = partition_index_for_guest(map_guest_end - 1);

    // Pre-validate all target segments are ReservedUnmapped and owned by handle.
    for (std::uint32_t p = p_first; p <= p_last; ++p) {
        const auto& part = *partitions_[p];
        const std::uint64_t s = std::max(map_guest_start, part.guest_base);
        const std::uint64_t e = std::min(map_guest_end, part.guest_base + part.size);
        if (!range_is_all_state(part.segments, s, e, VaSegmentState::ReservedUnmapped, handle, true)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "target range is not exclusively ReservedUnmapped under handle"));
        }
    }

    struct MappedSliceRecord {
        std::uint32_t partition{0};
        std::uint64_t guest_start{0};
        std::uint64_t host_start{0};
        std::uint64_t slice_size{0};
        std::uint64_t slice_backing_offset{0};
        std::uint64_t view_token{0};
        std::size_t placeholder_idx{0};
    };

    std::vector<MappedSliceRecord> mapped_slices;
    mapped_slices.reserve(static_cast<std::size_t>(p_last - p_first + 1u));

    auto rollback_slices = [&](bool already_failed) noexcept {
        bool rollback_failed = already_failed;
        for (auto it = mapped_slices.rbegin(); it != mapped_slices.rend(); ++it) {
            auto& part = *partitions_[it->partition];
            const auto unmap_st = os_provider_->unmap_section_view_preserve_placeholder(
                core::HostVirtAddr{it->host_start});
            if (!unmap_st.has_value()) {
                rollback_failed = true;
                continue;
            }
            physical_mgr_.release_mapping(backing_id, it->view_token);
            for (std::size_t i = 0; i < part.placeholders.size(); ++i) {
                if (part.placeholders[i].host_base == it->host_start) {
                    part.placeholders[i].mapped = false;
                    part.placeholders[i].backing_id = PhysicalAllocationId{};
                    part.placeholders[i].backing_offset = 0;
                    part.placeholders[i].view_token = 0;
                    if (!coalesce_free_placeholders_around(part, i).has_value()) {
                        rollback_failed = true;
                    }
                    break;
                }
            }
        }
        if (rollback_failed) {
            poison_allocation_unlocked(p_home, slot, handle);
        }
    };

    for (std::uint32_t p = p_first; p <= p_last; ++p) {
        auto& part = *partitions_[p];
        const std::uint64_t s = std::max(map_guest_start, part.guest_base);
        const std::uint64_t e = std::min(map_guest_end, part.guest_base + part.size);
        const std::uint64_t slice_size = e - s;
        const std::uint64_t slice_host = guest_to_host_u64(s);
        const std::uint64_t slice_backing_offset = backing_offset.value() + (s - map_guest_start);

        if (!core::is_aligned(slice_backing_offset, alloc_gran)) {
            rollback_slices(false);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "cross-partition backing slice offset must be 64 KiB aligned"));
        }

        const auto lease = physical_mgr_.acquire_mapping(
            backing_id,
            core::ByteSize{slice_backing_offset},
            core::ByteSize{slice_size},
            access);
        if (!lease.has_value()) {
            rollback_slices(false);
            return std::unexpected(lease.error());
        }

        std::size_t ph_idx = 0;
        bool did_split = false;
        std::uint64_t orig_base = 0;
        std::uint64_t orig_size = 0;
        if (const auto iso = isolate_free_placeholder(
                part, slice_host, slice_size, ph_idx, did_split, orig_base, orig_size);
            !iso.has_value()) {
            physical_mgr_.release_mapping(backing_id, lease.value().view_token);
            rollback_slices(false);
            return iso;
        }

        const auto mapped_addr = os_provider_->map_section_view(
            lease.value().section_handle,
            core::HostVirtAddr{slice_host},
            core::ByteSize{slice_backing_offset},
            core::ByteSize{slice_size},
            access);
        if (!mapped_addr.has_value()) {
            bool split_rb_failed = false;
            if (did_split) {
                if (!coalesce_free_placeholders_around(part, ph_idx).has_value()) {
                    split_rb_failed = true;
                }
            }
            physical_mgr_.release_mapping(backing_id, lease.value().view_token);
            rollback_slices(split_rb_failed);
            return std::unexpected(mapped_addr.error());
        }

        auto& ph = part.placeholders[ph_idx];
        ph.mapped = true;
        ph.backing_id = backing_id;
        ph.backing_offset = slice_backing_offset;
        ph.view_token = lease.value().view_token;
        ph.initial_access = access;

        mapped_slices.push_back(MappedSliceRecord{
            .partition = p,
            .guest_start = s,
            .host_start = slice_host,
            .slice_size = slice_size,
            .slice_backing_offset = slice_backing_offset,
            .view_token = lease.value().view_token,
            .placeholder_idx = ph_idx,
        });
    }

    // Commit segment table updates now that all OS mappings succeeded.
    try {
        for (const auto& sl : mapped_slices) {
            auto& part = *partitions_[sl.partition];
            replace_segments_in_range(
                part.segments,
                sl.guest_start,
                sl.guest_start + sl.slice_size,
                VaSegment{
                    .guest_base = sl.guest_start,
                    .size = sl.slice_size,
                    .state = VaSegmentState::Mapped,
                    .access = access,
                    .backing_id = backing_id,
                    .backing_offset = sl.slice_backing_offset,
                    .owning_allocation = handle,
                });
        }
    } catch (const std::bad_alloc&) {
        rollback_slices(false);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to commit mapped segment metadata"));
    }

    return core::Status{};
}

core::Status GuestVaManager::unmap_slices_transactional_unlocked(
    const std::vector<UnmapSlice>& slices,
    std::uint32_t p_home,
    std::uint32_t slot,
    VaHandle owner_handle) noexcept {
    if (slices.empty()) {
        return core::Status{};
    }

    const std::uint64_t alloc_gran = platform::vm::system_allocation_granularity();

    struct ViewOp {
        std::uint32_t partition{0};
        std::size_t placeholder_idx{0};
        PlaceholderSpan orig{};
        std::uint64_t cut_start{0};
        std::uint64_t cut_end{0};
        std::vector<VaSegment> orig_sub_segments{};
    };

    struct CompletedViewRollback {
        ViewOp op{};
        std::vector<std::uint64_t> survivor_host_bases{};
    };

    struct PartitionSnapshot {
        std::uint32_t partition{0};
        std::vector<PlaceholderSpan> orig_placeholders{};
    };

    // Snapshot placeholders once per touched partition before any mutation.
    std::vector<PartitionSnapshot> part_snapshots;
    auto ensure_partition_snapshot = [&](std::uint32_t p) {
        for (const auto& ps : part_snapshots) {
            if (ps.partition == p) {
                return;
            }
        }
        part_snapshots.push_back(PartitionSnapshot{
            .partition = p,
            .orig_placeholders = partitions_[p]->placeholders,
        });
    };

    auto restore_all_placeholders = [&]() noexcept {
        for (const auto& ps : part_snapshots) {
            partitions_[ps.partition]->placeholders = ps.orig_placeholders;
        }
    };

    auto restore_sub_protections = [&](const ViewOp& op,
                                       std::uint64_t r_host_start,
                                       std::uint64_t r_host_end,
                                       platform::vm::PageAccess mapped_base_access) noexcept -> bool {
        bool all_ok = true;
        for (const auto& seg : op.orig_sub_segments) {
            const std::uint64_t sh_start = guest_to_host_u64(seg.guest_base);
            const std::uint64_t sh_end = sh_start + seg.size;
            const std::uint64_t cs = std::max(sh_start, r_host_start);
            const std::uint64_t ce = std::min(sh_end, r_host_end);
            if (cs < ce && seg.access != mapped_base_access) {
                if (!os_provider_
                         ->protect_virtual(
                             core::HostVirtAddr{cs}, core::ByteSize{ce - cs}, seg.access)
                         .has_value()) {
                    all_ok = false;
                }
            }
        }
        return all_ok;
    };

    auto replace_placeholder_range = [](Partition& part,
                                        std::uint64_t r_base,
                                        std::uint64_t r_end,
                                        const std::vector<PlaceholderSpan>& pieces) noexcept {
        try {
            std::vector<PlaceholderSpan> out;
            out.reserve(part.placeholders.size() + pieces.size());
            bool inserted = false;
            for (const auto& ph : part.placeholders) {
                const std::uint64_t ph_end = ph.host_base + ph.size;
                if (ph_end <= r_base || ph.host_base >= r_end) {
                    if (!inserted && ph.host_base >= r_end) {
                        out.insert(out.end(), pieces.begin(), pieces.end());
                        inserted = true;
                    }
                    out.push_back(ph);
                } else if (!inserted) {
                    out.insert(out.end(), pieces.begin(), pieces.end());
                    inserted = true;
                }
            }
            if (!inserted) {
                out.insert(out.end(), pieces.begin(), pieces.end());
            }
            part.placeholders = std::move(out);
        } catch (const std::bad_alloc&) {
            for (auto& ph : part.placeholders) {
                if (ph.host_base >= r_base && ph.host_base < r_end) {
                    ph.mapped = false;
                }
            }
        }
    };

    auto make_unmapped_split_pieces = [](const ViewOp& op, bool split_active) {
        std::vector<PlaceholderSpan> pieces;
        const std::uint64_t v_base = op.orig.host_base;
        const std::uint64_t v_end = v_base + op.orig.size;
        if (!split_active) {
            pieces.push_back(
                PlaceholderSpan{.host_base = v_base, .size = op.orig.size, .mapped = false});
            return pieces;
        }
        if (op.cut_start > v_base) {
            pieces.push_back(
                PlaceholderSpan{.host_base = v_base, .size = op.cut_start - v_base, .mapped = false});
        }
        pieces.push_back(PlaceholderSpan{
            .host_base = op.cut_start, .size = op.cut_end - op.cut_start, .mapped = false});
        if (op.cut_end < v_end) {
            pieces.push_back(
                PlaceholderSpan{.host_base = op.cut_end, .size = v_end - op.cut_end, .mapped = false});
        }
        return pieces;
    };

    std::vector<CompletedViewRollback> completed;

    auto rollback_completed = [&](bool already_failed) noexcept {
        bool rollback_failed = already_failed;
        for (auto it = completed.rbegin(); it != completed.rend(); ++it) {
            const auto& rec = *it;
            auto& part = *partitions_[rec.op.partition];
            const std::uint64_t v_base = rec.op.orig.host_base;
            const std::uint64_t v_size = rec.op.orig.size;
            const std::uint64_t v_end = v_base + v_size;

            bool unmap_all_ok = true;
            for (const std::uint64_t sb : rec.survivor_host_bases) {
                if (!os_provider_
                         ->unmap_section_view_preserve_placeholder(core::HostVirtAddr{sb})
                         .has_value()) {
                    unmap_all_ok = false;
                    rollback_failed = true;
                }
            }

            bool coalesced_ok = true;
            if (!rec.survivor_host_bases.empty()) {
                if (!unmap_all_ok ||
                    !os_provider_
                         ->coalesce_placeholders(
                             core::HostVirtAddr{v_base}, core::ByteSize{v_size})
                         .has_value()) {
                    coalesced_ok = false;
                    rollback_failed = true;
                }
            }

            bool remapped_ok = false;
            if (coalesced_ok) {
                const auto sec = physical_mgr_.get_section_handle(rec.op.orig.backing_id);
                if (sec.has_value() &&
                    os_provider_
                        ->map_section_view(
                            sec.value(),
                            core::HostVirtAddr{v_base},
                            core::ByteSize{rec.op.orig.backing_offset},
                            core::ByteSize{v_size},
                            rec.op.orig.initial_access)
                        .has_value()) {
                    remapped_ok = true;
                    if (!restore_sub_protections(
                            rec.op, v_base, v_end, rec.op.orig.initial_access)) {
                        rollback_failed = true;
                    }
                } else {
                    rollback_failed = true;
                }
            }

            if (remapped_ok) {
                // Original OS view is mapped again under rec.op.orig.view_token.
                replace_placeholder_range(part, v_base, v_end, {rec.op.orig});
            } else {
                // Original view is NOT mapped; release its PhysicalMemoryManager lease so it
                // never leaks, and keep exact placeholder pieces for ~GuestVaManager cleanup.
                physical_mgr_.release_mapping(rec.op.orig.backing_id, rec.op.orig.view_token);
                if (unmap_all_ok) {
                    replace_placeholder_range(
                        part,
                        v_base,
                        v_end,
                        make_unmapped_split_pieces(
                            rec.op, !rec.survivor_host_bases.empty() && !coalesced_ok));
                }
            }
        }
        if (rollback_failed) {
            poison_allocation_unlocked(p_home, slot, owner_handle);
        } else {
            restore_all_placeholders();
        }
    };

    auto rollback_current_partial_op = [&](Partition& part,
                                           const ViewOp& op,
                                           void* section_handle,
                                           bool split_done,
                                           bool left_mapped,
                                           bool right_mapped) noexcept {
        const std::uint64_t v_base = op.orig.host_base;
        const std::uint64_t v_size = op.orig.size;
        const std::uint64_t v_end = v_base + v_size;
        bool rb_fail = false;
        bool unmap_ok = true;

        if (right_mapped) {
            if (!os_provider_
                     ->unmap_section_view_preserve_placeholder(core::HostVirtAddr{op.cut_end})
                     .has_value()) {
                unmap_ok = false;
                rb_fail = true;
            }
        }
        if (left_mapped) {
            if (!os_provider_
                     ->unmap_section_view_preserve_placeholder(core::HostVirtAddr{v_base})
                     .has_value()) {
                unmap_ok = false;
                rb_fail = true;
            }
        }

        bool coalesced_ok = true;
        if (split_done) {
            if (!unmap_ok ||
                !os_provider_
                     ->coalesce_placeholders(core::HostVirtAddr{v_base}, core::ByteSize{v_size})
                     .has_value()) {
                coalesced_ok = false;
                rb_fail = true;
            }
        }

        bool remapped_ok = false;
        if (coalesced_ok) {
            if (os_provider_
                    ->map_section_view(
                        section_handle,
                        core::HostVirtAddr{v_base},
                        core::ByteSize{op.orig.backing_offset},
                        core::ByteSize{v_size},
                        op.orig.initial_access)
                    .has_value()) {
                remapped_ok = true;
                if (!restore_sub_protections(op, v_base, v_end, op.orig.initial_access)) {
                    rb_fail = true;
                }
            } else {
                rb_fail = true;
            }
        }

        if (remapped_ok) {
            replace_placeholder_range(part, v_base, v_end, {op.orig});
        } else {
            physical_mgr_.release_mapping(op.orig.backing_id, op.orig.view_token);
            replace_placeholder_range(
                part, v_base, v_end, make_unmapped_split_pieces(op, split_done && !coalesced_ok));
        }

        rollback_completed(rb_fail);
    };

    // Phase 1: execute all OS unmap / split / survivor-remap operations across all slices.
    // PhysicalMemoryManager leases remain intact until Phase 2 so rollback always has live handles.
    for (const auto& sl : slices) {
        auto& part = *partitions_[sl.partition];
        ensure_partition_snapshot(sl.partition);

        const std::uint64_t unmap_host_start = guest_to_host_u64(sl.guest_start);
        const std::uint64_t unmap_host_end = guest_to_host_u64(sl.guest_end);

        std::vector<ViewOp> ops;
        for (std::size_t i = 0; i < part.placeholders.size(); ++i) {
            const auto& ph = part.placeholders[i];
            const std::uint64_t ph_end = ph.host_base + ph.size;
            if (!ph.mapped || ph_end <= unmap_host_start || ph.host_base >= unmap_host_end) {
                continue;
            }
            ViewOp op{};
            op.partition = sl.partition;
            op.placeholder_idx = i;
            op.orig = ph;
            op.cut_start = std::max(ph.host_base, unmap_host_start);
            op.cut_end = std::min(ph_end, unmap_host_end);

            const std::uint64_t v_guest_start = part.guest_base + (ph.host_base - part.host_base);
            const std::uint64_t v_guest_end = v_guest_start + ph.size;
            for (const auto& seg : part.segments) {
                const std::uint64_t seg_end = seg.guest_base + seg.size;
                if (seg_end <= v_guest_start || seg.guest_base >= v_guest_end) {
                    continue;
                }
                VaSegment clipped = seg;
                const std::uint64_t cs = std::max(seg.guest_base, v_guest_start);
                const std::uint64_t ce = std::min(seg_end, v_guest_end);
                clipped.guest_base = cs;
                clipped.size = ce - cs;
                op.orig_sub_segments.push_back(clipped);
            }
            ops.push_back(std::move(op));
        }

        // Process views from highest address to lowest so placeholder indices remain valid.
        for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
            const ViewOp& op = *it;
            const std::uint64_t v_base = op.orig.host_base;
            const std::uint64_t v_size = op.orig.size;
            const std::uint64_t v_end = v_base + v_size;
            const bool is_full_unmap = (op.cut_start == v_base && op.cut_end == v_end);

            if (is_full_unmap) {
                if (const auto st = os_provider_->unmap_section_view_preserve_placeholder(
                        core::HostVirtAddr{v_base});
                    !st.has_value()) {
                    rollback_completed(false);
                    return st;
                }
                completed.push_back(CompletedViewRollback{.op = op});
                part.placeholders[op.placeholder_idx].mapped = false;
                part.placeholders[op.placeholder_idx].backing_id = PhysicalAllocationId{};
                part.placeholders[op.placeholder_idx].backing_offset = 0;
                part.placeholders[op.placeholder_idx].view_token = 0;
            } else {
                const bool has_left = op.cut_start > v_base;
                const bool has_right = op.cut_end < v_end;
                const std::uint64_t left_size = has_left ? (op.cut_start - v_base) : 0;
                const std::uint64_t right_size = has_right ? (v_end - op.cut_end) : 0;
                const std::uint64_t right_backing_off =
                    op.orig.backing_offset + (op.cut_end - v_base);

                if (has_right && !core::is_aligned(right_backing_off, alloc_gran)) {
                    rollback_completed(false);
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::AlignmentViolation,
                        "partial unmap right survivor section offset must be 64 KiB aligned"));
                }

                const auto sec_res = physical_mgr_.get_section_handle(op.orig.backing_id);
                if (!sec_res.has_value()) {
                    rollback_completed(false);
                    return std::unexpected(sec_res.error());
                }
                void* const section_handle = sec_res.value();

                if (const auto unmap_st = os_provider_->unmap_section_view_preserve_placeholder(
                        core::HostVirtAddr{v_base});
                    !unmap_st.has_value()) {
                    rollback_completed(false);
                    return unmap_st;
                }

                if (const auto split_st = os_provider_->split_placeholder(
                        core::HostVirtAddr{op.cut_start}, core::ByteSize{op.cut_end - op.cut_start});
                    !split_st.has_value()) {
                    rollback_current_partial_op(part, op, section_handle, false, false, false);
                    return split_st;
                }

                bool left_mapped = false;
                if (has_left) {
                    const auto lm = os_provider_->map_section_view(
                        section_handle,
                        core::HostVirtAddr{v_base},
                        core::ByteSize{op.orig.backing_offset},
                        core::ByteSize{left_size},
                        op.orig.initial_access);
                    if (!lm.has_value()) {
                        rollback_current_partial_op(part, op, section_handle, true, false, false);
                        return std::unexpected(lm.error());
                    }
                    left_mapped = true;
                    if (!restore_sub_protections(
                            op, v_base, op.cut_start, op.orig.initial_access)) {
                        rollback_current_partial_op(part, op, section_handle, true, true, false);
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::PlatformWin32,
                            "failed to restore left survivor sub-page protections"));
                    }
                }

                if (has_right) {
                    const auto rm = os_provider_->map_section_view(
                        section_handle,
                        core::HostVirtAddr{op.cut_end},
                        core::ByteSize{right_backing_off},
                        core::ByteSize{right_size},
                        op.orig.initial_access);
                    if (!rm.has_value()) {
                        rollback_current_partial_op(
                            part, op, section_handle, true, left_mapped, false);
                        return std::unexpected(rm.error());
                    }
                    if (!restore_sub_protections(
                            op, op.cut_end, v_end, op.orig.initial_access)) {
                        rollback_current_partial_op(
                            part, op, section_handle, true, left_mapped, true);
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::PlatformWin32,
                            "failed to restore right survivor sub-page protections"));
                    }
                }

                std::vector<PlaceholderSpan> new_pieces;
                new_pieces.reserve(3);
                std::vector<std::uint64_t> surv_bases;
                if (has_left) {
                    surv_bases.push_back(v_base);
                    new_pieces.push_back(PlaceholderSpan{
                        .host_base = v_base,
                        .size = left_size,
                        .mapped = true,
                        .backing_id = op.orig.backing_id,
                        .backing_offset = op.orig.backing_offset,
                        .view_token = 0,
                        .initial_access = op.orig.initial_access,
                    });
                }
                new_pieces.push_back(PlaceholderSpan{
                    .host_base = op.cut_start,
                    .size = op.cut_end - op.cut_start,
                    .mapped = false,
                });
                if (has_right) {
                    surv_bases.push_back(op.cut_end);
                    new_pieces.push_back(PlaceholderSpan{
                        .host_base = op.cut_end,
                        .size = right_size,
                        .mapped = true,
                        .backing_id = op.orig.backing_id,
                        .backing_offset = right_backing_off,
                        .view_token = 0,
                        .initial_access = op.orig.initial_access,
                    });
                }

                part.placeholders.erase(
                    part.placeholders.begin() + static_cast<std::ptrdiff_t>(op.placeholder_idx));
                part.placeholders.insert(
                    part.placeholders.begin() + static_cast<std::ptrdiff_t>(op.placeholder_idx),
                    new_pieces.begin(),
                    new_pieces.end());

                completed.push_back(CompletedViewRollback{
                    .op = op,
                    .survivor_host_bases = std::move(surv_bases),
                });
            }
        }
    }

    // Phase 2: all OS operations across all partitions succeeded! Commit lease updates,
    // coalesce free placeholders, and update segment tables.
    auto is_writable = [](platform::vm::PageAccess a) noexcept {
        return a == platform::vm::PageAccess::ReadWrite ||
               a == platform::vm::PageAccess::ExecuteReadWrite;
    };
    auto is_executable = [](platform::vm::PageAccess a) noexcept {
        return a == platform::vm::PageAccess::ExecuteRead ||
               a == platform::vm::PageAccess::ExecuteReadWrite;
    };

    for (const auto& rec : completed) {
        auto& part = *partitions_[rec.op.partition];
        if (rec.survivor_host_bases.empty()) {
            physical_mgr_.release_mapping(rec.op.orig.backing_id, rec.op.orig.view_token);
        } else {
            std::vector<PhysicalMemoryManager::SurvivorSpec> surv_specs;
            for (const std::uint64_t sb : rec.survivor_host_bases) {
                for (const auto& ph : part.placeholders) {
                    if (ph.host_base == sb && ph.mapped) {
                        std::uint64_t w_bytes = 0;
                        std::uint64_t x_bytes = 0;
                        const std::uint64_t ph_end = ph.host_base + ph.size;
                        for (const auto& seg : rec.op.orig_sub_segments) {
                            const std::uint64_t sh_start = guest_to_host_u64(seg.guest_base);
                            const std::uint64_t sh_end = sh_start + seg.size;
                            const std::uint64_t cs = std::max(sh_start, ph.host_base);
                            const std::uint64_t ce = std::min(sh_end, ph_end);
                            if (cs < ce) {
                                if (is_writable(seg.access)) {
                                    w_bytes += (ce - cs);
                                }
                                if (is_executable(seg.access)) {
                                    x_bytes += (ce - cs);
                                }
                            }
                        }
                        surv_specs.push_back(PhysicalMemoryManager::SurvivorSpec{
                            .size = core::ByteSize{ph.size},
                            .writable_bytes = w_bytes,
                            .executable_bytes = x_bytes,
                        });
                        break;
                    }
                }
            }
            const auto new_tokens = physical_mgr_.replace_mapping_with_survivors(
                rec.op.orig.backing_id, rec.op.orig.view_token, surv_specs);
            for (std::size_t s = 0; s < rec.survivor_host_bases.size() && s < new_tokens.size();
                 ++s) {
                for (auto& ph : part.placeholders) {
                    if (ph.host_base == rec.survivor_host_bases[s] && ph.mapped) {
                        ph.view_token = new_tokens[s];
                        break;
                    }
                }
            }
        }
    }

    for (const auto& ps : part_snapshots) {
        auto& part = *partitions_[ps.partition];
        for (std::size_t i = 0; i < part.placeholders.size();) {
            if (!part.placeholders[i].mapped && i + 1 < part.placeholders.size() &&
                !part.placeholders[i + 1].mapped) {
                if (!coalesce_free_placeholders_around(part, i).has_value()) {
                    ++i;
                }
            } else {
                ++i;
            }
        }
    }

    try {
        for (const auto& sl : slices) {
            replace_segments_in_range(
                partitions_[sl.partition]->segments,
                sl.guest_start,
                sl.guest_end,
                VaSegment{
                    .guest_base = sl.guest_start,
                    .size = sl.guest_end - sl.guest_start,
                    .state = VaSegmentState::ReservedUnmapped,
                    .owning_allocation = owner_handle,
                });
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to update VA segments after unmap"));
    }

    return core::Status{};
}

core::Status GuestVaManager::unmap_range(
    VaHandle handle,
    core::ByteSize allocation_offset,
    core::ByteSize size) noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle"));
    }
    if (size.is_zero()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unmap size must be non-zero"));
    }
    const std::uint64_t page_sz = platform::vm::system_page_size();
    if (!core::is_aligned(size.value(), page_sz)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "unmap size must be aligned to system page size"));
    }

    const std::uint32_t p_home = handle_home_partition(handle);
    if (p_home >= partitions_.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle partition"));
    }

    std::vector<std::unique_lock<ContentionSharedMutex>> locks;
    locks.emplace_back(partitions_[p_home]->mutex);

    const std::uint32_t slot = handle_slot(handle);
    if (slot >= partitions_[p_home]->allocs.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown VaHandle"));
    }
    const AllocationRecord alloc = partitions_[p_home]->allocs[slot];
    if (!alloc.alive || alloc.generation != handle.generation) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, "stale or released VaHandle"));
    }
    if (alloc.poisoned) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, kPoisonedErrorMsg));
    }
    if (alloc.pin_count > 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "cannot unmap pinned VA allocation"));
    }

    if (const auto sub = core::validate_subrange(
            alloc.size, allocation_offset.value(), size.value());
        !sub.has_value()) {
        return sub;
    }

    const std::uint64_t unmap_guest_start = alloc.guest_base + allocation_offset.value();
    const std::uint64_t unmap_guest_end = unmap_guest_start + size.value();
    if (!core::is_aligned(guest_to_host_u64(unmap_guest_start), page_sz)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "unmap target address must be aligned to system page size"));
    }

    for (std::uint32_t p = p_home + 1u; p <= alloc.end_partition; ++p) {
        locks.emplace_back(partitions_[p]->mutex);
    }

    const std::uint32_t p_first = partition_index_for_guest(unmap_guest_start);
    const std::uint32_t p_last = partition_index_for_guest(unmap_guest_end - 1);

    for (std::uint32_t p = p_first; p <= p_last; ++p) {
        const auto& part = *partitions_[p];
        const std::uint64_t s = std::max(unmap_guest_start, part.guest_base);
        const std::uint64_t e = std::min(unmap_guest_end, part.guest_base + part.size);
        if (!range_is_all_state(part.segments, s, e, VaSegmentState::Mapped, handle, true)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState, "unmap range is not mapped under handle"));
        }
    }

    std::vector<UnmapSlice> slices;
    slices.reserve(static_cast<std::size_t>(p_last - p_first + 1u));
    for (std::uint32_t p = p_first; p <= p_last; ++p) {
        const auto& part = *partitions_[p];
        const std::uint64_t s = std::max(unmap_guest_start, part.guest_base);
        const std::uint64_t e = std::min(unmap_guest_end, part.guest_base + part.size);
        slices.push_back(UnmapSlice{.partition = p, .guest_start = s, .guest_end = e});
    }
    return unmap_slices_transactional_unlocked(slices, p_home, slot, handle);
}

core::Status GuestVaManager::release(VaHandle handle) noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle"));
    }
    const std::uint32_t p_home = handle_home_partition(handle);
    if (p_home >= partitions_.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle partition"));
    }

    std::vector<std::unique_lock<ContentionSharedMutex>> locks;
    locks.emplace_back(partitions_[p_home]->mutex);

    const std::uint32_t slot = handle_slot(handle);
    if (slot >= partitions_[p_home]->allocs.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown VaHandle"));
    }
    const AllocationRecord alloc = partitions_[p_home]->allocs[slot];
    if (!alloc.alive || alloc.generation != handle.generation) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, "stale or released VaHandle"));
    }
    if (alloc.poisoned) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, kPoisonedErrorMsg));
    }
    if (alloc.pin_count > 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "cannot release pinned VA allocation"));
    }

    for (std::uint32_t p = p_home + 1u; p <= alloc.end_partition; ++p) {
        locks.emplace_back(partitions_[p]->mutex);
    }

    const std::uint64_t alloc_start = alloc.guest_base;
    const std::uint64_t alloc_end = alloc_start + alloc.size;

    // Unmap any mapped segments inside this allocation transactionally across all partitions.
    std::vector<UnmapSlice> mapped_slices;
    for (std::uint32_t p = p_home; p <= alloc.end_partition; ++p) {
        const auto& part = *partitions_[p];
        const std::uint64_t ps = std::max(alloc_start, part.guest_base);
        const std::uint64_t pe = std::min(alloc_end, part.guest_base + part.size);

        for (const auto& seg : part.segments) {
            if (seg.state != VaSegmentState::Mapped) {
                continue;
            }
            const std::uint64_t cs = std::max(seg.guest_base, ps);
            const std::uint64_t ce = std::min(seg.guest_base + seg.size, pe);
            if (cs < ce) {
                if (!mapped_slices.empty() && mapped_slices.back().partition == p &&
                    mapped_slices.back().guest_end == cs) {
                    mapped_slices.back().guest_end = ce;
                } else {
                    mapped_slices.push_back(
                        UnmapSlice{.partition = p, .guest_start = cs, .guest_end = ce});
                }
            }
        }
    }
    if (!mapped_slices.empty()) {
        if (const auto st = unmap_slices_transactional_unlocked(mapped_slices, p_home, slot, handle);
            !st.has_value()) {
            return st;
        }
    }

    // Mark all segments Free across [p_home .. alloc.end_partition].
    try {
        for (std::uint32_t p = p_home; p <= alloc.end_partition; ++p) {
            auto& part = *partitions_[p];
            const std::uint64_t ps = std::max(alloc_start, part.guest_base);
            const std::uint64_t pe = std::min(alloc_end, part.guest_base + part.size);
            replace_segments_in_range(
                part.segments,
                ps,
                pe,
                VaSegment{
                    .guest_base = ps,
                    .size = pe - ps,
                    .state = VaSegmentState::Free,
                });
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::OutOfMemory, "failed to free VA segments"));
    }

    retire_handle_slot(*partitions_[p_home], slot);
    budget_.release_guest_va(core::ByteSize{alloc.size});
    return core::Status{};
}

core::Status GuestVaManager::protect_range(
    VaHandle handle,
    core::ByteSize allocation_offset,
    core::ByteSize size,
    platform::vm::PageAccess new_access) noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle"));
    }
    if (size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "protect size must be non-zero"));
    }
    const std::uint64_t page_sz = platform::vm::system_page_size();
    if (!core::is_aligned(allocation_offset.value(), page_sz) ||
        !core::is_aligned(size.value(), page_sz)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "protect offset and size must be page-aligned"));
    }

    const std::uint32_t p_home = handle_home_partition(handle);
    if (p_home >= partitions_.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle partition"));
    }

    std::vector<std::unique_lock<ContentionSharedMutex>> locks;
    locks.emplace_back(partitions_[p_home]->mutex);

    const std::uint32_t slot = handle_slot(handle);
    if (slot >= partitions_[p_home]->allocs.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown VaHandle"));
    }
    const AllocationRecord alloc = partitions_[p_home]->allocs[slot];
    if (!alloc.alive || alloc.generation != handle.generation) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, "stale or released VaHandle"));
    }
    if (alloc.poisoned) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, kPoisonedErrorMsg));
    }
    if (alloc.pin_count > 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "cannot protect pinned VA allocation"));
    }

    if (const auto sub = core::validate_subrange(
            alloc.size, allocation_offset.value(), size.value());
        !sub.has_value()) {
        return sub;
    }

    const std::uint64_t prot_start = alloc.guest_base + allocation_offset.value();
    const std::uint64_t prot_end = prot_start + size.value();
    for (std::uint32_t p = p_home + 1u; p <= alloc.end_partition; ++p) {
        locks.emplace_back(partitions_[p]->mutex);
    }

    const std::uint32_t p_first = partition_index_for_guest(prot_start);
    const std::uint32_t p_last = partition_index_for_guest(prot_end - 1);

    struct ProtTarget {
        std::uint32_t partition{0};
        std::uint64_t guest_start{0};
        std::uint64_t size{0};
        PhysicalAllocationId backing_id{};
        std::uint64_t backing_offset{0};
        std::uint64_t view_token{0};
        platform::vm::PageAccess prev_access{platform::vm::PageAccess::NoAccess};
    };

    std::vector<ProtTarget> targets;
    for (std::uint32_t p = p_first; p <= p_last; ++p) {
        const auto& part = *partitions_[p];
        const std::uint64_t ps = std::max(prot_start, part.guest_base);
        const std::uint64_t pe = std::min(prot_end, part.guest_base + part.size);
        if (!range_is_all_state(part.segments, ps, pe, VaSegmentState::Mapped, handle, true)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "cannot protect unmapped or unowned range"));
        }
        for (const auto& seg : part.segments) {
            const std::uint64_t cs = std::max(seg.guest_base, ps);
            const std::uint64_t ce = std::min(seg.guest_base + seg.size, pe);
            if (cs < ce) {
                const std::uint64_t cs_host = guest_to_host_u64(cs);
                const std::uint64_t ce_host = guest_to_host_u64(ce);
                for (const auto& ph : part.placeholders) {
                    if (!ph.mapped) {
                        continue;
                    }
                    const std::uint64_t ph_end = ph.host_base + ph.size;
                    const std::uint64_t hs = std::max(cs_host, ph.host_base);
                    const std::uint64_t he = std::min(ce_host, ph_end);
                    if (hs < he) {
                        const std::uint64_t gs = cs + (hs - cs_host);
                        targets.push_back(ProtTarget{
                            .partition = p,
                            .guest_start = gs,
                            .size = he - hs,
                            .backing_id = seg.backing_id,
                            .backing_offset = seg.backing_offset + (gs - seg.guest_base),
                            .view_token = ph.view_token,
                            .prev_access = seg.access,
                        });
                    }
                }
            }
        }
    }

    // Reserve W^X & max_access accounting transitions in PhysicalMemoryManager BEFORE OS
    // VirtualProtect so concurrent cross-partition map_physical cannot race past W^X!
    std::size_t accounted = 0;
    auto revert_accounting = [&](std::size_t count) noexcept {
        for (std::size_t r = count; r > 0; --r) {
            const auto& t = targets[r - 1];
            physical_mgr_.revert_protect_transition(
                t.backing_id, t.view_token, t.size, new_access, t.prev_access);
        }
    };

    for (; accounted < targets.size(); ++accounted) {
        const auto& t = targets[accounted];
        if (const auto st = physical_mgr_.apply_protect_transition(
                t.backing_id, t.view_token, t.size, t.prev_access, new_access);
            !st.has_value()) {
            revert_accounting(accounted);
            return st;
        }
    }

    std::size_t applied = 0;
    for (; applied < targets.size(); ++applied) {
        const auto& t = targets[applied];
        const auto res = os_provider_->protect_virtual(
            core::HostVirtAddr{guest_to_host_u64(t.guest_start)},
            core::ByteSize{t.size},
            new_access);
        if (!res.has_value()) {
            // Rollback previously protected subranges; poison allocation if rollback fails.
            bool rb_failed = false;
            for (std::size_t r = applied; r > 0; --r) {
                const auto& prev = targets[r - 1];
                if (!os_provider_
                         ->protect_virtual(
                             core::HostVirtAddr{guest_to_host_u64(prev.guest_start)},
                             core::ByteSize{prev.size},
                             prev.prev_access)
                         .has_value()) {
                    rb_failed = true;
                }
            }
            revert_accounting(accounted);
            if (rb_failed) {
                poison_allocation_unlocked(p_home, slot, handle);
            }
            return std::unexpected(res.error());
        }
    }

    try {
        for (const auto& t : targets) {
            replace_segments_in_range(
                partitions_[t.partition]->segments,
                t.guest_start,
                t.guest_start + t.size,
                VaSegment{
                    .guest_base = t.guest_start,
                    .size = t.size,
                    .state = VaSegmentState::Mapped,
                    .access = new_access,
                    .backing_id = t.backing_id,
                    .backing_offset = t.backing_offset,
                    .owning_allocation = handle,
                });
        }
    } catch (const std::bad_alloc&) {
        bool rb_failed = false;
        for (std::size_t r = targets.size(); r > 0; --r) {
            const auto& prev = targets[r - 1];
            if (!os_provider_
                     ->protect_virtual(
                         core::HostVirtAddr{guest_to_host_u64(prev.guest_start)},
                         core::ByteSize{prev.size},
                         prev.prev_access)
                     .has_value()) {
                rb_failed = true;
            }
        }
        revert_accounting(accounted);
        if (rb_failed) {
            poison_allocation_unlocked(p_home, slot, handle);
        }
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to update VA protection metadata"));
    }

    return core::Status{};
}

core::Result<VaHandle> GuestVaManager::split_allocation(
    VaHandle handle,
    core::ByteSize split_offset) noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle"));
    }
    const std::uint64_t page_sz = platform::vm::system_page_size();
    const std::uint64_t alloc_gran = platform::vm::system_allocation_granularity();
    if (split_offset.is_zero() || !core::is_aligned(split_offset.value(), page_sz)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "split_offset must be non-zero and page-aligned"));
    }

    const std::uint32_t p_home = handle_home_partition(handle);
    if (p_home >= partitions_.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle partition"));
    }

    std::vector<std::unique_lock<ContentionSharedMutex>> locks;
    locks.emplace_back(partitions_[p_home]->mutex);

    const std::uint32_t slot = handle_slot(handle);
    if (slot >= partitions_[p_home]->allocs.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown VaHandle"));
    }
    const AllocationRecord orig = partitions_[p_home]->allocs[slot];
    if (!orig.alive || orig.generation != handle.generation) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, "stale or released VaHandle"));
    }
    if (orig.poisoned) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, kPoisonedErrorMsg));
    }
    if (orig.pin_count > 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "cannot split pinned VA allocation"));
    }
    if (split_offset.value() >= orig.size) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "split_offset must be strictly less than allocation size"));
    }

    for (std::uint32_t p = p_home + 1u; p <= orig.end_partition; ++p) {
        locks.emplace_back(partitions_[p]->mutex);
    }

    const std::uint64_t split_guest = orig.guest_base + split_offset.value();
    const std::uint64_t orig_end = orig.guest_base + orig.size;
    const std::uint32_t p_split = partition_index_for_guest(split_guest);

    // If split_guest bisects a Mapped Win32 section view, require 64 KiB granularity alignment.
    const std::uint64_t split_host = guest_to_host_u64(split_guest);
    for (const auto& ph : partitions_[p_split]->placeholders) {
        if (ph.mapped && ph.host_base < split_host && split_host < ph.host_base + ph.size) {
            if (!core::is_aligned(split_host, alloc_gran)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::AlignmentViolation,
                    "splitting inside a mapped section view requires 64 KiB alignment"));
            }
        }
    }

    const std::uint32_t left_end_part = partition_index_for_guest(split_guest - 1);
    const auto right_handle_res = allocate_handle_slot(
        *partitions_[p_split], p_split, split_guest, orig_end - split_guest, orig.end_partition);
    if (!right_handle_res.has_value()) {
        return std::unexpected(right_handle_res.error());
    }
    const VaHandle right_handle = right_handle_res.value();

    // Update segments in [split_guest, orig_end) to be owned by right_handle.
    try {
        for (std::uint32_t p = p_split; p <= orig.end_partition; ++p) {
            auto& part = *partitions_[p];
            const std::uint64_t ps = std::max(split_guest, part.guest_base);
            const std::uint64_t pe = std::min(orig_end, part.guest_base + part.size);

            std::vector<VaSegment> updated;
            updated.reserve(part.segments.size() + 1);
            for (const auto& seg : part.segments) {
                const std::uint64_t seg_end = seg.guest_base + seg.size;
                if (seg_end <= ps || seg.guest_base >= pe) {
                    updated.push_back(seg);
                } else {
                    if (seg.guest_base < ps) {
                        auto left_piece = seg;
                        left_piece.size = ps - seg.guest_base;
                        updated.push_back(left_piece);
                    }
                    auto right_piece = seg;
                    const std::uint64_t rs = std::max(seg.guest_base, ps);
                    const std::uint64_t re = std::min(seg_end, pe);
                    if (right_piece.state == VaSegmentState::Mapped) {
                        right_piece.backing_offset += (rs - seg.guest_base);
                    }
                    right_piece.guest_base = rs;
                    right_piece.size = re - rs;
                    right_piece.owning_allocation = right_handle;
                    updated.push_back(right_piece);
                    if (seg_end > pe) {
                        auto tail_piece = seg;
                        if (tail_piece.state == VaSegmentState::Mapped) {
                            tail_piece.backing_offset += (pe - seg.guest_base);
                        }
                        tail_piece.guest_base = pe;
                        tail_piece.size = seg_end - pe;
                        updated.push_back(tail_piece);
                    }
                }
            }
            part.segments = std::move(updated);
        }
    } catch (const std::bad_alloc&) {
        retire_handle_slot(*partitions_[p_split], handle_slot(right_handle));
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to update VA segments on split"));
    }

    auto& left_rec = partitions_[p_home]->allocs[slot];
    left_rec.size = split_offset.value();
    left_rec.end_partition = left_end_part;

    return right_handle;
}

core::Result<VaHandle> GuestVaManager::merge_allocations(
    VaHandle left_handle,
    VaHandle right_handle) noexcept {
    if (!left_handle.is_valid() || !right_handle.is_valid() || left_handle == right_handle) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid handles for merge_allocations"));
    }

    const std::uint32_t p_left = handle_home_partition(left_handle);
    const std::uint32_t p_right = handle_home_partition(right_handle);
    if (p_left >= partitions_.size() || p_right >= partitions_.size() || p_left > p_right) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "left_handle must precede or share partition with right_handle"));
    }

    // Acquire partition locks in strictly ascending order!
    std::vector<std::unique_lock<ContentionSharedMutex>> locks;
    std::uint32_t highest_locked = p_left;
    locks.emplace_back(partitions_[p_left]->mutex);

    const std::uint32_t left_slot = handle_slot(left_handle);
    if (left_slot >= partitions_[p_left]->allocs.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown left VaHandle"));
    }
    const AllocationRecord left_rec = partitions_[p_left]->allocs[left_slot];
    if (!left_rec.alive || left_rec.generation != left_handle.generation) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, "stale left VaHandle"));
    }
    if (left_rec.poisoned) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, kPoisonedErrorMsg));
    }
    if (left_rec.pin_count > 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "cannot merge pinned VA allocation"));
    }

    const std::uint32_t target_after_left = std::max(left_rec.end_partition, p_right);
    for (std::uint32_t p = highest_locked + 1u; p <= target_after_left; ++p) {
        locks.emplace_back(partitions_[p]->mutex);
        highest_locked = p;
    }

    const std::uint32_t right_slot = handle_slot(right_handle);
    if (right_slot >= partitions_[p_right]->allocs.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown right VaHandle"));
    }
    const AllocationRecord right_rec = partitions_[p_right]->allocs[right_slot];
    if (!right_rec.alive || right_rec.generation != right_handle.generation) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, "stale right VaHandle"));
    }
    if (right_rec.poisoned) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, kPoisonedErrorMsg));
    }
    if (right_rec.pin_count > 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "cannot merge pinned VA allocation"));
    }

    for (std::uint32_t p = highest_locked + 1u; p <= right_rec.end_partition; ++p) {
        locks.emplace_back(partitions_[p]->mutex);
        highest_locked = p;
    }

    if (left_rec.guest_base + left_rec.size != right_rec.guest_base) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "allocations must be strictly contiguous to merge"));
    }

    const std::uint64_t right_start = right_rec.guest_base;
    const std::uint64_t right_end = right_start + right_rec.size;

    for (std::uint32_t p = p_right; p <= right_rec.end_partition; ++p) {
        auto& part = *partitions_[p];
        for (auto& seg : part.segments) {
            if (seg.guest_base >= right_start && seg.guest_base < right_end &&
                seg.owning_allocation == right_handle) {
                seg.owning_allocation = left_handle;
            }
        }
        // Coalesce adjacent ReservedUnmapped segments owned by left_handle inside this partition.
        std::vector<VaSegment> merged;
        merged.reserve(part.segments.size());
        for (const auto& s : part.segments) {
            if (!merged.empty() && merged.back().state == VaSegmentState::ReservedUnmapped &&
                s.state == VaSegmentState::ReservedUnmapped &&
                merged.back().owning_allocation == s.owning_allocation &&
                merged.back().guest_base + merged.back().size == s.guest_base) {
                merged.back().size += s.size;
            } else {
                merged.push_back(s);
            }
        }
        part.segments = std::move(merged);
    }

    auto& mutable_left = partitions_[p_left]->allocs[left_slot];
    mutable_left.size += right_rec.size;
    mutable_left.end_partition = right_rec.end_partition;

    retire_handle_slot(*partitions_[p_right], right_slot);
    return left_handle;
}

core::Result<VaSegmentInfo> GuestVaManager::lookup(core::GuestVirtAddr guest_addr) const noexcept {
    const std::uint64_t addr = guest_addr.value();
    const std::uint64_t ap_start = guest_aperture_base_.value();
    const std::uint64_t ap_end = ap_start + aperture_size_.value();
    if (addr < ap_start || addr >= ap_end) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "guest address lies outside aperture"));
    }

    const std::uint32_t p = partition_index_for_guest(addr);
    const auto& part = *partitions_[p];
    std::shared_lock lock(part.mutex);

    const auto it = std::upper_bound(
        part.segments.begin(),
        part.segments.end(),
        addr,
        [](std::uint64_t target, const VaSegment& seg) noexcept {
            return target < seg.guest_base;
        });
    if (it == part.segments.begin()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::OutOfBounds, "segment not found"));
    }
    const VaSegment& seg = *std::prev(it);
    if (addr >= seg.guest_base + seg.size) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::OutOfBounds, "segment not found"));
    }

    return VaSegmentInfo{
        .guest_base = core::GuestVirtAddr{seg.guest_base},
        .host_base = core::HostVirtAddr{guest_to_host_u64(seg.guest_base)},
        .size = core::ByteSize{seg.size},
        .state = seg.state,
        .access = seg.access,
        .backing_id = seg.backing_id,
        .backing_offset = core::ByteSize{seg.backing_offset},
        .owning_allocation = seg.owning_allocation,
    };
}

core::Result<VaSegmentInfo> GuestVaManager::query_allocation(VaHandle handle) const noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle"));
    }
    const std::uint32_t p_home = handle_home_partition(handle);
    if (p_home >= partitions_.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle partition"));
    }

    const auto& part = *partitions_[p_home];
    std::shared_lock lock(part.mutex);

    const std::uint32_t slot = handle_slot(handle);
    if (slot >= part.allocs.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown VaHandle"));
    }
    const AllocationRecord& rec = part.allocs[slot];
    if (!rec.alive || rec.generation != handle.generation) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, "stale or released VaHandle"));
    }

    VaSegmentInfo info{};
    info.guest_base = core::GuestVirtAddr{rec.guest_base};
    info.host_base = core::HostVirtAddr{guest_to_host_u64(rec.guest_base)};
    info.size = core::ByteSize{rec.size};
    info.state = rec.poisoned ? VaSegmentState::Poisoned : VaSegmentState::ReservedUnmapped;
    info.owning_allocation = handle;

    if (!rec.poisoned) {
        for (const auto& seg : part.segments) {
            if (seg.guest_base <= rec.guest_base && rec.guest_base < seg.guest_base + seg.size) {
                info.state = seg.state;
                info.access = seg.access;
                info.backing_id = seg.backing_id;
                info.backing_offset = core::ByteSize{seg.backing_offset};
                break;
            }
        }
    }

    return info;
}

core::Result<core::HostVirtAddr> GuestVaManager::translate(
    core::GuestVirtAddr guest_addr,
    core::ByteSize size,
    platform::vm::PageAccess required_access) const noexcept {
    if (size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "translate size must be non-zero"));
    }
    const auto end_res = core::checked_add(guest_addr.value(), size.value());
    if (!end_res.has_value()) {
        return std::unexpected(end_res.error());
    }

    const std::uint64_t start = guest_addr.value();
    const std::uint64_t end = end_res.value();
    const std::uint64_t ap_start = guest_aperture_base_.value();
    const std::uint64_t ap_end = ap_start + aperture_size_.value();

    if (start < ap_start || end > ap_end) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "guest address range lies outside aperture"));
    }

    const std::uint32_t p_first = partition_index_for_guest(start);
    const std::uint32_t p_last = partition_index_for_guest(end - 1);

    std::vector<std::shared_lock<ContentionSharedMutex>> locks;
    locks.reserve(static_cast<std::size_t>(p_last - p_first + 1u));
    for (std::uint32_t p = p_first; p <= p_last; ++p) {
        locks.emplace_back(partitions_[p]->mutex);
    }

    std::uint64_t cursor = start;
    for (std::uint32_t p = p_first; p <= p_last; ++p) {
        const auto& part = *partitions_[p];
        const std::uint64_t target_end = std::min(end, part.guest_base + part.size);

        auto it = std::upper_bound(
            part.segments.begin(),
            part.segments.end(),
            cursor,
            [](std::uint64_t target, const VaSegment& seg) noexcept {
                return target < seg.guest_base;
            });
        if (it == part.segments.begin()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState, "unmapped guest address"));
        }
        --it;

        while (cursor < target_end && it != part.segments.end()) {
            const VaSegment& seg = *it;
            if (seg.guest_base > cursor) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState, "gap in guest VA table"));
            }
            if (seg.state == VaSegmentState::Poisoned) {
                return std::unexpected(
                    core::Error::make(core::ErrorCategory::InvalidState, kPoisonedErrorMsg));
            }
            if (seg.state != VaSegmentState::Mapped) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState, "guest address range is not mapped"));
            }
            if (!access_satisfies(seg.access, required_access)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PermissionDenied,
                    "guest address range lacks required access permission"));
            }
            cursor = std::min(seg.guest_base + seg.size, target_end);
            ++it;
        }

        if (cursor < target_end) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState, "incomplete guest VA coverage"));
        }
    }

    return core::HostVirtAddr{guest_to_host_u64(start)};
}

core::Result<VaPinGuard> GuestVaManager::pin_allocation(VaHandle handle) noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle"));
    }
    const std::uint32_t p_home = handle_home_partition(handle);
    if (p_home >= partitions_.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle partition"));
    }

    auto& part = *partitions_[p_home];
    std::unique_lock lock(part.mutex);

    const std::uint32_t slot = handle_slot(handle);
    if (slot >= part.allocs.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown VaHandle"));
    }
    auto& rec = part.allocs[slot];
    if (!rec.alive || rec.generation != handle.generation) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, "stale or released VaHandle"));
    }
    if (rec.poisoned) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, kPoisonedErrorMsg));
    }
    if (rec.pin_count == std::numeric_limits<std::uint32_t>::max()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::ArithmeticOverflow, "VA pin_count overflow"));
    }
    ++rec.pin_count;
    return VaPinGuard{this, handle};
}

void GuestVaManager::unpin_allocation(VaHandle handle) noexcept {
    if (!handle.is_valid()) {
        return;
    }
    const std::uint32_t p_home = handle_home_partition(handle);
    if (p_home >= partitions_.size()) {
        return;
    }

    auto& part = *partitions_[p_home];
    std::unique_lock lock(part.mutex);
    const std::uint32_t slot = handle_slot(handle);
    if (slot >= part.allocs.size()) {
        return;
    }
    auto& rec = part.allocs[slot];
    if (rec.alive && rec.generation == handle.generation && rec.pin_count > 0) {
        --rec.pin_count;
    }
}

core::Result<std::uint32_t> GuestVaManager::pin_count(VaHandle handle) const noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle"));
    }
    const std::uint32_t p_home = handle_home_partition(handle);
    if (p_home >= partitions_.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid VaHandle partition"));
    }

    const auto& part = *partitions_[p_home];
    std::shared_lock lock(part.mutex);
    const std::uint32_t slot = handle_slot(handle);
    if (slot >= part.allocs.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "unknown VaHandle"));
    }
    const auto& rec = part.allocs[slot];
    if (!rec.alive || rec.generation != handle.generation) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidState, "stale or released VaHandle"));
    }
    return rec.pin_count;
}

LockContentionSnapshot GuestVaManager::contention_stats() const noexcept {
    LockContentionSnapshot total{};
    for (const auto& part_ptr : partitions_) {
        if (part_ptr) {
            total += part_ptr->mutex.snapshot();
        }
    }
    return total;
}

}  // namespace pz::memory
