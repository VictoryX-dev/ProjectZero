// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/memory/physical_memory.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"

namespace pz::memory {

namespace {

constexpr bool is_writable_access(platform::vm::PageAccess access) noexcept {
    return access == platform::vm::PageAccess::ReadWrite ||
           access == platform::vm::PageAccess::ExecuteReadWrite;
}

constexpr bool is_executable_access(platform::vm::PageAccess access) noexcept {
    return access == platform::vm::PageAccess::ExecuteRead ||
           access == platform::vm::PageAccess::ExecuteReadWrite;
}

constexpr bool access_allowed_by_max(
    platform::vm::PageAccess requested,
    platform::vm::PageAccess max_access) noexcept {
    using platform::vm::PageAccess;
    if (requested == PageAccess::NoAccess) {
        return true;
    }
    switch (max_access) {
        case PageAccess::NoAccess:
            return false;
        case PageAccess::ReadOnly:
            return requested == PageAccess::ReadOnly;
        case PageAccess::ReadWrite:
            return requested == PageAccess::ReadOnly || requested == PageAccess::ReadWrite;
        case PageAccess::ExecuteRead:
            return requested == PageAccess::ReadOnly || requested == PageAccess::ExecuteRead;
        case PageAccess::ExecuteReadWrite:
            return true;
    }
    return false;
}

}  // namespace

PhysicalMemoryManager::PhysicalMemoryManager(
    MemoryBudgetTracker& budget,
    std::shared_ptr<IOsMemoryProvider> os_provider)
    : budget_(budget),
      os_provider_(
          os_provider ? std::move(os_provider) : std::make_shared<Win32OsMemoryProvider>()) {}

PhysicalMemoryManager::~PhysicalMemoryManager() noexcept {
    std::vector<BackingEntry> leftovers;
    for (auto& shard : shards_) {
        std::scoped_lock lock(shard.mutex);
        for (auto& [key, entry] : shard.entries) {
            for (std::size_t i = 1; i < entry.active_views.size(); ++i) {
                budget_.release_alias_mapping(entry.active_views[i].size);
            }
            leftovers.push_back(std::move(entry));
        }
        shard.entries.clear();
    }
    active_count_.store(0, std::memory_order_relaxed);
    for (const auto& entry : leftovers) {
        destroy_entry_unlocked(entry);
    }
}

void PhysicalMemoryManager::destroy_entry_unlocked(const BackingEntry& entry) noexcept {
    if (entry.section_handle != nullptr) {
        (void)os_provider_->close_section(entry.section_handle);
    }
    if (entry.domain == BackingDomain::TemporaryStaging) {
        budget_.release_staging(entry.size);
    } else {
        budget_.release_physical_backing(
            entry.size,
            entry.charge_title_budget,
            entry.domain == BackingDomain::HostGpuSimulated);
    }
}

core::Result<PhysicalAllocationId> PhysicalMemoryManager::allocate(
    const PhysicalBackingDesc& desc) noexcept {
    if (desc.size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "physical backing size must be non-zero"));
    }
    const std::uint64_t page_sz = platform::vm::system_page_size();
    if (!core::is_aligned(desc.size.value(), page_sz)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "physical backing size must be aligned to system page size"));
    }

    // Charge budget before touching OS resources (Level 6 leaf).
    if (desc.domain == BackingDomain::TemporaryStaging) {
        if (const auto st = budget_.try_charge_staging(desc.size); !st.has_value()) {
            return std::unexpected(st.error());
        }
    } else {
        if (const auto st = budget_.try_charge_physical_backing(
                desc.size, desc.charge_title_budget, desc.domain == BackingDomain::HostGpuSimulated);
            !st.has_value()) {
            return std::unexpected(st.error());
        }
    }

    auto release_budget_on_error = [&]() noexcept {
        if (desc.domain == BackingDomain::TemporaryStaging) {
            budget_.release_staging(desc.size);
        } else {
            budget_.release_physical_backing(
                desc.size,
                desc.charge_title_budget,
                desc.domain == BackingDomain::HostGpuSimulated);
        }
    };

    const auto sec = os_provider_->create_section(desc.size, desc.max_access);
    if (!sec.has_value()) {
        release_budget_on_error();
        return std::unexpected(sec.error());
    }

    const PhysicalAllocationId id{next_id_.fetch_add(1, std::memory_order_relaxed)};
    BackingEntry entry{};
    entry.id = id;
    entry.size = desc.size;
    entry.max_access = desc.max_access;
    entry.domain = desc.domain;
    entry.charge_title_budget = desc.charge_title_budget;
    entry.enforce_wx = desc.enforce_wx;
    entry.section_handle = sec.value();
    entry.owner_released = false;

    try {
        auto& shard = shard_for(id);
        std::scoped_lock lock(shard.mutex);
        shard.entries.emplace(id.value(), std::move(entry));
    } catch (const std::bad_alloc&) {
        (void)os_provider_->close_section(sec.value());
        release_budget_on_error();
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to record physical backing metadata"));
    }

    active_count_.fetch_add(1, std::memory_order_acq_rel);
    return id;
}

