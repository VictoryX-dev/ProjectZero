// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/memory/retirement_manager.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace pz::memory {

CompletionDomainId SyntheticTimelineProvider::register_domain(
    CompletionDomainType type,
    std::uint64_t initial_epoch) {
    std::unique_lock lock(mutex_);
    const std::uint32_t id = next_id_++;
    domains_.emplace(id, DomainEntry{.type = type, .completed = initial_epoch});
    return CompletionDomainId{id};
}

core::Status SyntheticTimelineProvider::advance_domain(
    CompletionDomainId domain,
    std::uint64_t completed_epoch) noexcept {
    if (!domain.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid CompletionDomainId"));
    }
    std::unique_lock lock(mutex_);
    const auto it = domains_.find(domain.value());
    if (it == domains_.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "unknown CompletionDomainId"));
    }
    if (completed_epoch < it->second.completed) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "timeline epoch must advance monotonically"));
    }
    it->second.completed = completed_epoch;
    return core::Status{};
}

core::Result<std::uint64_t> SyntheticTimelineProvider::completed_epoch(
    CompletionDomainId domain) const noexcept {
    if (!domain.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid CompletionDomainId"));
    }
    std::shared_lock lock(mutex_);
    const auto it = domains_.find(domain.value());
    if (it == domains_.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "unknown CompletionDomainId"));
    }
    return it->second.completed;
}

RetirementManager::RetirementManager(std::shared_ptr<ITimelineProvider> timelines)
    : timelines_(std::move(timelines)) {}

RetirementManager::~RetirementManager() noexcept {
    std::vector<std::move_only_function<void()>> dropped;
    {
        std::scoped_lock lock(mutex_);
        for (auto& s : slots_) {
            if (s.active) {
                s.active = false;
                if (s.reclaim_fn) {
                    try {
                        dropped.push_back(std::move(s.reclaim_fn));
                    } catch (...) {
                        s.reclaim_fn = nullptr;
                    }
                }
            }
        }
        slots_.clear();
        free_slots_.clear();
        active_keys_.clear();
        pending_count_ = 0;
    }
    // Destroy remaining functor captures outside lock.
    dropped.clear();
}

core::Result<RetireHandle> RetirementManager::retire(
    std::uint64_t resource_key,
    std::span<const FenceDependency> dependencies,
    std::move_only_function<void()> reclaim_fn) {
    if (!timelines_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "RetirementManager has no timeline provider"));
    }
    if (!reclaim_fn) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "reclaim_fn must be non-empty"));
    }

    // Validate all referenced domains before taking Level 5 lock.
    for (const auto& dep : dependencies) {
        const auto cur = timelines_->completed_epoch(dep.domain);
        if (!cur.has_value()) {
            return std::unexpected(cur.error());
        }
    }

    std::vector<FenceDependency> dep_copy(dependencies.begin(), dependencies.end());

    std::scoped_lock lock(mutex_);
    if (active_keys_.contains(resource_key)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "duplicate retirement for already-pending resource_key"));
    }

    active_keys_.insert(resource_key);

    std::uint64_t slot_idx = 0;
    if (!free_slots_.empty()) {
        slot_idx = free_slots_.back();
        free_slots_.pop_back();
        auto& slot = slots_[static_cast<std::size_t>(slot_idx)];
        slot.generation = (slot.generation == 0) ? 1ULL : (slot.generation + 1ULL);
        slot.resource_key = resource_key;
        slot.active = true;
        slot.dependencies = std::move(dep_copy);
        slot.reclaim_fn = std::move(reclaim_fn);
        ++pending_count_;
        return RetireHandle{.slot = slot_idx, .generation = slot.generation};
    }

    try {
        slot_idx = static_cast<std::uint64_t>(slots_.size());
        slots_.push_back(RetireSlot{
            .generation = 1ULL,
            .resource_key = resource_key,
            .active = true,
            .dependencies = std::move(dep_copy),
            .reclaim_fn = std::move(reclaim_fn),
        });
    } catch (...) {
        active_keys_.erase(resource_key);
        throw;
    }
    ++pending_count_;
    return RetireHandle{.slot = slot_idx, .generation = 1ULL};
}

core::Status RetirementManager::cancel(RetireHandle handle) noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid RetireHandle"));
    }

    std::move_only_function<void()> cancelled_fn;
    {
        std::scoped_lock lock(mutex_);
        if (handle.slot >= slots_.size()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "unknown RetireHandle slot"));
        }
        auto& slot = slots_[static_cast<std::size_t>(handle.slot)];
        if (!slot.active || slot.generation != handle.generation) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "RetireHandle already reclaimed or cancelled"));
        }

        slot.active = false;
        ++slot.generation;
        active_keys_.erase(slot.resource_key);
        slot.dependencies.clear();
        cancelled_fn = std::move(slot.reclaim_fn);
        --pending_count_;
        try {
            free_slots_.push_back(handle.slot);
        } catch (...) {
            // Worst case: slot not reused.
        }
    }
    // Drop functor outside Level 5 lock.
    cancelled_fn = nullptr;
    return core::Status{};
}

std::size_t RetirementManager::poll() noexcept {
    if (!timelines_) {
        return 0;
    }

    std::vector<std::move_only_function<void()>> ready_callbacks;
    {
        std::scoped_lock lock(mutex_);
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            auto& slot = slots_[i];
            if (!slot.active) {
                continue;
            }

            bool all_satisfied = true;
            for (const auto& dep : slot.dependencies) {
                const auto cur = timelines_->completed_epoch(dep.domain);
                if (!cur.has_value() || cur.value() < dep.required_epoch) {
                    all_satisfied = false;
                    break;
                }
            }

            if (all_satisfied) {
                try {
                    ready_callbacks.push_back(std::move(slot.reclaim_fn));
                } catch (const std::bad_alloc&) {
                    // Leave entry active for a future poll if vector growth failed.
                    break;
                }
                slot.active = false;
                ++slot.generation;
                active_keys_.erase(slot.resource_key);
                slot.dependencies.clear();
                --pending_count_;
                try {
                    free_slots_.push_back(static_cast<std::uint64_t>(i));
                } catch (...) {
                }
            }
        }
    }

    // ADR-010 Mandatory Invariant: invoke callbacks strictly OUTSIDE Level 5 lock so
    // callbacks freeing VA/physical/arena resources (Levels 2-4) never invert lock order!
    for (auto& fn : ready_callbacks) {
        if (fn) {
            fn();
        }
    }

    return ready_callbacks.size();
}

bool RetirementManager::is_pending(RetireHandle handle) const noexcept {
    if (!handle.is_valid()) {
        return false;
    }
    std::scoped_lock lock(mutex_);
    if (handle.slot >= slots_.size()) {
        return false;
    }
    const auto& slot = slots_[static_cast<std::size_t>(handle.slot)];
    return slot.active && slot.generation == handle.generation;
}

std::size_t RetirementManager::pending_count() const noexcept {
    std::scoped_lock lock(mutex_);
    return pending_count_;
}

LockContentionSnapshot RetirementManager::contention_stats() const noexcept {
    return mutex_.snapshot();
}

}  // namespace pz::memory
