// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/memory/persistent_arena.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace pz::memory {

namespace {

constexpr std::uint64_t kMinBlockSize = 4096ULL;

std::atomic<std::uint64_t> g_next_arena_id{1};
std::atomic<std::uint32_t> g_next_thread_slot{0};

std::uint32_t current_thread_shard_hint() noexcept {
    thread_local const std::uint32_t hint =
        g_next_thread_slot.fetch_add(1, std::memory_order_relaxed);
    return hint;
}

void atomic_update_peak(std::atomic<std::uint64_t>& peak, std::uint64_t candidate) noexcept {
    std::uint64_t cur = peak.load(std::memory_order_relaxed);
    while (candidate > cur &&
           !peak.compare_exchange_weak(
               cur, candidate, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

void atomic_sub_saturating(std::atomic<std::uint64_t>& counter, std::uint64_t delta) noexcept {
    std::uint64_t cur = counter.load(std::memory_order_relaxed);
    for (;;) {
        const std::uint64_t next = (cur >= delta) ? (cur - delta) : 0ULL;
        if (counter.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
    }
}

constexpr std::uint64_t pack_arena_handle_id(
    std::uint32_t shard_idx,
    std::uint32_t local_chunk_idx,
    std::uint32_t block_idx) noexcept {
    return (static_cast<std::uint64_t>(shard_idx) << 48u) |
           (static_cast<std::uint64_t>(local_chunk_idx) << 24u) |
           static_cast<std::uint64_t>(block_idx);
}

constexpr std::uint32_t unpack_shard_idx(std::uint64_t id) noexcept {
    return static_cast<std::uint32_t>(id >> 48u);
}

constexpr std::uint32_t unpack_chunk_idx(std::uint64_t id) noexcept {
    return static_cast<std::uint32_t>((id >> 24u) & 0x00FF'FFFFULL);
}

constexpr std::uint32_t unpack_block_idx(std::uint64_t id) noexcept {
    return static_cast<std::uint32_t>(id & 0x00FF'FFFFULL);
}

}  // namespace

struct PersistentBackingArena::Impl {
    struct BlockMeta {
        // Odd generation = allocated; even generation = free or cached in TLC.
        std::atomic<std::uint64_t> generation{0};
        std::atomic<std::uint64_t> requested_size{0};
        std::atomic<std::uint64_t> block_size{0};
        std::atomic<std::uint32_t> size_class_idx{0};
    };

    struct Chunk {
        std::uint64_t host_base{0};
        std::uint32_t shard_idx{0};
        std::uint32_t local_chunk_idx{0};
        bool committed{false};
        std::uint32_t size_class_idx{0};
        std::uint64_t block_size{0};
        std::uint32_t block_count{0};
        std::uint32_t max_blocks{0};
        // Count of blocks not currently in shard.free_lists (live or TLC-cached); mutated ONLY under shard.mutex.
        std::uint32_t outstanding_blocks{0};
        std::unique_ptr<BlockMeta[]> blocks{};
    };

    struct FreeBlockRef {
        std::uint32_t shard_idx{0};
        std::uint32_t local_chunk_idx{0};
        std::uint32_t block_idx{0};
        std::uint64_t host_addr{0};
    };

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

    struct alignas(64) Shard {
        mutable ContentionMutex mutex{};
        std::vector<std::unique_ptr<Chunk>> chunks{};
        std::vector<std::vector<FreeBlockRef>> free_lists{};
    };

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

    struct TlsArenaCache {
        std::uint64_t arena_id{0};
        std::weak_ptr<Impl> arena_weak{};
        std::uint64_t cached_bytes{0};
        std::vector<std::vector<FreeBlockRef>> by_class{};
    };

    struct ThreadCacheRegistry {
        std::vector<TlsArenaCache> entries{};

        ~ThreadCacheRegistry() noexcept {
            for (auto& entry : entries) {
                if (auto arena = entry.arena_weak.lock()) {
                    arena->flush_tls_cache(entry);
                }
            }
            entries.clear();
        }
    };

    static ThreadCacheRegistry& thread_registry() noexcept {
        thread_local ThreadCacheRegistry reg{};
        return reg;
    }

    Impl(
        std::uint64_t id,
        const ArenaConfig& cfg,
        core::HostVirtAddr base,
        std::uint32_t num_classes,
        MemoryBudgetTracker& budget_ref,
        std::shared_ptr<IOsMemoryProvider> provider) noexcept
        : arena_id(id),
          config(cfg),
          base_addr(base),
          num_size_classes(num_classes),
          budget(budget_ref),
          os_provider(std::move(provider)) {}

    ~Impl() noexcept {
        std::uint64_t committed_to_release = 0;
        for (auto& shard_ptr : shards) {
            if (!shard_ptr) {
                continue;
            }
            std::scoped_lock lock(shard_ptr->mutex);
            for (auto& ch : shard_ptr->chunks) {
                if (ch && ch->committed) {
                    committed_to_release += config.chunk_size.value();
                    ch->committed = false;
                }
            }
            shard_ptr->free_lists.clear();
            shard_ptr->chunks.clear();
        }

        if (committed_to_release > 0) {
            budget.release_host_ram(core::ByteSize{committed_to_release});
        }
        if (base_addr.value() != 0) {
            (void)os_provider->release_virtual(base_addr);
        }
    }

    void record_os_call(OsMemoryOp op) noexcept {
        const auto idx = static_cast<std::size_t>(op);
        if (idx < arena_os_calls.size()) {
            arena_os_calls[idx].fetch_add(1, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] std::uint32_t class_index_for_size(std::uint64_t class_bytes) const noexcept {
        const unsigned shift = static_cast<unsigned>(std::countr_zero(class_bytes)) -
                               static_cast<unsigned>(std::countr_zero(kMinBlockSize));
        return static_cast<std::uint32_t>(shift);
    }

    [[nodiscard]] std::uint64_t class_size_for_index(std::uint32_t idx) const noexcept {
        return kMinBlockSize << idx;
    }

    TlsArenaCache* find_or_create_tls(const std::shared_ptr<Impl>& self) noexcept {
        auto& reg = thread_registry();
        // Prune expired arena entries opportunistically.
        for (std::size_t i = 0; i < reg.entries.size();) {
            if (reg.entries[i].arena_id == arena_id) {
                return &reg.entries[i];
            }
            if (reg.entries[i].arena_weak.expired()) {
                reg.entries.erase(reg.entries.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
        try {
            TlsArenaCache entry{};
            entry.arena_id = arena_id;
            entry.arena_weak = self;
            entry.by_class.resize(num_size_classes);
            reg.entries.push_back(std::move(entry));
            return &reg.entries.back();
        } catch (const std::bad_alloc&) {
            return nullptr;
        }
    }

    void flush_tls_cache(TlsArenaCache& tls) noexcept {
        if (tls.cached_bytes == 0) {
            return;
        }

        // Group cached blocks by shard_idx so we acquire Level 4 shard locks in ascending order.
        struct ReturnItem {
            std::uint32_t class_idx{0};
            FreeBlockRef ref{};
        };
        std::vector<std::vector<ReturnItem>> per_shard(shards.size());
        std::uint64_t flushed_bytes = 0;

        for (std::uint32_t c = 0; c < tls.by_class.size(); ++c) {
            const std::uint64_t c_bytes = class_size_for_index(c);
            for (const auto& ref : tls.by_class[c]) {
                if (ref.shard_idx < per_shard.size()) {
                    try {
                        per_shard[ref.shard_idx].push_back(ReturnItem{.class_idx = c, .ref = ref});
                        flushed_bytes += c_bytes;
                    } catch (const std::bad_alloc&) {
                        // Fall back to locking immediately for this item below.
                        auto& shard = *shards[ref.shard_idx];
                        std::scoped_lock lock(shard.mutex);
                        shard.free_lists[c].push_back(ref);
                        free_committed_bytes.fetch_add(c_bytes, std::memory_order_acq_rel);
                        atomic_sub_saturating(thread_cache_bytes, c_bytes);
                        --shard.chunks[ref.local_chunk_idx]->outstanding_blocks;
                    }
                }
            }
            tls.by_class[c].clear();
        }
        tls.cached_bytes = 0;

        for (std::uint32_t s = 0; s < per_shard.size(); ++s) {
            if (per_shard[s].empty()) {
                continue;
            }
            auto& shard = *shards[s];
            std::scoped_lock lock(shard.mutex);
            for (const auto& item : per_shard[s]) {
                const std::uint64_t c_bytes = class_size_for_index(item.class_idx);
                try {
                    shard.free_lists[item.class_idx].push_back(item.ref);
                } catch (const std::bad_alloc&) {
                    // Best-effort capacity already reserved in normal operation.
                }
                free_committed_bytes.fetch_add(c_bytes, std::memory_order_acq_rel);
                --shard.chunks[item.ref.local_chunk_idx]->outstanding_blocks;
            }
        }

        if (flushed_bytes > 0) {
            atomic_sub_saturating(thread_cache_bytes, flushed_bytes);
        }
    }

    core::Result<ArenaBlock> allocate_from_shard(
        std::uint32_t shard_idx,
        std::uint32_t class_idx,
        std::uint64_t class_bytes,
        core::ByteSize requested_size) noexcept {
        auto& shard = *shards[shard_idx];
        std::scoped_lock lock(shard.mutex);

        // 1. Try existing free list in this shard.
        auto& free_list = shard.free_lists[class_idx];
        if (!free_list.empty()) {
            const FreeBlockRef ref = free_list.back();
            free_list.pop_back();
            Chunk& ch = *shard.chunks[ref.local_chunk_idx];
            BlockMeta& meta = ch.blocks[ref.block_idx];
            const std::uint64_t next_gen = meta.generation.load(std::memory_order_relaxed) + 1ULL;
            meta.requested_size.store(requested_size.value(), std::memory_order_relaxed);
            meta.generation.store(next_gen, std::memory_order_release);
            ++ch.outstanding_blocks;

            atomic_sub_saturating(free_committed_bytes, class_bytes);
            const std::uint64_t now_in_use =
                in_use_bytes.fetch_add(class_bytes, std::memory_order_acq_rel) + class_bytes;
            atomic_update_peak(peak_in_use_bytes, now_in_use);
            internal_frag_bytes.fetch_add(
                class_bytes - requested_size.value(), std::memory_order_relaxed);

            return ArenaBlock{
                .handle = VaHandle{
                    .id = pack_arena_handle_id(ref.shard_idx, ref.local_chunk_idx, ref.block_idx),
                    .generation = next_gen,
                },
                .host_address = core::HostVirtAddr{ref.host_addr},
                .requested_size = requested_size,
                .allocated_size = core::ByteSize{class_bytes},
            };
        }

        // 2. Lazily commit an idle uncommitted chunk in this shard.
        for (std::uint32_t ci = 0; ci < shard.chunks.size(); ++ci) {
            Chunk& ch = *shard.chunks[ci];
            if (ch.committed) {
                continue;
            }

            if (const auto b_st = budget.try_charge_host_ram(config.chunk_size); !b_st.has_value()) {
                return std::unexpected(b_st.error());
            }

            record_os_call(OsMemoryOp::CommitVirtual);
            if (const auto c_st = os_provider->commit_virtual(
                    core::HostVirtAddr{ch.host_base},
                    config.chunk_size,
                    platform::vm::PageAccess::ReadWrite);
                !c_st.has_value()) {
                budget.release_host_ram(config.chunk_size);
                return std::unexpected(c_st.error());
            }

            const auto block_count =
                static_cast<std::uint32_t>(config.chunk_size.value() / class_bytes);
            try {
                free_list.reserve(free_list.size() + (block_count > 0 ? block_count - 1u : 0u));
            } catch (const std::bad_alloc&) {
                record_os_call(OsMemoryOp::DecommitVirtual);
                (void)os_provider->decommit_virtual(
                    core::HostVirtAddr{ch.host_base}, config.chunk_size);
                budget.release_host_ram(config.chunk_size);
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfMemory, "failed to reserve chunk free list"));
            }

            ch.committed = true;
            ch.size_class_idx = class_idx;
            ch.block_size = class_bytes;
            ch.block_count = block_count;
            ch.outstanding_blocks = 1u;

            for (std::uint32_t bi = 0; bi < block_count; ++bi) {
                ch.blocks[bi].block_size.store(class_bytes, std::memory_order_relaxed);
                ch.blocks[bi].size_class_idx.store(class_idx, std::memory_order_relaxed);
                // Ensure generation is even before allocation (preserving monotonicity across re-commits).
                std::uint64_t g = ch.blocks[bi].generation.load(std::memory_order_relaxed);
                if ((g & 1ULL) != 0ULL) {
                    ++g;
                    ch.blocks[bi].generation.store(g, std::memory_order_relaxed);
                }
            }

            // Block 0 is returned to the caller; blocks 1..N-1 go into the shard free list.
            const std::uint64_t block0_gen =
                ch.blocks[0].generation.load(std::memory_order_relaxed) + 1ULL;
            ch.blocks[0].requested_size.store(requested_size.value(), std::memory_order_relaxed);
            ch.blocks[0].generation.store(block0_gen, std::memory_order_release);

            for (std::uint32_t bi = block_count; bi > 1u; --bi) {
                const std::uint32_t idx = bi - 1u;
                free_list.push_back(FreeBlockRef{
                    .shard_idx = shard_idx,
                    .local_chunk_idx = ci,
                    .block_idx = idx,
                    .host_addr = ch.host_base + (static_cast<std::uint64_t>(idx) * class_bytes),
                });
            }

            const std::uint64_t now_committed =
                committed_bytes.fetch_add(config.chunk_size.value(), std::memory_order_acq_rel) +
                config.chunk_size.value();
            atomic_update_peak(peak_committed_bytes, now_committed);

            const std::uint64_t added_free = config.chunk_size.value() - class_bytes;
            if (added_free > 0) {
                free_committed_bytes.fetch_add(added_free, std::memory_order_acq_rel);
            }

            const std::uint64_t now_in_use =
                in_use_bytes.fetch_add(class_bytes, std::memory_order_acq_rel) + class_bytes;
            atomic_update_peak(peak_in_use_bytes, now_in_use);
            internal_frag_bytes.fetch_add(
                class_bytes - requested_size.value(), std::memory_order_relaxed);

            return ArenaBlock{
                .handle = VaHandle{
                    .id = pack_arena_handle_id(shard_idx, ci, 0u),
                    .generation = block0_gen,
                },
                .host_address = core::HostVirtAddr{ch.host_base},
                .requested_size = requested_size,
                .allocated_size = core::ByteSize{class_bytes},
            };
        }

        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "shard has no available chunks"));
    }

    std::uint64_t arena_id{0};
    ArenaConfig config{};
    core::HostVirtAddr base_addr{0};
    std::uint32_t num_size_classes{0};
    MemoryBudgetTracker& budget;
    std::shared_ptr<IOsMemoryProvider> os_provider;
    std::vector<std::unique_ptr<Shard>> shards{};

    std::atomic<std::uint64_t> committed_bytes{0};
    std::atomic<std::uint64_t> peak_committed_bytes{0};
    std::atomic<std::uint64_t> in_use_bytes{0};
    std::atomic<std::uint64_t> peak_in_use_bytes{0};
    std::atomic<std::uint64_t> free_committed_bytes{0};
    std::atomic<std::uint64_t> thread_cache_bytes{0};
    std::atomic<std::uint64_t> internal_frag_bytes{0};
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(OsMemoryOp::Count)>
        arena_os_calls{};
};

PersistentBackingArena::PersistentBackingArena(std::shared_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

PersistentBackingArena::~PersistentBackingArena() noexcept {
    flush_current_thread_cache();
}

core::Result<std::unique_ptr<PersistentBackingArena>> PersistentBackingArena::create(
    const ArenaConfig& config,
    MemoryBudgetTracker& budget,
    std::shared_ptr<IOsMemoryProvider> os_provider) noexcept {
    const std::uint64_t alloc_gran = platform::vm::system_allocation_granularity();
    if (config.chunk_size.is_zero() || !core::is_power_of_two(config.chunk_size.value()) ||
        config.chunk_size.value() < alloc_gran) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "chunk_size must be a power of two >= 64 KiB allocation granularity"));
    }
    if (config.reserve_size.is_zero() || config.reserve_size.value() < config.chunk_size.value() ||
        !core::is_aligned(config.reserve_size.value(), config.chunk_size.value())) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "reserve_size must be a non-zero multiple of chunk_size"));
    }
    if (config.shard_count == 0) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "shard_count must be >= 1"));
    }

    std::shared_ptr<IOsMemoryProvider> provider =
        os_provider ? std::move(os_provider) : std::make_shared<Win32OsMemoryProvider>();

    const auto reserved = provider->reserve_virtual(config.reserve_size, config.chunk_size.value());
    if (!reserved.has_value()) {
        return std::unexpected(reserved.error());
    }

    const std::uint64_t total_chunks = config.reserve_size.value() / config.chunk_size.value();
    const std::uint32_t effective_shards = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(config.shard_count, total_chunks));
    const std::uint32_t num_classes = static_cast<std::uint32_t>(
        std::countr_zero(config.chunk_size.value()) - std::countr_zero(kMinBlockSize) + 1);

    std::shared_ptr<Impl> impl;
    try {
        impl = std::make_shared<Impl>(
            g_next_arena_id.fetch_add(1, std::memory_order_relaxed),
            config,
            reserved.value(),
            num_classes,
            budget,
            provider);
        impl->record_os_call(OsMemoryOp::ReserveVirtual);

        impl->shards.reserve(effective_shards);
        for (std::uint32_t s = 0; s < effective_shards; ++s) {
            auto shard = std::make_unique<Impl::Shard>();
            shard->free_lists.resize(num_classes);
            impl->shards.push_back(std::move(shard));
        }

        const auto max_blocks_per_chunk =
            static_cast<std::uint32_t>(config.chunk_size.value() / kMinBlockSize);
        for (std::uint64_t c = 0; c < total_chunks; ++c) {
            const auto shard_idx = static_cast<std::uint32_t>(c % effective_shards);
            auto& shard = *impl->shards[shard_idx];
            auto chunk = std::make_unique<Impl::Chunk>();
            chunk->host_base = reserved.value().value() + (c * config.chunk_size.value());
            chunk->shard_idx = shard_idx;
            chunk->local_chunk_idx = static_cast<std::uint32_t>(shard.chunks.size());
            chunk->max_blocks = max_blocks_per_chunk;
            chunk->blocks = std::make_unique<Impl::BlockMeta[]>(max_blocks_per_chunk);
            shard.chunks.push_back(std::move(chunk));
        }

        return std::unique_ptr<PersistentBackingArena>(
            new PersistentBackingArena(std::move(impl)));
    } catch (const std::bad_alloc&) {
        if (!impl) {
            (void)provider->release_virtual(reserved.value());
        }
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to initialize PersistentBackingArena"));
    }
}