core::Status PhysicalMemoryManager::release(PhysicalAllocationId id) noexcept {
    if (!id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid PhysicalAllocationId"));
    }

    BackingEntry to_destroy{};
    bool should_destroy = false;
    {
        auto& shard = shard_for(id);
        std::scoped_lock lock(shard.mutex);
        const auto it = shard.entries.find(id.value());
        if (it == shard.entries.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "unknown PhysicalAllocationId"));
        }
        if (it->second.owner_released) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState, "PhysicalAllocationId already released"));
        }

        it->second.owner_released = true;
        if (it->second.active_views.empty()) {
            to_destroy = std::move(it->second);
            shard.entries.erase(it);
            should_destroy = true;
        }
    }

    if (should_destroy) {
        active_count_.fetch_sub(1, std::memory_order_acq_rel);
        destroy_entry_unlocked(to_destroy);
    }

    return core::Status{};
}

core::Result<PhysicalBackingInfo> PhysicalMemoryManager::query(
    PhysicalAllocationId id) const noexcept {
    if (!id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid PhysicalAllocationId"));
    }

    const auto& shard = shard_for(id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.entries.find(id.value());
    if (it == shard.entries.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "unknown PhysicalAllocationId"));
    }

    const BackingEntry& e = it->second;
    return PhysicalBackingInfo{
        .id = e.id,
        .size = e.size,
        .max_access = e.max_access,
        .domain = e.domain,
        .active_mapping_count = static_cast<std::uint32_t>(e.active_views.size()),
        .owner_released = e.owner_released,
    };
}

std::size_t PhysicalMemoryManager::active_backing_count() const noexcept {
    return active_count_.load(std::memory_order_acquire);
}

LockContentionSnapshot PhysicalMemoryManager::contention_stats() const noexcept {
    LockContentionSnapshot total{};
    for (const auto& shard : shards_) {
        total += shard.mutex.snapshot();
    }
    return total;
}

