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
    if (const auto sub = core::validate_subrange(
            entry.size.value(), backing_offset.value(), view_size.value());
        !sub.has_value()) {
        return std::unexpected(sub.error());
    }

    const std::uint64_t token = next_view_token_.fetch_add(1, std::memory_order_relaxed);
    const bool is_alias = !entry.active_views.empty();
    try {
        entry.active_views.push_back(ActiveView{.token = token, .size = view_size});
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to track active physical mapping"));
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
                entry.active_views.erase(entry.active_views.begin() + static_cast<std::ptrdiff_t>(i));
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

core::Status PhysicalMemoryManager::validate_protect_access(
    PhysicalAllocationId id,
    platform::vm::PageAccess new_access) const noexcept {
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
    if (!access_allowed_by_max(new_access, it->second.max_access)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "requested protection exceeds backing max_access"));
    }
    return core::Status{};
}

std::vector<std::uint64_t> PhysicalMemoryManager::replace_mapping_with_survivors(
    PhysicalAllocationId id,
    std::uint64_t old_token,
    std::span<const core::ByteSize> survivor_sizes) noexcept {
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
            new_tokens.reserve(survivor_sizes.size());
            for (std::size_t s = 0; s < survivor_sizes.size(); ++s) {
                new_tokens.push_back(next_view_token_.fetch_add(1, std::memory_order_relaxed));
            }
        } catch (const std::bad_alloc&) {
            return {};
        }

        if (survivor_sizes.empty()) {
            const core::ByteSize removed_sz = entry.active_views[old_idx].size;
            entry.active_views.erase(
                entry.active_views.begin() + static_cast<std::ptrdiff_t>(old_idx));
            if (old_idx > 0) {
                budget_.release_alias_mapping(removed_sz);
            } else if (!entry.active_views.empty()) {
                budget_.release_alias_mapping(entry.active_views[0].size);
            }
        } else if (old_idx == 0) {
            // Replace primary view in-place with survivor 0 (still primary, no alias change).
            entry.active_views[0] = ActiveView{.token = new_tokens[0], .size = survivor_sizes[0]};
            for (std::size_t s = 1; s < survivor_sizes.size(); ++s) {
                try {
                    entry.active_views.push_back(
                        ActiveView{.token = new_tokens[s], .size = survivor_sizes[s]});
                    budget_.record_alias_mapping(survivor_sizes[s]);
                } catch (const std::bad_alloc&) {
                    break;
                }
            }
        } else {
            // Old view was an alias: swap its size/token for survivor 0, add remaining as aliases.
            const core::ByteSize old_sz = entry.active_views[old_idx].size;
            budget_.release_alias_mapping(old_sz);
            entry.active_views[old_idx] =
                ActiveView{.token = new_tokens[0], .size = survivor_sizes[0]};
            budget_.record_alias_mapping(survivor_sizes[0]);
            for (std::size_t s = 1; s < survivor_sizes.size(); ++s) {
                try {
                    entry.active_views.push_back(
                        ActiveView{.token = new_tokens[s], .size = survivor_sizes[s]});
                    budget_.record_alias_mapping(survivor_sizes[s]);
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
