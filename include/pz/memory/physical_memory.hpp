// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace pz::memory {

struct PhysicalAllocationTag {};
using PhysicalAllocationId = core::StrongId<PhysicalAllocationTag, std::uint64_t>;

enum class BackingDomain : std::uint8_t {
    HostRamSection = 0,
    HostGpuSimulated = 1,
    TemporaryStaging = 2,
};

struct PhysicalBackingDesc {
    core::ByteSize size{0};
    platform::vm::PageAccess max_access{platform::vm::PageAccess::ReadWrite};
    BackingDomain domain{BackingDomain::HostRamSection};
    bool charge_title_budget{true};
    bool enforce_wx{false};
};

struct PhysicalBackingInfo {
    PhysicalAllocationId id{};
    core::ByteSize size{0};
    platform::vm::PageAccess max_access{platform::vm::PageAccess::NoAccess};
    BackingDomain domain{BackingDomain::HostRamSection};
    std::uint32_t active_mapping_count{0};
    bool owner_released{false};
};

class GuestVaManager;

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class PhysicalMemoryManager {
public:
    explicit PhysicalMemoryManager(
        MemoryBudgetTracker& budget,
        std::shared_ptr<IOsMemoryProvider> os_provider = nullptr);
    ~PhysicalMemoryManager() noexcept;

    PhysicalMemoryManager(const PhysicalMemoryManager&) = delete;
    PhysicalMemoryManager& operator=(const PhysicalMemoryManager&) = delete;

    [[nodiscard]] core::Result<PhysicalAllocationId> allocate(
        const PhysicalBackingDesc& desc) noexcept;
    [[nodiscard]] core::Status release(PhysicalAllocationId id) noexcept;
    [[nodiscard]] core::Result<PhysicalBackingInfo> query(PhysicalAllocationId id) const noexcept;
    [[nodiscard]] std::size_t active_backing_count() const noexcept;
    [[nodiscard]] LockContentionSnapshot contention_stats() const noexcept;

private:
    friend class GuestVaManager;

    struct MappingLease {
        void* section_handle{nullptr};
        std::uint64_t view_token{0};
    };

    struct ActiveView {
        std::uint64_t token{0};
        core::ByteSize size{0};
        std::uint64_t writable_bytes{0};
        std::uint64_t executable_bytes{0};
    };

    struct SurvivorSpec {
        core::ByteSize size{0};
        std::uint64_t writable_bytes{0};
        std::uint64_t executable_bytes{0};
    };

    struct BackingEntry {
        PhysicalAllocationId id{};
        core::ByteSize size{0};
        platform::vm::PageAccess max_access{platform::vm::PageAccess::NoAccess};
        BackingDomain domain{BackingDomain::HostRamSection};
        bool charge_title_budget{true};
        bool enforce_wx{false};
        void* section_handle{nullptr};
        bool owner_released{false};
        std::uint32_t writable_view_count{0};
        std::uint32_t executable_view_count{0};
        std::vector<ActiveView> active_views{};
    };

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

    struct alignas(64) Shard {
        mutable ContentionMutex mutex{};
        std::unordered_map<std::uint64_t, BackingEntry> entries{};
    };

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    static constexpr std::size_t kShardCount = 16;

    [[nodiscard]] Shard& shard_for(PhysicalAllocationId id) noexcept {
        return shards_[id.value() % kShardCount];
    }

    [[nodiscard]] const Shard& shard_for(PhysicalAllocationId id) const noexcept {
        return shards_[id.value() % kShardCount];
    }

    [[nodiscard]] core::Result<MappingLease> acquire_mapping(
        PhysicalAllocationId id,
        core::ByteSize backing_offset,
        core::ByteSize view_size,
        platform::vm::PageAccess requested_access) noexcept;

    void release_mapping(PhysicalAllocationId id, std::uint64_t view_token) noexcept;

    [[nodiscard]] core::Result<void*> get_section_handle(PhysicalAllocationId id) const noexcept;

    [[nodiscard]] core::Status apply_protect_transition(
        PhysicalAllocationId id,
        std::uint64_t view_token,
        std::uint64_t subrange_bytes,
        platform::vm::PageAccess prev_access,
        platform::vm::PageAccess new_access) noexcept;

    void revert_protect_transition(
        PhysicalAllocationId id,
        std::uint64_t view_token,
        std::uint64_t subrange_bytes,
        platform::vm::PageAccess applied_access,
        platform::vm::PageAccess prev_access) noexcept;

    [[nodiscard]] std::vector<std::uint64_t> replace_mapping_with_survivors(
        PhysicalAllocationId id,
        std::uint64_t old_token,
        std::span<const SurvivorSpec> survivors) noexcept;

    void destroy_entry_unlocked(const BackingEntry& entry) noexcept;

    MemoryBudgetTracker& budget_;
    std::shared_ptr<IOsMemoryProvider> os_provider_;
    std::atomic<std::uint64_t> next_id_{1};
    std::atomic<std::uint64_t> next_view_token_{1};
    std::atomic<std::size_t> active_count_{0};
    std::array<Shard, kShardCount> shards_{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace pz::memory