core::Result<PhysicalMemoryManager::MappingLease> PhysicalMemoryManager::acquire_mapping(
    PhysicalAllocationId id,
    core::ByteSize backing_offset,
    core::ByteSize view_size,
    platform::vm::PageAccess requested_access) noexcept {
    if (!id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid PhysicalAllocationId"));
    }

    auto& shard = shard_for(id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.entries.find(id.value());
    if (it == shard.entries.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "unknown PhysicalAllocationId"));
    }

    BackingEntry& entry = it->second;
    if (entry.owner_released) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "cannot map owner-released physical backing"));
    }
    if (!access_allowed_by_max(requested_access, entry.max_access)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "requested view access exceeds backing max_access"));
    }
    if (entry.enforce_wx) {
        if (requested_access == platform::vm::PageAccess::ExecuteReadWrite) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied,
                "W^X violation: ExecuteReadWrite views are forbidden"));
        }
        if ((is_writable_access(requested_access) && entry.executable_view_count > 0) ||
            (is_executable_access(requested_access) && entry.writable_view_count > 0)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PermissionDenied,
                "W^X violation across section views"));
        }
    }
    if (const auto sub = core::validate_subrange(
            entry.size.value(), backing_offset.value(), view_size.value());
        !sub.has_value()) {
        return std::unexpected(sub.error());
    }

    const std::uint64_t token = next_view_token_.fetch_add(1, std::memory_order_relaxed);
    const bool is_alias = !entry.active_views.empty();
    const std::uint64_t w_bytes = is_writable_access(requested_access) ? view_size.value() : 0ULL;
    const std::uint64_t x_bytes = is_executable_access(requested_access) ? view_size.value() : 0ULL;
    try {
        entry.active_views.push_back(ActiveView{
            .token = token,
            .size = view_size,
            .writable_bytes = w_bytes,
            .executable_bytes = x_bytes,
        });
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to track active physical mapping"));
    }

    if (w_bytes > 0) {
        ++entry.writable_view_count;
    }
    if (x_bytes > 0) {
        ++entry.executable_view_count;
    }

    if (is_alias) {
        budget_.record_alias_mapping(view_size);
    }

    return MappingLease{.section_handle = entry.section_handle, .view_token = token};
}

void PhysicalMemoryManager::release_mapping(
    PhysicalAllocationId id,
    std::uint64_t view_token) noexcept {
    if (!id.is_valid()) {
        return;
    }

    BackingEntry to_destroy{};
    bool should_destroy = false;
    {
        auto& shard = shard_for(id);
        std::scoped_lock lock(shard.mutex);
        const auto it = shard.entries.find(id.value());
        if (it == shard.entries.end()) {
            return;
        }

        BackingEntry& entry = it->second;
        for (std::size_t i = 0; i < entry.active_views.size(); ++i) {
            if (entry.active_views[i].token == view_token) {
                const core::ByteSize removed_sz = entry.active_views[i].size;
                const bool was_writable = entry.active_views[i].writable_bytes > 0;
                const bool was_executable = entry.active_views[i].executable_bytes > 0;
                entry.active_views.erase(entry.active_views.begin() + static_cast<std::ptrdiff_t>(i));
                if (was_writable && entry.writable_view_count > 0) {
                    --entry.writable_view_count;
                }
                if (was_executable && entry.executable_view_count > 0) {
                    --entry.executable_view_count;
                }
                if (i > 0) {
                    // Removed an alias view directly.
                    budget_.release_alias_mapping(removed_sz);
                } else if (!entry.active_views.empty()) {
                    // Removed the primary view; promote the next view from alias to primary.
                    budget_.release_alias_mapping(entry.active_views[0].size);
                }
                break;
            }
        }

        if (entry.owner_released && entry.active_views.empty()) {
            to_destroy = std::move(entry);
            shard.entries.erase(it);
            should_destroy = true;
        }
    }

    if (should_destroy) {
        active_count_.fetch_sub(1, std::memory_order_acq_rel);
        destroy_entry_unlocked(to_destroy);
    }
}

core::Result<void*> PhysicalMemoryManager::get_section_handle(
    PhysicalAllocationId id) const noexcept {
    if (!id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid PhysicalAllocationId"));
    }
    const auto& shard = shard_for(id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.entries.find(id.value());
    if (it == shard.entries.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "unknown PhysicalAllocationId"));
    }
    return it->second.section_handle;
}