core::Result<ArenaBlock> PersistentBackingArena::allocate(
    core::ByteSize size,
    std::uint64_t alignment) noexcept {
    if (size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "arena allocation size must be non-zero"));
    }
    if (alignment == 0) {
        alignment = kMinBlockSize;
    }
    if (!core::is_power_of_two(alignment)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation, "arena alignment must be a power of two"));
    }

    const std::uint64_t chunk_bytes = impl_->config.chunk_size.value();
    if (alignment > chunk_bytes || size.value() > chunk_bytes) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "arena allocation size and alignment must not exceed chunk_size"));
    }

    const std::uint64_t needed = std::max({kMinBlockSize, size.value(), alignment});
    const std::uint64_t class_bytes = std::bit_ceil(needed);
    if (class_bytes > chunk_bytes) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "rounded size class exceeds chunk_size"));
    }
    const std::uint32_t class_idx = impl_->class_index_for_size(class_bytes);

    // 1. Lock-free thread-local cache fast path!
    if (impl_->config.max_thread_cache_bytes.value() >= class_bytes) {
        if (auto* tls = impl_->find_or_create_tls(impl_);
            tls != nullptr && !tls->by_class[class_idx].empty()) {
            const Impl::FreeBlockRef ref = tls->by_class[class_idx].back();
            tls->by_class[class_idx].pop_back();
            tls->cached_bytes -= class_bytes;
            atomic_sub_saturating(impl_->thread_cache_bytes, class_bytes);

            Impl::Chunk& ch = *impl_->shards[ref.shard_idx]->chunks[ref.local_chunk_idx];
            // Block is already counted in ch.outstanding_blocks; zero chunk RMWs on TLC hit!
            Impl::BlockMeta& meta = ch.blocks[ref.block_idx];
            const std::uint64_t next_gen = meta.generation.load(std::memory_order_relaxed) + 1ULL;
            meta.requested_size.store(size.value(), std::memory_order_relaxed);
            meta.generation.store(next_gen, std::memory_order_release);

            const std::uint64_t now_in_use =
                impl_->in_use_bytes.fetch_add(class_bytes, std::memory_order_acq_rel) + class_bytes;
            atomic_update_peak(impl_->peak_in_use_bytes, now_in_use);
            impl_->internal_frag_bytes.fetch_add(
                class_bytes - size.value(), std::memory_order_relaxed);

            return ArenaBlock{
                .handle = VaHandle{
                    .id = pack_arena_handle_id(ref.shard_idx, ref.local_chunk_idx, ref.block_idx),
                    .generation = next_gen,
                },
                .host_address = core::HostVirtAddr{ref.host_addr},
                .requested_size = size,
                .allocated_size = core::ByteSize{class_bytes},
            };
        }
    }

    // 2. Central shard path: start at thread's preferred shard, spill across shards if needed.
    const std::size_t num_shards = impl_->shards.size();
    const std::uint32_t start_shard =
        static_cast<std::uint32_t>(current_thread_shard_hint() % num_shards);

    core::Error last_error =
        core::Error::make(core::ErrorCategory::OutOfMemory, "arena exhausted");

    for (std::size_t step = 0; step < num_shards; ++step) {
        const auto s = static_cast<std::uint32_t>((start_shard + step) % num_shards);
        auto res = impl_->allocate_from_shard(s, class_idx, class_bytes, size);
        if (res.has_value()) {
            return res;
        }
        last_error = res.error();
        // If OS commit or budget explicitly failed (not just shard full), abort immediately.
        if (last_error.category != core::ErrorCategory::OutOfMemory ||
            last_error.os_code != 0) {
            return std::unexpected(last_error);
        }
    }

    return std::unexpected(last_error);
}

