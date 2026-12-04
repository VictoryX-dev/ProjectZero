// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/kernel/handle_table.hpp"

#include <algorithm>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace pz::kernel {

GuestHandleTable::GuestHandleTable(const HandleTableConfig& config)
    : config_(config),
      max_generations_per_slot_(
          std::clamp<std::uint64_t>(config.max_generations_per_slot, 1ULL, kMaxGeneration40)) {}

GuestHandleTable::~GuestHandleTable() noexcept {
    close_all();
}

std::uint32_t GuestHandleTable::preferred_shard_index() const noexcept {
    static std::atomic<std::uint32_t> next_thread_shard{0};
    thread_local const std::uint32_t local_shard =
        next_thread_shard.fetch_add(1, std::memory_order_relaxed) %
        static_cast<std::uint32_t>(kShardCount);
    return local_shard;
}

core::Result<GuestHandle> GuestHandleTable::insert(
    KernelObjectRef<KernelObject> object,
    std::uint32_t granted_access) noexcept {
    if (!object) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "cannot insert null kernel object"));
    }

    // Reserve capacity against max_handles atomically before acquiring any shard lock.
    std::size_t current = active_handles_.load(std::memory_order_relaxed);
    for (;;) {
        if (current >= static_cast<std::size_t>(config_.max_handles)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "handle table max_handles limit reached"));
        }
        if (active_handles_.compare_exchange_weak(
                current, current + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            break;
        }
    }

    const std::uint32_t start_shard = preferred_shard_index();
    for (std::uint32_t probe = 0; probe < static_cast<std::uint32_t>(kShardCount); ++probe) {
        const std::uint32_t shard_idx =
            (start_shard + probe) % static_cast<std::uint32_t>(kShardCount);
        Shard& shard = shards_[shard_idx];

        std::unique_lock lock{shard.mutex};

        if (!shard.free_slots.empty()) {
            const std::uint32_t slot_idx = shard.free_slots.back();
            shard.free_slots.pop_back();
            Slot& slot = shard.slots[slot_idx];
            slot.generation += 1;
            slot.granted_access = granted_access;
            slot.alive = true;
            object->increment_handle_count();
            slot.object = std::move(object);
            return pack_handle(shard_idx, slot_idx, slot.generation);
        }

        if (shard.slots.size() < kMaxSlotsPerShard) {
            try {
                const auto slot_idx = static_cast<std::uint32_t>(shard.slots.size());
                shard.slots.emplace_back();
                Slot& slot = shard.slots[slot_idx];
                slot.generation = 1;
                slot.granted_access = granted_access;
                slot.alive = true;
                slot.permanently_retired = false;
                object->increment_handle_count();
                slot.object = std::move(object);
                return pack_handle(shard_idx, slot_idx, slot.generation);
            } catch (const std::bad_alloc&) {
                lock.unlock();
                active_handles_.fetch_sub(1, std::memory_order_acq_rel);
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfMemory, "failed to allocate handle table slot"));
            }
        }
    }

    active_handles_.fetch_sub(1, std::memory_order_acq_rel);
    return std::unexpected(core::Error::make(
        core::ErrorCategory::OutOfMemory, "all handle table shard slots exhausted"));
}

core::Result<GuestHandle> GuestHandleTable::duplicate(
    GuestHandle source_handle,
    std::uint32_t desired_access,
    bool inherit_same_access) noexcept {
    if (!source_handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid source handle"));
    }

    const std::uint32_t shard_idx = unpack_shard(source_handle);
    const std::uint32_t slot_idx = unpack_slot(source_handle);
    const std::uint64_t gen = unpack_generation(source_handle);
    if (gen == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "handle has zero generation"));
    }

    KernelObjectRef<KernelObject> obj_ref{};
    std::uint32_t target_access = kAccessNone;

    {
        const Shard& shard = shards_[shard_idx];
        std::shared_lock lock{shard.mutex};

        if (slot_idx >= shard.slots.size()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "source handle slot out of range"));
        }
        const Slot& slot = shard.slots[slot_idx];
        if (!slot.alive || slot.permanently_retired || slot.generation != gen || !slot.object) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "source handle is closed or stale"));
        }

        if (inherit_same_access) {
            target_access = slot.granted_access;
        } else {
            if ((desired_access & ~slot.granted_access) != 0) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PermissionDenied,
                    "duplicate requested access rights exceeding source handle"));
            }
            target_access = desired_access;
        }

        // Retain intrusive ref while holding shard lock; insert outside shard lock to prevent
        // acquiring two shard locks simultaneously.
        obj_ref = slot.object;
    }

    return insert(std::move(obj_ref), target_access);
}

core::Result<KernelObjectRef<KernelObject>> GuestHandleTable::resolve(
    GuestHandle handle,
    KernelObjectType expected_type,
    std::uint32_t required_access) const noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid handle"));
    }

    const std::uint32_t shard_idx = unpack_shard(handle);
    const std::uint32_t slot_idx = unpack_slot(handle);
    const std::uint64_t gen = unpack_generation(handle);
    if (gen == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "handle has zero generation"));
    }

    const Shard& shard = shards_[shard_idx];
    std::shared_lock lock{shard.mutex};

    if (slot_idx >= shard.slots.size()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "handle slot out of range"));
    }

    const Slot& slot = shard.slots[slot_idx];
    if (!slot.alive || slot.permanently_retired || slot.generation != gen || !slot.object) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "handle is closed or stale"));
    }

    if (expected_type != KernelObjectType::Invalid &&
        slot.object->object_type() != expected_type) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "handle object type mismatch"));
    }

    if ((slot.granted_access & required_access) != required_access) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied, "handle lacks required access rights"));
    }

    KernelObjectRef<KernelObject> result = slot.object;
    return result;
}