core::Status PhysicalMemoryManager::apply_protect_transition(
    PhysicalAllocationId id,
    std::uint64_t view_token,
    std::uint64_t subrange_bytes,
    platform::vm::PageAccess prev_access,
    platform::vm::PageAccess new_access) noexcept {
    if (!id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid PhysicalAllocationId"));
    }
    auto& shard = shard_for(id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.entries.find(id.value());
    if (it == shard.entries.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "unknown PhysicalAllocationId"));
    }

    BackingEntry& entry = it->second;
    if (!access_allowed_by_max(new_access, entry.max_access)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "requested protection exceeds backing max_access"));
    }
    if (entry.enforce_wx && new_access == platform::vm::PageAccess::ExecuteReadWrite) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "W^X violation: ExecuteReadWrite protection is forbidden"));
    }

    ActiveView* view = nullptr;
    for (auto& v : entry.active_views) {
        if (v.token == view_token) {
            view = &v;
            break;
        }
    }
    if (view == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "active mapping view token not found"));
    }

    const bool old_view_w = view->writable_bytes > 0;
    const bool old_view_x = view->executable_bytes > 0;

    std::uint64_t next_w_bytes = view->writable_bytes;
    if (is_writable_access(prev_access)) {
        next_w_bytes = (next_w_bytes >= subrange_bytes) ? (next_w_bytes - subrange_bytes) : 0ULL;
    }
    if (is_writable_access(new_access)) {
        next_w_bytes += subrange_bytes;
    }

    std::uint64_t next_x_bytes = view->executable_bytes;
    if (is_executable_access(prev_access)) {
        next_x_bytes = (next_x_bytes >= subrange_bytes) ? (next_x_bytes - subrange_bytes) : 0ULL;
    }
    if (is_executable_access(new_access)) {
        next_x_bytes += subrange_bytes;
    }

    const bool next_view_w = next_w_bytes > 0;
    const bool next_view_x = next_x_bytes > 0;

    std::uint32_t next_total_w = entry.writable_view_count;
    if (old_view_w && !next_view_w && next_total_w > 0) {
        --next_total_w;
    } else if (!old_view_w && next_view_w) {
        ++next_total_w;
    }

    std::uint32_t next_total_x = entry.executable_view_count;
    if (old_view_x && !next_view_x && next_total_x > 0) {
        --next_total_x;
    } else if (!old_view_x && next_view_x) {
        ++next_total_x;
    }

    if (entry.enforce_wx && next_total_w > 0 && next_total_x > 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "W^X violation across section views"));
    }

    view->writable_bytes = next_w_bytes;
    view->executable_bytes = next_x_bytes;
    entry.writable_view_count = next_total_w;
    entry.executable_view_count = next_total_x;
    return core::Status{};
}

void PhysicalMemoryManager::revert_protect_transition(
    PhysicalAllocationId id,
    std::uint64_t view_token,
    std::uint64_t subrange_bytes,
    platform::vm::PageAccess applied_access,
    platform::vm::PageAccess prev_access) noexcept {
    if (!id.is_valid()) {
        return;
    }
    auto& shard = shard_for(id);
    std::scoped_lock lock(shard.mutex);
    const auto it = shard.entries.find(id.value());
    if (it == shard.entries.end()) {
        return;
    }
    BackingEntry& entry = it->second;
    for (auto& v : entry.active_views) {
        if (v.token == view_token) {
            const bool cur_w = v.writable_bytes > 0;
            const bool cur_x = v.executable_bytes > 0;
            if (is_writable_access(applied_access)) {
                v.writable_bytes =
                    (v.writable_bytes >= subrange_bytes) ? (v.writable_bytes - subrange_bytes) : 0ULL;
            }
            if (is_writable_access(prev_access)) {
                v.writable_bytes += subrange_bytes;
            }
            if (is_executable_access(applied_access)) {
                v.executable_bytes =
                    (v.executable_bytes >= subrange_bytes) ? (v.executable_bytes - subrange_bytes) : 0ULL;
            }
            if (is_executable_access(prev_access)) {
                v.executable_bytes += subrange_bytes;
            }
            const bool next_w = v.writable_bytes > 0;
            const bool next_x = v.executable_bytes > 0;
            if (cur_w && !next_w && entry.writable_view_count > 0) {
                --entry.writable_view_count;
            } else if (!cur_w && next_w) {
                ++entry.writable_view_count;
            }
            if (cur_x && !next_x && entry.executable_view_count > 0) {
                --entry.executable_view_count;
            } else if (!cur_x && next_x) {
                ++entry.executable_view_count;
            }
            break;
        }
    }
}