core::Status PersistentBackingArena::deallocate(VaHandle handle) noexcept {
    if (!handle.is_valid() || (handle.generation & 1ULL) == 0ULL) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "invalid arena VaHandle"));
    }

    const std::uint32_t shard_idx = unpack_shard_idx(handle.id);
    const std::uint32_t chunk_idx = unpack_chunk_idx(handle.id);
    const std::uint32_t block_idx = unpack_block_idx(handle.id);

    if (shard_idx >= impl_->shards.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "arena handle shard out of range"));
    }
    auto& shard = *impl_->shards[shard_idx];
    if (chunk_idx >= shard.chunks.size()) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "arena handle chunk out of range"));
    }
    Impl::Chunk& ch = *shard.chunks[chunk_idx];
    if (block_idx >= ch.max_blocks) {
        return std::unexpected(
            core::Error::make(core::ErrorCategory::InvalidArgument, "arena block index out of range"));
    }

    Impl::BlockMeta& meta = ch.blocks[block_idx];
    // Read immutable-while-live fields before transitioning odd -> even generation.
    const std::uint64_t req_bytes = meta.requested_size.load(std::memory_order_acquire);
    const std::uint64_t class_bytes = meta.block_size.load(std::memory_order_acquire);
    const std::uint32_t class_idx = meta.size_class_idx.load(std::memory_order_acquire);

    std::uint64_t expected_gen = handle.generation;
    if (!meta.generation.compare_exchange_strong(
            expected_gen, expected_gen + 1ULL, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "double-free or stale arena VaHandle"));
    }

    const std::uint64_t host_addr =
        ch.host_base + (static_cast<std::uint64_t>(block_idx) * class_bytes);

    atomic_sub_saturating(impl_->in_use_bytes, class_bytes);
    atomic_sub_saturating(impl_->internal_frag_bytes, class_bytes - req_bytes);

    // 1. Try lock-free return to hard-capped thread-local cache (block stays counted in ch.outstanding_blocks).
    const std::uint64_t tlc_cap = impl_->config.max_thread_cache_bytes.value();
    if (tlc_cap >= class_bytes) {
        if (auto* tls = impl_->find_or_create_tls(impl_);
            tls != nullptr && (tls->cached_bytes + class_bytes <= tlc_cap)) {
            try {
                tls->by_class[class_idx].push_back(Impl::FreeBlockRef{
                    .shard_idx = shard_idx,
                    .local_chunk_idx = chunk_idx,
                    .block_idx = block_idx,
                    .host_addr = host_addr,
                });
                tls->cached_bytes += class_bytes;
                impl_->thread_cache_bytes.fetch_add(class_bytes, std::memory_order_acq_rel);
                return core::Status{};
            } catch (const std::bad_alloc&) {
                // Fall back to central shard push below.
            }
        }
    }

    // 2. Return directly to central shard free list.
    {
        std::scoped_lock lock(shard.mutex);
        try {
            shard.free_lists[class_idx].push_back(Impl::FreeBlockRef{
                .shard_idx = shard_idx,
                .local_chunk_idx = chunk_idx,
                .block_idx = block_idx,
                .host_addr = host_addr,
            });
        } catch (const std::bad_alloc&) {
            // Unreachable when free_list capacity was pre-reserved on chunk commit.
        }
        impl_->free_committed_bytes.fetch_add(class_bytes, std::memory_order_acq_rel);
        --ch.outstanding_blocks;
    }

    return core::Status{};
}

