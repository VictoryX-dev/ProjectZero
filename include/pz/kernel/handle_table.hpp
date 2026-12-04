// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/kernel/kernel_object.hpp"
#include "pz/memory/os_memory_interface.hpp"

namespace pz::kernel {

struct GuestHandleTag {};
using GuestHandle = core::StrongId<GuestHandleTag, std::uint64_t>;

struct HandleTableConfig {
    std::uint32_t max_handles{65536};
    std::uint64_t max_generations_per_slot{0x0000'00FF'FFFF'FFFFULL};  // 40-bit max
};

struct HandleEntryInfo {
    KernelObjectType type{KernelObjectType::Invalid};
    std::uint32_t granted_access{0};
    std::uint64_t object_id{0};
    std::uint64_t object_ref_count{0};
};

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class GuestHandleTable {
public:
    static constexpr std::size_t kShardCount = 32;
    static constexpr std::uint32_t kMaxSlotsPerShard = (1u << 19);
    static constexpr std::uint64_t kMaxGeneration40 = 0x0000'00FF'FFFF'FFFFULL;

    explicit GuestHandleTable(const HandleTableConfig& config = {});
    ~GuestHandleTable() noexcept;

    GuestHandleTable(const GuestHandleTable&) = delete;
    GuestHandleTable& operator=(const GuestHandleTable&) = delete;

    [[nodiscard]] core::Result<GuestHandle> insert(
        KernelObjectRef<KernelObject> object,
        std::uint32_t granted_access = kAccessAll) noexcept;

    [[nodiscard]] core::Result<GuestHandle> duplicate(
        GuestHandle source_handle,
        std::uint32_t desired_access = 0,
        bool inherit_same_access = true) noexcept;

    [[nodiscard]] core::Result<KernelObjectRef<KernelObject>> resolve(
        GuestHandle handle,
        KernelObjectType expected_type,  // Invalid = any type
        std::uint32_t required_access) const noexcept;

    template <typename T>
    [[nodiscard]] core::Result<KernelObjectRef<T>> resolve_as(
        GuestHandle handle,
        KernelObjectType expected_type,
        std::uint32_t required_access) const noexcept {
        auto base = resolve(handle, expected_type, required_access);
        if (!base.has_value()) {
            return std::unexpected(base.error());
        }
        T* const typed = dynamic_cast<T*>(base.value().get());
        if (typed == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "kernel object does not match requested type"));
        }
        (void)base.value().release();
        return KernelObjectRef<T>::adopt(typed);
    }

    [[nodiscard]] core::Status close(GuestHandle handle) noexcept;
    void close_all() noexcept;

    [[nodiscard]] core::Result<HandleEntryInfo> query(GuestHandle handle) const noexcept;
    [[nodiscard]] std::size_t active_handle_count() const noexcept;
    [[nodiscard]] std::size_t permanently_retired_slot_count() const noexcept;
    [[nodiscard]] memory::LockContentionSnapshot contention_stats() const noexcept;

private:
    struct Slot {
        KernelObjectRef<KernelObject> object{};
        std::uint64_t generation{0};
        std::uint32_t granted_access{kAccessNone};
        bool alive{false};
        bool permanently_retired{false};
    };

    struct alignas(64) Shard {
        // Level 0.9 lock (ADR-018): never drop KernelObjectRef while holding this lock.
        mutable memory::ContentionSharedMutex mutex{};
        std::vector<Slot> slots{};
        std::vector<std::uint32_t> free_slots{};
    };

    [[nodiscard]] static constexpr GuestHandle pack_handle(
        std::uint32_t shard,
        std::uint32_t slot,
        std::uint64_t generation) noexcept {
        const std::uint64_t raw =
            (static_cast<std::uint64_t>(shard & 0x1Fu) << 59u) |
            (static_cast<std::uint64_t>(slot & 0x7FFFFu) << 40u) |
            (generation & kMaxGeneration40);
        return GuestHandle{raw};
    }

    [[nodiscard]] static constexpr std::uint32_t unpack_shard(GuestHandle h) noexcept {
        return static_cast<std::uint32_t>((h.value() >> 59u) & 0x1Fu);
    }

    [[nodiscard]] static constexpr std::uint32_t unpack_slot(GuestHandle h) noexcept {
        return static_cast<std::uint32_t>((h.value() >> 40u) & 0x7FFFFu);
    }

    [[nodiscard]] static constexpr std::uint64_t unpack_generation(GuestHandle h) noexcept {
        return h.value() & kMaxGeneration40;
    }

    [[nodiscard]] std::uint32_t preferred_shard_index() const noexcept;

    HandleTableConfig config_{};
    std::uint64_t max_generations_per_slot_{kMaxGeneration40};
    std::array<Shard, kShardCount> shards_{};
    std::atomic<std::size_t> active_handles_{0};
    std::atomic<std::size_t> permanently_retired_slots_{0};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace pz::kernel