core::Status GuestHandleTable::close(GuestHandle handle) noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid handle"));
    }

    const std::uint32_t shard_idx = unpack_shard(handle);
    const std::uint32_t slot_idx = unpack_slot(handle);
    const std::uint64_t gen = unpack_generation(handle);
    if (gen == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "handle has zero generation"));
    }

    // Move ref out so on_all_handles_closed() and release() run strictly outside the shard lock.
    KernelObjectRef<KernelObject> released_obj{};
    {
        Shard& shard = shards_[shard_idx];
        std::unique_lock lock{shard.mutex};

        if (slot_idx >= shard.slots.size()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "handle slot out of range"));
        }

        Slot& slot = shard.slots[slot_idx];
        if (!slot.alive || slot.permanently_retired || slot.generation != gen || !slot.object) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "handle already closed or stale"));
        }

        released_obj = std::move(slot.object);
        slot.alive = false;
        slot.granted_access = kAccessNone;

        if (slot.generation >= max_generations_per_slot_) {
            slot.permanently_retired = true;
            permanently_retired_slots_.fetch_add(1, std::memory_order_relaxed);
        } else {
            try {
                shard.free_slots.push_back(slot_idx);
            } catch (const std::bad_alloc&) {
                // If free-list growth fails under OOM, safely retire slot permanently rather than
                // throwing or reusing a stale generation.
                slot.permanently_retired = true;
                permanently_retired_slots_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        active_handles_.fetch_sub(1, std::memory_order_acq_rel);
    }

    if (released_obj && released_obj->decrement_handle_count_is_zero()) {
        released_obj->on_all_handles_closed();
    }
    return core::Status{};
}

void GuestHandleTable::close_all() noexcept {
    std::vector<KernelObjectRef<KernelObject>> to_release{};

    for (Shard& shard : shards_) {
        std::unique_lock lock{shard.mutex};
        for (std::uint32_t slot_idx = 0; slot_idx < static_cast<std::uint32_t>(shard.slots.size());
             ++slot_idx) {
            Slot& slot = shard.slots[slot_idx];
            if (!slot.alive) {
                continue;
            }
            KernelObjectRef<KernelObject> obj = std::move(slot.object);
            slot.alive = false;
            slot.granted_access = kAccessNone;

            if (slot.generation >= max_generations_per_slot_) {
                slot.permanently_retired = true;
                permanently_retired_slots_.fetch_add(1, std::memory_order_relaxed);
            } else {
                try {
                    shard.free_slots.push_back(slot_idx);
                } catch (const std::bad_alloc&) {
                    slot.permanently_retired = true;
                    permanently_retired_slots_.fetch_add(1, std::memory_order_relaxed);
                }
            }

            active_handles_.fetch_sub(1, std::memory_order_acq_rel);
            if (obj) {
                try {
                    to_release.push_back(std::move(obj));
                } catch (const std::bad_alloc&) {
                    // Release outside lock as fallback if vector cannot grow.
                    lock.unlock();
                    if (obj->decrement_handle_count_is_zero()) {
                        obj->on_all_handles_closed();
                    }
                    obj.reset();
                    lock.lock();
                }
            }
        }
    }

    for (auto& obj : to_release) {
        if (obj && obj->decrement_handle_count_is_zero()) {
            obj->on_all_handles_closed();
        }
    }
    to_release.clear();
}

core::Result<HandleEntryInfo> GuestHandleTable::query(GuestHandle handle) const noexcept {
    if (!handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid handle"));
    }

    const std::uint32_t shard_idx = unpack_shard(handle);
    const std::uint32_t slot_idx = unpack_slot(handle);
    const std::uint64_t gen = unpack_generation(handle);
    if (gen == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "handle has zero generation"));
    }

    const Shard& shard = shards_[shard_idx];
    std::shared_lock lock{shard.mutex};

    if (slot_idx >= shard.slots.size()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "handle slot out of range"));
    }

    const Slot& slot = shard.slots[slot_idx];
    if (!slot.alive || slot.permanently_retired || slot.generation != gen || !slot.object) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "handle is closed or stale"));
    }

    return HandleEntryInfo{
        .type = slot.object->object_type(),
        .granted_access = slot.granted_access,
        .object_id = slot.object->object_id(),
        .object_ref_count = slot.object->ref_count(),
    };
}

std::size_t GuestHandleTable::active_handle_count() const noexcept {
    return active_handles_.load(std::memory_order_acquire);
}

std::size_t GuestHandleTable::permanently_retired_slot_count() const noexcept {
    return permanently_retired_slots_.load(std::memory_order_acquire);
}

memory::LockContentionSnapshot GuestHandleTable::contention_stats() const noexcept {
    memory::LockContentionSnapshot total{};
    for (const Shard& shard : shards_) {
        total += shard.mutex.snapshot();
    }
    return total;
}

}  // namespace pz::kernel