void PersistentBackingArena::flush_current_thread_cache() noexcept {
    if (!impl_) {
        return;
    }
    auto& reg = Impl::thread_registry();
    for (auto& entry : reg.entries) {
        if (entry.arena_id == impl_->arena_id) {
            impl_->flush_tls_cache(entry);
            break;
        }
    }
}

core::ByteSize PersistentBackingArena::reclaim_idle_chunks() noexcept {
    flush_current_thread_cache();

    std::uint64_t total_reclaimed = 0;
    const std::uint64_t chunk_bytes = impl_->config.chunk_size.value();

    for (auto& shard_ptr : impl_->shards) {
        auto& shard = *shard_ptr;
        std::scoped_lock lock(shard.mutex);
        for (std::uint32_t ci = 0; ci < shard.chunks.size(); ++ci) {
            auto& ch = *shard.chunks[ci];
            if (!ch.committed || ch.outstanding_blocks != 0) {
                continue;
            }

            // Decommit while holding shard.mutex so no concurrent allocate() can re-commit
            // and hand out this chunk before decommit_virtual completes.
            impl_->record_os_call(OsMemoryOp::DecommitVirtual);
            const auto dec_st = impl_->os_provider->decommit_virtual(
                core::HostVirtAddr{ch.host_base}, impl_->config.chunk_size);
            if (!dec_st.has_value()) {
                continue;
            }

            // Remove all blocks belonging to chunk `ci` from its size-class free list.
            auto& fl = shard.free_lists[ch.size_class_idx];
            std::erase_if(fl, [ci](const Impl::FreeBlockRef& ref) noexcept {
                return ref.local_chunk_idx == ci;
            });
            ch.committed = false;
            ch.block_count = 0;
            ch.block_size = 0;

            atomic_sub_saturating(impl_->free_committed_bytes, chunk_bytes);
            atomic_sub_saturating(impl_->committed_bytes, chunk_bytes);
            impl_->budget.release_host_ram(impl_->config.chunk_size);
            total_reclaimed += chunk_bytes;
        }
    }

    return core::ByteSize{total_reclaimed};
}

