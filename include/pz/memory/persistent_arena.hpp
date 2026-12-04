// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <memory>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/memory_units.hpp"
#include "pz/memory/os_memory_interface.hpp"

namespace pz::memory {

struct ArenaConfig {
    core::ByteSize reserve_size{binary_mib(256)};
    core::ByteSize chunk_size{binary_mib(2)};
    core::ByteSize max_thread_cache_bytes{binary_mib(1)};
    std::uint32_t shard_count{16};
};

struct ArenaBlock {
    VaHandle handle{};
    core::HostVirtAddr host_address{0};
    core::ByteSize requested_size{0};
    core::ByteSize allocated_size{0};
};

struct ArenaMetrics {
    std::uint64_t reserved_bytes{0};
    std::uint64_t committed_bytes{0};
    std::uint64_t peak_committed_bytes{0};
    std::uint64_t in_use_bytes{0};
    std::uint64_t peak_in_use_bytes{0};
    std::uint64_t free_committed_bytes{0};
    std::uint64_t thread_cache_bytes{0};
    std::uint64_t internal_fragmentation_bytes{0};
    double external_fragmentation_ratio{0.0};
    OsMemoryCallCounts os_calls{};
    LockContentionSnapshot contention{};
};

class PersistentBackingArena {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<PersistentBackingArena>> create(
        const ArenaConfig& config,
        MemoryBudgetTracker& budget,
        std::shared_ptr<IOsMemoryProvider> os_provider = nullptr) noexcept;

    ~PersistentBackingArena() noexcept;

    PersistentBackingArena(const PersistentBackingArena&) = delete;
    PersistentBackingArena& operator=(const PersistentBackingArena&) = delete;

    [[nodiscard]] core::Result<ArenaBlock> allocate(
        core::ByteSize size,
        std::uint64_t alignment = 4096) noexcept;

    [[nodiscard]] core::Status deallocate(VaHandle handle) noexcept;

    void flush_current_thread_cache() noexcept;
    core::ByteSize reclaim_idle_chunks() noexcept;

    [[nodiscard]] ArenaMetrics metrics() const noexcept;

private:
    struct Impl;
    explicit PersistentBackingArena(std::shared_ptr<Impl> impl) noexcept;

    std::shared_ptr<Impl> impl_{};
};

}  // namespace pz::memory