std::vector<std::uint64_t> PhysicalMemoryManager::replace_mapping_with_survivors(
    PhysicalAllocationId id,
    std::uint64_t old_token,
    std::span<const SurvivorSpec> survivors) noexcept {
    std::vector<std::uint64_t> new_tokens;
    if (!id.is_valid()) {
        return new_tokens;
    }

    BackingEntry to_destroy{};
    bool should_destroy = false;
    {
        auto& shard = shard_for(id);
        std::scoped_lock lock(shard.mutex);
        const auto it = shard.entries.find(id.value());
        if (it == shard.entries.end()) {
            return new_tokens;
        }

        BackingEntry& entry = it->second;
        std::size_t old_idx = entry.active_views.size();
        for (std::size_t i = 0; i < entry.active_views.size(); ++i) {
            if (entry.active_views[i].token == old_token) {
                old_idx = i;
                break;
            }
        }
        if (old_idx == entry.active_views.size()) {
            return new_tokens;
        }

        try {
            new_tokens.reserve(survivors.size());
            for (std::size_t s = 0; s < survivors.size(); ++s) {
                new_tokens.push_back(next_view_token_.fetch_add(1, std::memory_order_relaxed));
            }
        } catch (const std::bad_alloc&) {
            return {};
        }

        if (entry.active_views[old_idx].writable_bytes > 0 && entry.writable_view_count > 0) {
            --entry.writable_view_count;
        }
        if (entry.active_views[old_idx].executable_bytes > 0 && entry.executable_view_count > 0) {
            --entry.executable_view_count;
        }

        auto make_active = [&](std::size_t s) noexcept {
            const auto& sp = survivors[s];
            if (sp.writable_bytes > 0) {
                ++entry.writable_view_count;
            }
            if (sp.executable_bytes > 0) {
                ++entry.executable_view_count;
            }
            return ActiveView{
                .token = new_tokens[s],
                .size = sp.size,
                .writable_bytes = sp.writable_bytes,
                .executable_bytes = sp.executable_bytes,
            };
        };

        if (survivors.empty()) {
            const core::ByteSize removed_sz = entry.active_views[old_idx].size;
            entry.active_views.erase(
                entry.active_views.begin() + static_cast<std::ptrdiff_t>(old_idx));
            if (old_idx > 0) {
                budget_.release_alias_mapping(removed_sz);
            } else if (!entry.active_views.empty()) {
                budget_.release_alias_mapping(entry.active_views[0].size);
            }
        } else if (old_idx == 0) {
            entry.active_views[0] = make_active(0);
            for (std::size_t s = 1; s < survivors.size(); ++s) {
                try {
                    entry.active_views.push_back(make_active(s));
                    budget_.record_alias_mapping(survivors[s].size);
                } catch (const std::bad_alloc&) {
                    break;
                }
            }
        } else {
            const core::ByteSize old_sz = entry.active_views[old_idx].size;
            budget_.release_alias_mapping(old_sz);
            entry.active_views[old_idx] = make_active(0);
            budget_.record_alias_mapping(survivors[0].size);
            for (std::size_t s = 1; s < survivors.size(); ++s) {
                try {
                    entry.active_views.push_back(make_active(s));
                    budget_.record_alias_mapping(survivors[s].size);
                } catch (const std::bad_alloc&) {
                    break;
                }
            }
        }

        if (entry.owner_released && entry.active_views.empty()) {
            to_destroy = std::move(entry);
            shard.entries.erase(it);
            should_destroy = true;
        }
    }

    if (should_destroy) {
        active_count_.fetch_sub(1, std::memory_order_acq_rel);
        destroy_entry_unlocked(to_destroy);
    }

    return new_tokens;
}

}  // namespace pz::memory