ArenaMetrics PersistentBackingArena::metrics() const noexcept {
    ArenaMetrics m{};
    m.reserved_bytes = impl_->config.reserve_size.value();
    m.committed_bytes = impl_->committed_bytes.load(std::memory_order_acquire);
    m.peak_committed_bytes = impl_->peak_committed_bytes.load(std::memory_order_acquire);
    m.in_use_bytes = impl_->in_use_bytes.load(std::memory_order_acquire);
    m.peak_in_use_bytes = impl_->peak_in_use_bytes.load(std::memory_order_acquire);
    m.free_committed_bytes = impl_->free_committed_bytes.load(std::memory_order_acquire);
    m.thread_cache_bytes = impl_->thread_cache_bytes.load(std::memory_order_acquire);
    m.internal_fragmentation_bytes = impl_->internal_frag_bytes.load(std::memory_order_acquire);

    for (std::size_t i = 0; i < impl_->arena_os_calls.size(); ++i) {
        m.os_calls.ops[i] = impl_->arena_os_calls[i].load(std::memory_order_relaxed);
    }

    std::uint64_t largest_free_block = 0;
    for (const auto& shard_ptr : impl_->shards) {
        m.contention += shard_ptr->mutex.snapshot();
        std::scoped_lock lock(shard_ptr->mutex);
        for (std::uint32_t c = 0; c < shard_ptr->free_lists.size(); ++c) {
            if (!shard_ptr->free_lists[c].empty()) {
                largest_free_block =
                    std::max(largest_free_block, impl_->class_size_for_index(c));
            }
        }
    }

    if (m.free_committed_bytes > 0) {
        const double ratio =
            1.0 - (static_cast<double>(largest_free_block) /
                   static_cast<double>(m.free_committed_bytes));
        m.external_fragmentation_ratio = std::clamp(ratio, 0.0, 1.0);
    } else {
        m.external_fragmentation_ratio = 0.0;
    }

    return m;
}

}  // namespace pz::memory
