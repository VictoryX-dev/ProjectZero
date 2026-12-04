// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/gpu_coherency.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d12.h>
#include <immintrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"
#include "pz/core/cpu_features.hpp"
#include "pz/core/scope.hpp"
#include "pz/core/time.hpp"
#include "pz/graphics/command_submission.hpp"

namespace pz::graphics {

namespace {

constexpr std::uint64_t kPageSize = 4096ULL;
constexpr std::uint64_t kMaxSmallBufferShadowDiffBytes = 65536ULL;  // 64 KiB cap (ADR-024)
constexpr std::size_t kShardCount = 32;

struct DirtySpan {
    std::uint64_t offset{0};
    std::uint64_t size{0};
};

void coalesce_dirty_spans(std::vector<DirtySpan>& spans, std::uint64_t merge_gap = 64ULL) {
    if (spans.size() <= 1) {
        return;
    }
    std::sort(spans.begin(), spans.end(), [](const DirtySpan& a, const DirtySpan& b) noexcept {
        return a.offset < b.offset;
    });
    std::size_t write_idx = 0;
    for (std::size_t i = 1; i < spans.size(); ++i) {
        DirtySpan& cur = spans[write_idx];
        const DirtySpan& next = spans[i];
        const std::uint64_t cur_end = cur.offset + cur.size;
        const std::uint64_t next_end = next.offset + next.size;
        if (next.offset <= cur_end + merge_gap) {
            cur.size = (std::max)(cur_end, next_end) - cur.offset;
        } else {
            ++write_idx;
            spans[write_idx] = next;
        }
    }
    spans.resize(write_idx + 1);
}

[[nodiscard]] D3D12_RESOURCE_STATES sanitize_state_for_queue(
    GpuResourceState state,
    GpuQueueType queue) noexcept {
    std::uint32_t bits = static_cast<std::uint32_t>(state);
    if (queue == GpuQueueType::Copy) {
        // Copy command lists only allow COMMON / COPY_DEST / COPY_SOURCE.
        return D3D12_RESOURCE_STATE_COMMON;
    }
    if (queue == GpuQueueType::Compute) {
        // Compute command lists disallow PIXEL_SHADER_RESOURCE, RENDER_TARGET, DEPTH_WRITE/READ.
        bits &= ~static_cast<std::uint32_t>(GpuResourceState::PixelShaderResource);
        bits &= ~static_cast<std::uint32_t>(GpuResourceState::RenderTarget);
        bits &= ~static_cast<std::uint32_t>(GpuResourceState::DepthWrite);
        bits &= ~static_cast<std::uint32_t>(GpuResourceState::DepthRead);
    }
    return static_cast<D3D12_RESOURCE_STATES>(bits);
}

[[nodiscard]] bool is_fence_completed(
    const memory::ITimelineProvider& timelines,
    const memory::FenceDependency& dep) noexcept {
    if (!dep.domain.is_valid() || dep.required_epoch == 0) {
        return true;
    }
    const auto cur = timelines.completed_epoch(dep.domain);
    return cur.has_value() && cur.value() >= dep.required_epoch;
}

// ---------------------------------------------------------------------------
// AVX2 + 64-bit Scalar Shadow Diff Scanner (SmallBufferShadowDiff)
// ---------------------------------------------------------------------------

#if defined(__clang__)
__attribute__((noinline, target("avx2")))
#elif defined(_MSC_VER)
__declspec(noinline)
#endif
void diff_and_update_shadow_avx2(
    const std::byte* src,
    std::byte* shadow,
    std::uint64_t size,
    std::vector<DirtySpan>& out_spans) {
    std::uint64_t off = 0;
    bool in_dirty = false;
    std::uint64_t dirty_start = 0;

    while (off + 32ULL <= size) {
        const __m256i v_src = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + off));
        const __m256i v_shd = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(shadow + off));
        const __m256i cmp = _mm256_cmpeq_epi8(v_src, v_shd);
        const int mask = _mm256_movemask_epi8(cmp);
        if (mask != -1) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(shadow + off), v_src);
            if (!in_dirty) {
                in_dirty = true;
                dirty_start = off;
            }
        } else if (in_dirty) {
            out_spans.push_back(DirtySpan{dirty_start, off - dirty_start});
            in_dirty = false;
        }
        off += 32ULL;
    }

    while (off < size) {
        if (src[off] != shadow[off]) {
            shadow[off] = src[off];
            if (!in_dirty) {
                in_dirty = true;
                dirty_start = off;
            }
        } else if (in_dirty) {
            out_spans.push_back(DirtySpan{dirty_start, off - dirty_start});
            in_dirty = false;
        }
        ++off;
    }

    if (in_dirty) {
        out_spans.push_back(DirtySpan{dirty_start, size - dirty_start});
    }
}

void diff_and_update_shadow_scalar(
    const std::byte* src,
    std::byte* shadow,
    std::uint64_t size,
    std::vector<DirtySpan>& out_spans) {
    std::uint64_t off = 0;
    bool in_dirty = false;
    std::uint64_t dirty_start = 0;

    while (off + 8ULL <= size) {
        std::uint64_t a = 0;
        std::uint64_t b = 0;
        std::memcpy(&a, src + off, 8);
        std::memcpy(&b, shadow + off, 8);
        if (a != b) {
            std::memcpy(shadow + off, &a, 8);
            if (!in_dirty) {
                in_dirty = true;
                dirty_start = off;
            }
        } else if (in_dirty) {
            out_spans.push_back(DirtySpan{dirty_start, off - dirty_start});
            in_dirty = false;
        }
        off += 8ULL;
    }

    while (off < size) {
        if (src[off] != shadow[off]) {
            shadow[off] = src[off];
            if (!in_dirty) {
                in_dirty = true;
                dirty_start = off;
            }
        } else if (in_dirty) {
            out_spans.push_back(DirtySpan{dirty_start, off - dirty_start});
            in_dirty = false;
        }
        ++off;
    }

    if (in_dirty) {
        out_spans.push_back(DirtySpan{dirty_start, size - dirty_start});
    }
}

// ---------------------------------------------------------------------------
// ASan-Safe Scoped VEH Registry for ScopedEpochPageTrap
// ---------------------------------------------------------------------------

struct TrapView {
    std::uintptr_t base{0};
    std::uint64_t size{0};
};

struct PageTrapEntry {
    SRWLOCK protect_lock = SRWLOCK_INIT;
    std::atomic<bool> armed{false};
    std::uint64_t total_size{0};
    std::uint64_t tile_size{kPageSize};
    std::size_t tile_count{0};
    std::vector<TrapView> views{};
    // Atomic per-tile flags: 0 = ReadOnly/clean, 1 = ReadWrite/dirty in current epoch.
    std::unique_ptr<std::atomic<std::uint8_t>[]> tile_dirty{};
    std::atomic<std::uint64_t> virtual_protect_calls{0};
    std::atomic<std::uint64_t> page_trap_faults{0};
};

SRWLOCK g_trap_registry_lock = SRWLOCK_INIT;
std::vector<PageTrapEntry*> g_active_trap_entries{};
PVOID g_veh_handle = nullptr;

LONG CALLBACK scoped_page_trap_veh(EXCEPTION_POINTERS* ep) noexcept {
    if (ep == nullptr || ep->ExceptionRecord == nullptr) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
    // Intercept ONLY write access violations (ExceptionInformation[0] == 1).
    // All other faults (including ASan shadow memory checks) pass straight through.
    if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        rec->NumberParameters < 2 ||
        rec->ExceptionInformation[0] != 1) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const auto fault_addr = static_cast<std::uintptr_t>(rec->ExceptionInformation[1]);

    AcquireSRWLockShared(&g_trap_registry_lock);
    PageTrapEntry* matched = nullptr;
    std::uint64_t matched_offset = 0;

    for (PageTrapEntry* entry : g_active_trap_entries) {
        if (entry == nullptr || !entry->armed.load(std::memory_order_acquire)) {
            continue;
        }
        for (const TrapView& v : entry->views) {
            if (fault_addr >= v.base && (fault_addr - v.base) < v.size) {
                matched = entry;
                matched_offset = static_cast<std::uint64_t>(fault_addr - v.base);
                break;
            }
        }
        if (matched != nullptr) {
            break;
        }
    }

    if (matched == nullptr) {
        ReleaseSRWLockShared(&g_trap_registry_lock);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const std::size_t tile_idx = static_cast<std::size_t>(matched_offset / matched->tile_size);
    if (tile_idx >= matched->tile_count) {
        ReleaseSRWLockShared(&g_trap_registry_lock);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    AcquireSRWLockExclusive(&matched->protect_lock);
    if (matched->armed.load(std::memory_order_acquire) &&
        matched->tile_dirty[tile_idx].load(std::memory_order_acquire) == 0) {
        const std::uint64_t tile_off = static_cast<std::uint64_t>(tile_idx) * matched->tile_size;
        const std::uint64_t tile_len =
            (std::min)(matched->tile_size, matched->total_size - tile_off);
        for (const TrapView& v : matched->views) {
            DWORD old_prot = 0;
            (void)VirtualProtect(
                reinterpret_cast<void*>(v.base + tile_off),
                static_cast<SIZE_T>(tile_len),
                PAGE_READWRITE,
                &old_prot);
            matched->virtual_protect_calls.fetch_add(1, std::memory_order_relaxed);
        }
        matched->tile_dirty[tile_idx].store(1, std::memory_order_release);
        matched->page_trap_faults.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&matched->protect_lock);
    ReleaseSRWLockShared(&g_trap_registry_lock);
    return EXCEPTION_CONTINUE_EXECUTION;
}

[[nodiscard]] core::Status register_trap_entry_global(PageTrapEntry* entry) noexcept {
    AcquireSRWLockExclusive(&g_trap_registry_lock);
    bool installed_here = false;
    if (g_veh_handle == nullptr) {
        g_veh_handle = AddVectoredExceptionHandler(1u, &scoped_page_trap_veh);
        if (g_veh_handle == nullptr) {
            const DWORD err = GetLastError();
            ReleaseSRWLockExclusive(&g_trap_registry_lock);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "AddVectoredExceptionHandler failed for ScopedEpochPageTrap",
                static_cast<std::uint32_t>(err)));
        }
        installed_here = true;
    }
    try {
        g_active_trap_entries.push_back(entry);
    } catch (const std::bad_alloc&) {
        if (installed_here && g_active_trap_entries.empty() && g_veh_handle != nullptr) {
            (void)RemoveVectoredExceptionHandler(g_veh_handle);
            g_veh_handle = nullptr;
        }
        ReleaseSRWLockExclusive(&g_trap_registry_lock);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to register ScopedEpochPageTrap VEH entry"));
    }
    ReleaseSRWLockExclusive(&g_trap_registry_lock);
    return core::Status{};
}

void unregister_trap_entry_global(PageTrapEntry* entry) noexcept {
    AcquireSRWLockExclusive(&g_trap_registry_lock);
    const auto it = std::find(g_active_trap_entries.begin(), g_active_trap_entries.end(), entry);
    if (it != g_active_trap_entries.end()) {
        g_active_trap_entries.erase(it);
    }
    if (g_active_trap_entries.empty() && g_veh_handle != nullptr) {
        (void)RemoveVectoredExceptionHandler(g_veh_handle);
        g_veh_handle = nullptr;
    }
    ReleaseSRWLockExclusive(&g_trap_registry_lock);
}

void disarm_and_restore_page_trap_rw(PageTrapEntry& entry) noexcept {
    AcquireSRWLockExclusive(&entry.protect_lock);
    const bool was_armed = entry.armed.exchange(false, std::memory_order_acq_rel);
    if (was_armed) {
        for (const TrapView& v : entry.views) {
            DWORD old_prot = 0;
            (void)VirtualProtect(
                reinterpret_cast<void*>(v.base),
                static_cast<SIZE_T>(v.size),
                PAGE_READWRITE,
                &old_prot);
            entry.virtual_protect_calls.fetch_add(1, std::memory_order_relaxed);
        }
        for (std::size_t i = 0; i < entry.tile_count; ++i) {
            entry.tile_dirty[i].store(0, std::memory_order_relaxed);
        }
    }
    ReleaseSRWLockExclusive(&entry.protect_lock);
}

// Adapter allowing both ICommandRecorder& and raw ID3D12GraphicsCommandList* to share
// identical snapshot & copy recording logic.
struct CommandSink {
    ICommandRecorder* recorder{nullptr};
    ID3D12GraphicsCommandList* raw_list{nullptr};

    void transition(
        ID3D12Resource* res,
        D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after) const noexcept {
        if (res == nullptr || before == after) {
            return;
        }
        if (recorder != nullptr) {
            recorder->transition_resource(res, before, after);
            recorder->flush_barriers();
        } else if (raw_list != nullptr) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            b.Transition.pResource = res;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = before;
            b.Transition.StateAfter = after;
            raw_list->ResourceBarrier(1, &b);
        }
    }

    void copy_buffer(
        ID3D12Resource* dst,
        std::uint64_t dst_off,
        ID3D12Resource* src,
        std::uint64_t src_off,
        std::uint64_t bytes) const noexcept {
        if (recorder != nullptr) {
            recorder->copy_buffer_region(dst, dst_off, src, src_off, bytes);
        } else if (raw_list != nullptr) {
            raw_list->CopyBufferRegion(dst, dst_off, src, src_off, bytes);
        }
    }
};

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct GpuCoherencyManager::Impl {
    struct PendingUploadRecord {
        std::uint64_t source_version{0};
        std::uint64_t bytes{0};
        memory::FenceDependency fence{};
    };

    struct PendingReadbackRecord {
        GpuResourceId readback_buffer_id{};
        std::uint64_t offset{0};
        std::uint64_t size{0};
        std::uint64_t captured_gpu_version{0};
        memory::FenceDependency fence{};
    };

    struct ResourceEntry {
        GpuResourceId id{};
        GpuResourceCoherencyClass coherency_class{
            GpuResourceCoherencyClass::ExplicitStagedUploadReadback};
        memory::PhysicalAllocationId backing_id{};
        std::uint64_t size_bytes{0};

        // GPU state
        ID3D12Resource* native_gpu_res{nullptr};
        D3D12_RESOURCE_STATES current_gpu_state{D3D12_RESOURCE_STATE_COMMON};
        std::byte* direct_gpu_mapped_ptr{nullptr};

        // CPU backing depending on coherency class:
        // - ImmutableGpu / ExplicitStagedUploadReadback: cpu_mirror
        // - PrivateWriteWatchCoherent: write_watch_alloc (VirtualAlloc MEM_WRITE_WATCH)
        // - SmallBufferShadowDiff: external_views[0] (or cpu_mirror if private) + shadow_buffer
        // - ScopedEpochPageTrap: page_trap_entry (views + atomic dirty tiles)
        std::vector<std::byte> cpu_mirror{};
        std::vector<std::byte> shadow_buffer{};
        void* write_watch_alloc{nullptr};
        std::uint64_t write_watch_alloc_size{0};
        std::vector<TrapView> alias_views{};
        std::unique_ptr<PageTrapEntry> page_trap{};

        // Coherency versions & dirty tracking
        std::uint64_t cpu_version{1};
        std::uint64_t gpu_version{0};
        std::array<std::uint64_t, 3> queue_visible_version{0, 0, 0};
        std::vector<DirtySpan> dirty_ranges{};
        std::vector<PendingUploadRecord> pending_uploads{};
        std::vector<PendingReadbackRecord> pending_readbacks{};
        memory::FenceDependency last_gpu_write_fence{};
        bool gpu_dirty{false};
        bool immutable_sealed{false};
        bool initial_full_sync_needed{true};

        // Telemetry
        std::uint64_t upload_bytes_copied{0};
        std::uint64_t readback_bytes_copied{0};
        std::uint64_t shadow_diff_scans{0};
        bool avx2_diff_used{false};
    };

    struct alignas(64) Shard {
        // Level 0.4 lock (ADR-023): acquired before Level 0.72 GpuMemoryManager.
        mutable memory::ContentionMutex mutex{};
        std::unordered_map<std::uint64_t, ResourceEntry> entries{};
    };

    D3d12DeviceContext& device;
    GpuMemoryManager& gpu_memory;
    memory::ITimelineProvider& timelines;
    bool avx2_available{false};
    std::array<Shard, kShardCount> shards{};

    // Monotonic cumulative counters for per-frame delta queries (Milestone 6).
    std::atomic<std::uint64_t> retired_virtual_protect_calls{0};
    std::atomic<std::uint64_t> retired_page_trap_faults{0};
    std::atomic<std::uint64_t> total_shadow_diff_scan_ns{0};
    std::atomic<std::uint64_t> total_shadow_diff_scans{0};
    std::atomic<std::uint64_t> total_uploaded_bytes{0};
    std::atomic<std::uint64_t> total_readback_bytes{0};
    mutable std::mutex delta_mutex{};
    CoherencyFrameDeltas last_consumed_totals{};

    Impl(
        D3d12DeviceContext& dev,
        GpuMemoryManager& mem,
        memory::ITimelineProvider& tl) noexcept
        : device(dev),
          gpu_memory(mem),
          timelines(tl),
          avx2_available(core::cpu_features().can_use_avx2()) {}

    ~Impl() noexcept {
        shutdown_internal();
    }

    [[nodiscard]] Shard& shard_for(GpuResourceId id) noexcept {
        return shards[id.value() % kShardCount];
    }

    [[nodiscard]] const Shard& shard_for(GpuResourceId id) const noexcept {
        return shards[id.value() % kShardCount];
    }

    void poll_pending_transfers_unlocked(ResourceEntry& e) noexcept {
        // Reclaim completed uploads.
        std::erase_if(e.pending_uploads, [&](const PendingUploadRecord& u) noexcept {
            return is_fence_completed(timelines, u.fence);
        });

        // Harvest completed readbacks into CPU backing!
        std::size_t idx = 0;
        while (idx < e.pending_readbacks.size()) {
            PendingReadbackRecord& rb = e.pending_readbacks[idx];
            if (!is_fence_completed(timelines, rb.fence)) {
                ++idx;
                continue;
            }
            const auto rb_info = gpu_memory.query_resource(rb.readback_buffer_id);
            if (rb_info.has_value() && rb_info->mapped_cpu_ptr != nullptr) {
                std::byte* dst_cpu = primary_cpu_ptr_unlocked(e);
                if (dst_cpu != nullptr && rb.offset + rb.size <= e.size_bytes) {
                    if (e.page_trap && e.page_trap->armed.load(std::memory_order_acquire)) {
                        disarm_and_restore_page_trap_rw(*e.page_trap);
                    }
                    std::memcpy(dst_cpu + rb.offset, rb_info->mapped_cpu_ptr, static_cast<std::size_t>(rb.size));
                    if (e.coherency_class == GpuResourceCoherencyClass::SmallBufferShadowDiff &&
                        e.shadow_buffer.size() == e.size_bytes) {
                        std::memcpy(
                            e.shadow_buffer.data() + rb.offset,
                            rb_info->mapped_cpu_ptr,
                            static_cast<std::size_t>(rb.size));
                    }
                    if (e.coherency_class == GpuResourceCoherencyClass::PrivateWriteWatchCoherent &&
                        e.write_watch_alloc != nullptr) {
                        (void)ResetWriteWatch(e.write_watch_alloc, static_cast<SIZE_T>(e.write_watch_alloc_size));
                    }
                    e.readback_bytes_copied += rb.size;
                    total_readback_bytes.fetch_add(rb.size, std::memory_order_relaxed);
                }
            }
            if (rb.captured_gpu_version >= e.gpu_version) {
                e.gpu_dirty = false;
                e.cpu_version = (std::max)(e.cpu_version, rb.captured_gpu_version);
            }
            (void)gpu_memory.retire_resource(rb.readback_buffer_id, {});
            e.pending_readbacks.erase(
                e.pending_readbacks.begin() + static_cast<std::ptrdiff_t>(idx));
        }
    }

    [[nodiscard]] static std::byte* primary_cpu_ptr_unlocked(ResourceEntry& e) noexcept {
        switch (e.coherency_class) {
            case GpuResourceCoherencyClass::ImmutableGpu:
            case GpuResourceCoherencyClass::ExplicitStagedUploadReadback:
                return e.cpu_mirror.empty() ? nullptr : e.cpu_mirror.data();
            case GpuResourceCoherencyClass::PrivateWriteWatchCoherent:
                return static_cast<std::byte*>(e.write_watch_alloc);
            case GpuResourceCoherencyClass::SmallBufferShadowDiff:
                if (!e.alias_views.empty()) {
                    return reinterpret_cast<std::byte*>(e.alias_views[0].base);
                }
                return e.cpu_mirror.empty() ? nullptr : e.cpu_mirror.data();
            case GpuResourceCoherencyClass::ScopedEpochPageTrap:
                if (e.page_trap && !e.page_trap->views.empty()) {
                    return reinterpret_cast<std::byte*>(e.page_trap->views[0].base);
                }
                return nullptr;
            case GpuResourceCoherencyClass::DirectGpuUploadHeap:
                return e.direct_gpu_mapped_ptr;
            case GpuResourceCoherencyClass::UnsynchronizedConcurrentCpuGpuAliased:
                return nullptr;
        }
        return nullptr;
    }

    [[nodiscard]] core::Result<CoherencyPrepareResult> prepare_impl(
        GpuResourceId id,
        const CommandSink& sink,
        GpuQueueType target_queue,
        memory::FenceDependency completion_fence,
        GpuResourceState target_state,
        bool rearm_page_trap_after_sync) noexcept {
        if (!id.is_valid()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "invalid GpuResourceId"));
        }
        if (sink.recorder == nullptr && sink.raw_list == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "null command recorder/list"));
        }

        Shard& shard = shard_for(id);
        std::unique_lock lock{shard.mutex};
        const auto it = shard.entries.find(id.value());
        if (it == shard.entries.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "coherent resource not found"));
        }
        ResourceEntry& e = it->second;
        poll_pending_transfers_unlocked(e);

        const D3D12_RESOURCE_STATES dst_state = sanitize_state_for_queue(target_state, target_queue);
        const std::size_t q_idx = static_cast<std::size_t>(target_queue);

        // Class 6: DirectGpuUploadHeap — flush CPU write-combining store buffers, no copy!
        if (e.coherency_class == GpuResourceCoherencyClass::DirectGpuUploadHeap) {
            std::atomic_thread_fence(std::memory_order_release);
            _mm_sfence();
            if (e.current_gpu_state != dst_state) {
                sink.transition(e.native_gpu_res, e.current_gpu_state, dst_state);
                e.current_gpu_state = dst_state;
            }
            e.gpu_version = (std::max)(e.gpu_version, e.cpu_version);
            if (q_idx < 3) {
                e.queue_visible_version[q_idx] = e.gpu_version;
            }
            return CoherencyPrepareResult{};
        }

        // Collect dirty spans per class while holding Level 0.4 shard lock.
        std::vector<DirtySpan> spans{};
        try {
            switch (e.coherency_class) {
                case GpuResourceCoherencyClass::ImmutableGpu: {
                    if (!e.immutable_sealed) {
                        spans.push_back(DirtySpan{0ULL, e.size_bytes});
                    }
                    break;
                }
                case GpuResourceCoherencyClass::ExplicitStagedUploadReadback: {
                    spans = std::move(e.dirty_ranges);
                    e.dirty_ranges.clear();
                    break;
                }
                case GpuResourceCoherencyClass::PrivateWriteWatchCoherent: {
                    if (e.initial_full_sync_needed) {
                        spans.push_back(DirtySpan{0ULL, e.size_bytes});
                        (void)ResetWriteWatch(
                            e.write_watch_alloc, static_cast<SIZE_T>(e.write_watch_alloc_size));
                        e.initial_full_sync_needed = false;
                    } else if (e.write_watch_alloc != nullptr) {
                        const std::size_t max_pages =
                            static_cast<std::size_t>((e.write_watch_alloc_size + kPageSize - 1) / kPageSize);
                        std::vector<void*> addrs(max_pages);
                        ULONG_PTR count = static_cast<ULONG_PTR>(max_pages);
                        DWORD granularity = 0;
                        const UINT rc = GetWriteWatch(
                            WRITE_WATCH_FLAG_RESET,
                            e.write_watch_alloc,
                            static_cast<SIZE_T>(e.write_watch_alloc_size),
                            addrs.data(),
                            &count,
                            &granularity);
                        if (rc != 0) {
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::PlatformWin32,
                                "GetWriteWatch failed",
                                static_cast<std::uint32_t>(GetLastError())));
                        }
                        const auto base_u = reinterpret_cast<std::uintptr_t>(e.write_watch_alloc);
                        const std::uint64_t page_gran =
                            (granularity != 0) ? static_cast<std::uint64_t>(granularity) : kPageSize;
                        for (ULONG_PTR i = 0; i < count; ++i) {
                            const auto addr_u = reinterpret_cast<std::uintptr_t>(addrs[i]);
                            if (addr_u >= base_u) {
                                const std::uint64_t off = static_cast<std::uint64_t>(addr_u - base_u);
                                if (off < e.size_bytes) {
                                    const std::uint64_t len = (std::min)(page_gran, e.size_bytes - off);
                                    spans.push_back(DirtySpan{off, len});
                                }
                            }
                        }
                    }
                    // Also merge any explicitly recorded write_cpu_range dirty spans.
                    for (const auto& ds : e.dirty_ranges) {
                        spans.push_back(ds);
                    }
                    e.dirty_ranges.clear();
                    break;
                }
                case GpuResourceCoherencyClass::SmallBufferShadowDiff: {
                    const std::byte* cpu_src = primary_cpu_ptr_unlocked(e);
                    if (cpu_src == nullptr) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidState,
                            "SmallBufferShadowDiff has no CPU backing"));
                    }
                    if (e.initial_full_sync_needed) {
                        std::memcpy(
                            e.shadow_buffer.data(), cpu_src, static_cast<std::size_t>(e.size_bytes));
                        spans.push_back(DirtySpan{0ULL, e.size_bytes});
                        e.initial_full_sync_needed = false;
                    } else {
                        ++e.shadow_diff_scans;
                        total_shadow_diff_scans.fetch_add(1, std::memory_order_relaxed);
                        const core::Timestamp scan_start = core::MonotonicClock::now();
                        if (avx2_available) {
                            e.avx2_diff_used = true;
                            diff_and_update_shadow_avx2(
                                cpu_src, e.shadow_buffer.data(), e.size_bytes, spans);
                        } else {
                            diff_and_update_shadow_scalar(
                                cpu_src, e.shadow_buffer.data(), e.size_bytes, spans);
                        }
                        const core::Duration scan_dur =
                            core::elapsed_between(scan_start, core::MonotonicClock::now());
                        total_shadow_diff_scan_ns.fetch_add(
                            scan_dur.nanoseconds, std::memory_order_relaxed);
                    }
                    e.dirty_ranges.clear();
                    break;
                }
                case GpuResourceCoherencyClass::ScopedEpochPageTrap: {
                    if (!e.page_trap) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidState,
                            "ScopedEpochPageTrap has no trap entry"));
                    }
                    PageTrapEntry& trap = *e.page_trap;
                    // Atomically harvest dirty tiles AND re-protect ONLY those harvested tiles
                    // to PAGE_READONLY while holding protect_lock BEFORE memcpy reads them.
                    // Because memcpy only reads (legal on PAGE_READONLY), any concurrent CPU write
                    // during or after memcpy immediately faults in VEH for the next epoch — zero
                    // lost dirty tiles!
                    AcquireSRWLockExclusive(&trap.protect_lock);
                    const auto unlock_trap = core::make_scope_exit(
                        [&trap]() noexcept { ReleaseSRWLockExclusive(&trap.protect_lock); });
                    const bool was_armed = trap.armed.load(std::memory_order_acquire);
                    if (e.initial_full_sync_needed) {
                        spans.push_back(DirtySpan{0ULL, e.size_bytes});
                        e.initial_full_sync_needed = false;
                        if (rearm_page_trap_after_sync) {
                            if (!was_armed) {
                                for (const TrapView& v : trap.views) {
                                    DWORD old_prot = 0;
                                    (void)VirtualProtect(
                                        reinterpret_cast<void*>(v.base),
                                        static_cast<SIZE_T>(v.size),
                                        PAGE_READONLY,
                                        &old_prot);
                                    trap.virtual_protect_calls.fetch_add(
                                        1, std::memory_order_relaxed);
                                }
                                for (std::size_t ti = 0; ti < trap.tile_count; ++ti) {
                                    trap.tile_dirty[ti].store(0, std::memory_order_relaxed);
                                }
                                trap.armed.store(true, std::memory_order_release);
                            } else {
                                for (std::size_t ti = 0; ti < trap.tile_count; ++ti) {
                                    if (trap.tile_dirty[ti].exchange(
                                            0, std::memory_order_acq_rel) != 0) {
                                        const std::uint64_t off =
                                            static_cast<std::uint64_t>(ti) * trap.tile_size;
                                        const std::uint64_t len =
                                            (std::min)(trap.tile_size, e.size_bytes - off);
                                        for (const TrapView& v : trap.views) {
                                            DWORD old_prot = 0;
                                            (void)VirtualProtect(
                                                reinterpret_cast<void*>(v.base + off),
                                                static_cast<SIZE_T>(len),
                                                PAGE_READONLY,
                                                &old_prot);
                                            trap.virtual_protect_calls.fetch_add(
                                                1, std::memory_order_relaxed);
                                        }
                                    }
                                }
                            }
                        } else {
                            for (std::size_t ti = 0; ti < trap.tile_count; ++ti) {
                                trap.tile_dirty[ti].store(0, std::memory_order_relaxed);
                            }
                        }
                    } else {
                        for (std::size_t ti = 0; ti < trap.tile_count; ++ti) {
                            if (trap.tile_dirty[ti].exchange(0, std::memory_order_acq_rel) != 0) {
                                const std::uint64_t off =
                                    static_cast<std::uint64_t>(ti) * trap.tile_size;
                                const std::uint64_t len =
                                    (std::min)(trap.tile_size, e.size_bytes - off);
                                spans.push_back(DirtySpan{off, len});
                                if (rearm_page_trap_after_sync && was_armed) {
                                    for (const TrapView& v : trap.views) {
                                        DWORD old_prot = 0;
                                        (void)VirtualProtect(
                                            reinterpret_cast<void*>(v.base + off),
                                            static_cast<SIZE_T>(len),
                                            PAGE_READONLY,
                                            &old_prot);
                                        trap.virtual_protect_calls.fetch_add(
                                            1, std::memory_order_relaxed);
                                    }
                                }
                            }
                        }
                        if (rearm_page_trap_after_sync && !was_armed) {
                            for (const TrapView& v : trap.views) {
                                DWORD old_prot = 0;
                                (void)VirtualProtect(
                                    reinterpret_cast<void*>(v.base),
                                    static_cast<SIZE_T>(v.size),
                                    PAGE_READONLY,
                                    &old_prot);
                                trap.virtual_protect_calls.fetch_add(
                                    1, std::memory_order_relaxed);
                            }
                            trap.armed.store(true, std::memory_order_release);
                        }
                    }
                    for (const auto& ds : e.dirty_ranges) {
                        spans.push_back(ds);
                    }
                    e.dirty_ranges.clear();
                    break;
                }
                case GpuResourceCoherencyClass::DirectGpuUploadHeap:
                case GpuResourceCoherencyClass::UnsynchronizedConcurrentCpuGpuAliased:
                    break;
            }
        } catch (const std::bad_alloc&) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to collect dirty spans"));
        }

        coalesce_dirty_spans(spans);

        std::uint64_t total_dirty_bytes = 0;
        for (const auto& s : spans) {
            total_dirty_bytes += s.size;
        }

        CoherencyPrepareResult prep{};
        if (total_dirty_bytes > 0) {
            const std::byte* cpu_src = primary_cpu_ptr_unlocked(e);
            if (cpu_src == nullptr) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState, "coherent resource has null CPU backing"));
            }

            // Copy all dirty spans RIGHT NOW into a single immutable submission-scoped UPLOAD ring
            // snapshot slice so subsequent CPU writes during pending GPU transfer NEVER corrupt
            // the in-flight GPU copy!
            std::array<memory::FenceDependency, 1> dep_arr{completion_fence};
            const auto dep_span =
                (completion_fence.domain.is_valid() && completion_fence.required_epoch != 0)
                    ? std::span<const memory::FenceDependency>(dep_arr)
                    : std::span<const memory::FenceDependency>{};

            auto slice_res = gpu_memory.allocate_upload_slice(total_dirty_bytes, 256ULL, dep_span);
            if (!slice_res.has_value()) {
                // Restore dirty ranges if upload ring was exhausted so nothing is lost.
                try {
                    e.dirty_ranges.insert(e.dirty_ranges.end(), spans.begin(), spans.end());
                } catch (...) {
                }
                return std::unexpected(slice_res.error());
            }
            const UploadSlice slice = slice_res.value();

            std::uint64_t slice_cursor = 0;
            for (const auto& s : spans) {
                std::memcpy(
                    slice.mapped_cpu_ptr + slice_cursor,
                    cpu_src + s.offset,
                    static_cast<std::size_t>(s.size));
                slice_cursor += s.size;
            }

            // Record explicit D3D12 transitions & copies.
            if (e.current_gpu_state != D3D12_RESOURCE_STATE_COPY_DEST) {
                sink.transition(e.native_gpu_res, e.current_gpu_state, D3D12_RESOURCE_STATE_COPY_DEST);
                e.current_gpu_state = D3D12_RESOURCE_STATE_COPY_DEST;
            }

            slice_cursor = 0;
            for (const auto& s : spans) {
                sink.copy_buffer(
                    e.native_gpu_res, s.offset, slice.upload_resource, slice.offset + slice_cursor, s.size);
                slice_cursor += s.size;
            }

            if (e.current_gpu_state != dst_state) {
                sink.transition(e.native_gpu_res, e.current_gpu_state, dst_state);
                e.current_gpu_state = dst_state;
            }

            ++e.cpu_version;
            e.gpu_version = e.cpu_version;
            e.upload_bytes_copied += total_dirty_bytes;
            total_uploaded_bytes.fetch_add(total_dirty_bytes, std::memory_order_relaxed);

            try {
                e.pending_uploads.push_back(PendingUploadRecord{
                    .source_version = e.cpu_version,
                    .bytes = total_dirty_bytes,
                    .fence = completion_fence,
                });
            } catch (...) {
            }

            prep.upload_bytes_copied = total_dirty_bytes;
            prep.dirty_ranges_uploaded = spans.size();
            prep.upload_slice_token = slice.slice_token;
            prep.upload_recorded = true;
        } else if (e.current_gpu_state != dst_state) {
            sink.transition(e.native_gpu_res, e.current_gpu_state, dst_state);
            e.current_gpu_state = dst_state;
        }

        // Finalize class-specific post-snapshot state.
        if (e.coherency_class == GpuResourceCoherencyClass::ImmutableGpu && !e.immutable_sealed) {
            e.immutable_sealed = true;
            e.cpu_mirror.clear();
            e.cpu_mirror.shrink_to_fit();
        }

        if (q_idx < 3) {
            e.queue_visible_version[q_idx] = e.gpu_version;
        }
        return prep;
    }

    [[nodiscard]] core::Status schedule_readback_impl(
        GpuResourceId id,
        std::uint64_t offset,
        std::uint64_t size,
        const CommandSink& sink,
        GpuQueueType queue,
        memory::FenceDependency readback_fence) noexcept {
        if (!id.is_valid() || size == 0) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "invalid readback resource or zero size"));
        }
        if (sink.recorder == nullptr && sink.raw_list == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "null command recorder/list"));
        }

        Shard& shard = shard_for(id);
        std::unique_lock lock{shard.mutex};
        const auto it = shard.entries.find(id.value());
        if (it == shard.entries.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "coherent resource not found"));
        }
        ResourceEntry& e = it->second;
        if (const auto vr = core::validate_subrange(e.size_bytes, offset, size); !vr.has_value()) {
            return std::unexpected(vr.error());
        }

        GpuBufferDesc rb_desc{};
        rb_desc.size = core::ByteSize{size};
        rb_desc.domain = GpuHeapDomain::Readback;
        rb_desc.allow_uav = false;
        rb_desc.use_placed_suballocation = false;
        rb_desc.debug_name = "PZ_CoherencyReadback";
        auto rb_id_res = gpu_memory.create_buffer(rb_desc);
        if (!rb_id_res.has_value()) {
            return std::unexpected(rb_id_res.error());
        }
        const GpuResourceId rb_id = rb_id_res.value();
        ID3D12Resource* const rb_native = gpu_memory.native_resource(rb_id);
        if (rb_native == nullptr) {
            (void)gpu_memory.retire_resource(rb_id, {});
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState, "readback buffer has null native resource"));
        }

        const D3D12_RESOURCE_STATES prev_state = e.current_gpu_state;
        const D3D12_RESOURCE_STATES restore_state =
            (queue == GpuQueueType::Copy)
                ? D3D12_RESOURCE_STATE_COMMON
                : sanitize_state_for_queue(static_cast<GpuResourceState>(prev_state), queue);

        if (e.current_gpu_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
            sink.transition(e.native_gpu_res, e.current_gpu_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            e.current_gpu_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        }
        sink.copy_buffer(rb_native, 0ULL, e.native_gpu_res, offset, size);
        if (e.current_gpu_state != restore_state) {
            sink.transition(e.native_gpu_res, e.current_gpu_state, restore_state);
            e.current_gpu_state = restore_state;
        }

        try {
            e.pending_readbacks.push_back(PendingReadbackRecord{
                .readback_buffer_id = rb_id,
                .offset = offset,
                .size = size,
                .captured_gpu_version = e.gpu_version,
                .fence = readback_fence,
            });
        } catch (const std::bad_alloc&) {
            (void)gpu_memory.retire_resource(rb_id, {});
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to record pending readback"));
        }
        return core::Status{};
    }

    void cleanup_entry_cpu_backing(ResourceEntry& e) noexcept {
        if (e.page_trap) {
            disarm_and_restore_page_trap_rw(*e.page_trap);
            retired_virtual_protect_calls.fetch_add(
                e.page_trap->virtual_protect_calls.load(std::memory_order_acquire),
                std::memory_order_relaxed);
            retired_page_trap_faults.fetch_add(
                e.page_trap->page_trap_faults.load(std::memory_order_acquire),
                std::memory_order_relaxed);
            unregister_trap_entry_global(e.page_trap.get());
            e.page_trap.reset();
        }
        if (e.write_watch_alloc != nullptr) {
            (void)VirtualFree(e.write_watch_alloc, 0, MEM_RELEASE);
            e.write_watch_alloc = nullptr;
            e.write_watch_alloc_size = 0;
        }
        for (auto& rb : e.pending_readbacks) {
            std::array<memory::FenceDependency, 1> dep{rb.fence};
            const auto span =
                (rb.fence.domain.is_valid() && rb.fence.required_epoch != 0)
                    ? std::span<const memory::FenceDependency>(dep)
                    : std::span<const memory::FenceDependency>{};
            (void)gpu_memory.retire_resource(rb.readback_buffer_id, span);
        }
        e.pending_readbacks.clear();
    }

    void shutdown_internal() noexcept {
        for (Shard& shard : shards) {
            std::vector<ResourceEntry> extracted{};
            {
                std::unique_lock lock{shard.mutex};
                for (auto& [k, entry] : shard.entries) {
                    (void)k;
                    extracted.push_back(std::move(entry));
                }
                shard.entries.clear();
            }
            for (auto& entry : extracted) {
                cleanup_entry_cpu_backing(entry);
                (void)gpu_memory.retire_resource(entry.id, {});
            }
        }
    }
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void GpuCoherencyManager::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

GpuCoherencyManager::GpuCoherencyManager(
    D3d12DeviceContext& device,
    GpuMemoryManager& gpu_memory,
    memory::ITimelineProvider& timelines) noexcept
    : impl_(new (std::nothrow) Impl(device, gpu_memory, timelines)) {}

GpuCoherencyManager::~GpuCoherencyManager() noexcept = default;

core::Result<GpuResourceId> GpuCoherencyManager::register_resource(
    const CoherentResourceDesc& desc) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "GpuCoherencyManager failed to initialize"));
    }

    // Class 7: Hardware-bounded unsupported class (ADR-012 / ADR-024).
    if (desc.coherency_class == GpuResourceCoherencyClass::UnsynchronizedConcurrentCpuGpuAliased) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "UnsynchronizedConcurrentCpuGpuAliased is unsupported on discrete PCIe VRAM (ADR-012)"));
    }

    if (desc.size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "coherent resource size must be non-zero"));
    }

    if (desc.coherency_class == GpuResourceCoherencyClass::SmallBufferShadowDiff &&
        desc.size.value() > kMaxSmallBufferShadowDiffBytes) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "SmallBufferShadowDiff exceeds 64 KiB size cap (use ScopedEpochPageTrap)"));
    }

    if (desc.coherency_class == GpuResourceCoherencyClass::ScopedEpochPageTrap) {
        if (desc.external_cpu_view == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "ScopedEpochPageTrap requires a page-aligned external_cpu_view"));
        }
        const auto view_addr = reinterpret_cast<std::uintptr_t>(desc.external_cpu_view);
        if (!core::is_aligned(static_cast<std::uint64_t>(view_addr), kPageSize) ||
            !core::is_aligned(desc.size.value(), kPageSize)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "ScopedEpochPageTrap view and size must be 4 KiB page-aligned"));
        }
        if (desc.page_trap_tile_size < kPageSize ||
            !core::is_power_of_two(desc.page_trap_tile_size)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "page_trap_tile_size must be a power-of-two >= 4 KiB"));
        }
    }

    // Allocate the underlying GPU buffer.
    GpuBufferDesc buf_desc{};
    buf_desc.size = desc.size;
    buf_desc.allow_uav = desc.allow_gpu_uav;
    buf_desc.debug_name = desc.debug_name;
    if (desc.coherency_class == GpuResourceCoherencyClass::DirectGpuUploadHeap) {
        buf_desc.domain = GpuHeapDomain::GpuUploadDirect;
        buf_desc.use_placed_suballocation = false;
    } else {
        buf_desc.domain = GpuHeapDomain::DefaultDeviceLocal;
        buf_desc.use_placed_suballocation = desc.use_placed_suballocation;
    }

    auto gpu_id_res = impl_->gpu_memory.create_buffer(buf_desc);
    if (!gpu_id_res.has_value()) {
        return std::unexpected(gpu_id_res.error());
    }
    const GpuResourceId id = gpu_id_res.value();
    const auto gpu_info = impl_->gpu_memory.query_resource(id);
    if (!gpu_info.has_value()) {
        (void)impl_->gpu_memory.retire_resource(id, {});
        return std::unexpected(gpu_info.error());
    }

    Impl::ResourceEntry entry{};
    entry.id = id;
    entry.coherency_class = desc.coherency_class;
    entry.backing_id = desc.backing_id;
    entry.size_bytes = desc.size.value();
    entry.native_gpu_res = gpu_info->resource;
    entry.current_gpu_state = static_cast<D3D12_RESOURCE_STATES>(gpu_info->initial_state);
    entry.direct_gpu_mapped_ptr = gpu_info->mapped_cpu_ptr;

    try {
        switch (desc.coherency_class) {
            case GpuResourceCoherencyClass::ImmutableGpu:
            case GpuResourceCoherencyClass::ExplicitStagedUploadReadback: {
                entry.cpu_mirror.resize(static_cast<std::size_t>(desc.size.value()), std::byte{0});
                entry.initial_full_sync_needed = false;
                break;
            }
            case GpuResourceCoherencyClass::PrivateWriteWatchCoherent: {
                const auto aligned = core::align_up(desc.size.value(), kPageSize);
                if (!aligned.has_value()) {
                    (void)impl_->gpu_memory.retire_resource(id, {});
                    return std::unexpected(aligned.error());
                }
                void* mem = VirtualAlloc(
                    nullptr,
                    static_cast<SIZE_T>(aligned.value()),
                    MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH,
                    PAGE_READWRITE);
                if (mem == nullptr) {
                    const DWORD err = GetLastError();
                    (void)impl_->gpu_memory.retire_resource(id, {});
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::PlatformWin32,
                        "VirtualAlloc(MEM_WRITE_WATCH) failed",
                        static_cast<std::uint32_t>(err)));
                }
                (void)ResetWriteWatch(mem, static_cast<SIZE_T>(aligned.value()));
                entry.write_watch_alloc = mem;
                entry.write_watch_alloc_size = aligned.value();
                entry.initial_full_sync_needed = true;
                break;
            }
            case GpuResourceCoherencyClass::SmallBufferShadowDiff: {
                entry.shadow_buffer.resize(
                    static_cast<std::size_t>(desc.size.value()), std::byte{0});
                if (desc.external_cpu_view != nullptr) {
                    entry.alias_views.push_back(TrapView{
                        .base = reinterpret_cast<std::uintptr_t>(desc.external_cpu_view),
                        .size = desc.size.value(),
                    });
                } else {
                    entry.cpu_mirror.resize(
                        static_cast<std::size_t>(desc.size.value()), std::byte{0});
                }
                entry.initial_full_sync_needed = true;
                break;
            }
            case GpuResourceCoherencyClass::ScopedEpochPageTrap: {
                auto trap = std::make_unique<PageTrapEntry>();
                trap->total_size = desc.size.value();
                trap->tile_size = (std::min)(desc.page_trap_tile_size, desc.size.value());
                trap->tile_count = static_cast<std::size_t>(
                    (desc.size.value() + trap->tile_size - 1ULL) / trap->tile_size);
                trap->tile_dirty =
                    std::make_unique<std::atomic<std::uint8_t>[]>(trap->tile_count);
                for (std::size_t i = 0; i < trap->tile_count; ++i) {
                    trap->tile_dirty[i].store(0, std::memory_order_relaxed);
                }
                trap->views.push_back(TrapView{
                    .base = reinterpret_cast<std::uintptr_t>(desc.external_cpu_view),
                    .size = desc.size.value(),
                });
                if (const auto reg = register_trap_entry_global(trap.get()); !reg.has_value()) {
                    (void)impl_->gpu_memory.retire_resource(id, {});
                    return std::unexpected(reg.error());
                }
                entry.page_trap = std::move(trap);
                entry.initial_full_sync_needed = true;
                break;
            }
            case GpuResourceCoherencyClass::DirectGpuUploadHeap: {
                entry.initial_full_sync_needed = false;
                break;
            }
            case GpuResourceCoherencyClass::UnsynchronizedConcurrentCpuGpuAliased:
                break;
        }
    } catch (const std::bad_alloc&) {
        impl_->cleanup_entry_cpu_backing(entry);
        (void)impl_->gpu_memory.retire_resource(id, {});
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate coherent CPU backing"));
    }

    Impl::Shard& shard = impl_->shard_for(id);
    {
        std::unique_lock lock{shard.mutex};
        try {
            shard.entries.emplace(id.value(), std::move(entry));
        } catch (const std::bad_alloc&) {
            lock.unlock();
            impl_->cleanup_entry_cpu_backing(entry);
            (void)impl_->gpu_memory.retire_resource(id, {});
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to insert coherent resource entry"));
        }
    }

    return id;
}

core::Status GpuCoherencyManager::register_cpu_alias_view(
    GpuResourceId id,
    void* view_ptr,
    core::ByteSize view_size) noexcept {
    if (!impl_ || !id.is_valid() || view_ptr == nullptr || view_size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid alias view registration arguments"));
    }

    Impl::Shard& shard = impl_->shard_for(id);
    std::unique_lock lock{shard.mutex};
    const auto it = shard.entries.find(id.value());
    if (it == shard.entries.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "coherent resource not found"));
    }
    Impl::ResourceEntry& e = it->second;
    if (view_size.value() < e.size_bytes) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "alias view smaller than coherent resource"));
    }

    const auto base_u = reinterpret_cast<std::uintptr_t>(view_ptr);
    if (e.coherency_class == GpuResourceCoherencyClass::SmallBufferShadowDiff) {
        try {
            e.alias_views.push_back(TrapView{base_u, e.size_bytes});
        } catch (const std::bad_alloc&) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to record alias view"));
        }
        return core::Status{};
    }

    if (e.coherency_class == GpuResourceCoherencyClass::ScopedEpochPageTrap && e.page_trap) {
        if (!core::is_aligned(static_cast<std::uint64_t>(base_u), kPageSize)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "ScopedEpochPageTrap alias view must be 4 KiB page-aligned"));
        }
        PageTrapEntry& trap = *e.page_trap;
        AcquireSRWLockExclusive(&g_trap_registry_lock);
        AcquireSRWLockExclusive(&trap.protect_lock);
        try {
            trap.views.push_back(TrapView{base_u, e.size_bytes});
            if (trap.armed.load(std::memory_order_acquire)) {
                // Match current clean/dirty protection state on the newly registered alias view.
                for (std::size_t ti = 0; ti < trap.tile_count; ++ti) {
                    const std::uint64_t off = static_cast<std::uint64_t>(ti) * trap.tile_size;
                    const std::uint64_t len = (std::min)(trap.tile_size, e.size_bytes - off);
                    const DWORD prot =
                        (trap.tile_dirty[ti].load(std::memory_order_acquire) != 0)
                            ? PAGE_READWRITE
                            : PAGE_READONLY;
                    DWORD old_prot = 0;
                    (void)VirtualProtect(
                        reinterpret_cast<void*>(base_u + off),
                        static_cast<SIZE_T>(len),
                        prot,
                        &old_prot);
                    trap.virtual_protect_calls.fetch_add(1, std::memory_order_relaxed);
                }
            }
        } catch (const std::bad_alloc&) {
            ReleaseSRWLockExclusive(&trap.protect_lock);
            ReleaseSRWLockExclusive(&g_trap_registry_lock);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to register page-trap alias view"));
        }
        ReleaseSRWLockExclusive(&trap.protect_lock);
        ReleaseSRWLockExclusive(&g_trap_registry_lock);
        return core::Status{};
    }

    return std::unexpected(core::Error::make(
        core::ErrorCategory::UnsupportedFeature,
        "register_cpu_alias_view is supported only for SmallBufferShadowDiff and ScopedEpochPageTrap"));
}

core::Result<std::byte*> GpuCoherencyManager::cpu_writable_ptr(GpuResourceId id) const noexcept {
    if (!impl_ || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuResourceId"));
    }
    const Impl::Shard& shard = impl_->shard_for(id);
    std::unique_lock lock{shard.mutex};
    const auto it = shard.entries.find(id.value());
    if (it == shard.entries.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "coherent resource not found"));
    }
    auto& e = const_cast<Impl::ResourceEntry&>(it->second);
    if (e.coherency_class == GpuResourceCoherencyClass::ImmutableGpu && e.immutable_sealed) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied, "ImmutableGpu resource is sealed read-only"));
    }
    return Impl::primary_cpu_ptr_unlocked(e);
}

core::Status GpuCoherencyManager::write_cpu_range(
    GpuResourceId id,
    std::uint64_t offset,
    std::span<const std::byte> data) noexcept {
    if (!impl_ || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuResourceId"));
    }

    Impl::Shard& shard = impl_->shard_for(id);
    std::unique_lock lock{shard.mutex};
    const auto it = shard.entries.find(id.value());
    if (it == shard.entries.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "coherent resource not found"));
    }
    Impl::ResourceEntry& e = it->second;

    if (e.coherency_class == GpuResourceCoherencyClass::ImmutableGpu && e.immutable_sealed) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "ImmutableGpu resource cannot be mutated after initial GPU seal"));
    }

    if (const auto vr = core::validate_subrange(e.size_bytes, offset, data.size()); !vr.has_value()) {
        return std::unexpected(vr.error());
    }
    if (data.empty()) {
        return core::Status{};
    }

    std::byte* const dst = Impl::primary_cpu_ptr_unlocked(e);
    if (dst == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "coherent resource has no writable CPU backing"));
    }

    // Serialized under Level 0.4 shard lock so concurrent writes during prepare_gpu_access
    // shadow-diff scan or upload snapshotting are strictly ordered (ADR-024).
    std::memcpy(dst + offset, data.data(), data.size());
    ++e.cpu_version;

    if (e.coherency_class == GpuResourceCoherencyClass::ExplicitStagedUploadReadback ||
        e.coherency_class == GpuResourceCoherencyClass::ImmutableGpu) {
        try {
            e.dirty_ranges.push_back(DirtySpan{offset, data.size()});
        } catch (const std::bad_alloc&) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to record dirty range"));
        }
    }
    return core::Status{};
}

core::Status GpuCoherencyManager::arm_page_trap_epoch(GpuResourceId id) noexcept {
    if (!impl_ || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuResourceId"));
    }
    Impl::Shard& shard = impl_->shard_for(id);
    std::unique_lock lock{shard.mutex};
    const auto it = shard.entries.find(id.value());
    if (it == shard.entries.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "coherent resource not found"));
    }
    Impl::ResourceEntry& e = it->second;
    if (e.coherency_class != GpuResourceCoherencyClass::ScopedEpochPageTrap || !e.page_trap) {
        return core::Status{};
    }

    PageTrapEntry& trap = *e.page_trap;
    AcquireSRWLockExclusive(&trap.protect_lock);
    for (const TrapView& v : trap.views) {
        DWORD old_prot = 0;
        if (!VirtualProtect(
                reinterpret_cast<void*>(v.base),
                static_cast<SIZE_T>(v.size),
                PAGE_READONLY,
                &old_prot)) {
            const DWORD err = GetLastError();
            ReleaseSRWLockExclusive(&trap.protect_lock);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "VirtualProtect(PAGE_READONLY) failed while arming page-trap epoch",
                static_cast<std::uint32_t>(err)));
        }
        trap.virtual_protect_calls.fetch_add(1, std::memory_order_relaxed);
    }
    for (std::size_t ti = 0; ti < trap.tile_count; ++ti) {
        trap.tile_dirty[ti].store(0, std::memory_order_relaxed);
    }
    trap.armed.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&trap.protect_lock);
    return core::Status{};
}

core::Result<CoherencyPrepareResult> GpuCoherencyManager::prepare_gpu_access(
    GpuResourceId id,
    ICommandRecorder& recorder,
    GpuQueueType target_queue,
    memory::FenceDependency completion_fence,
    GpuResourceState target_state,
    bool rearm_page_trap_after_sync) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuCoherencyManager is not initialized"));
    }
    return impl_->prepare_impl(
        id,
        CommandSink{.recorder = &recorder, .raw_list = nullptr},
        target_queue,
        completion_fence,
        target_state,
        rearm_page_trap_after_sync);
}

core::Result<CoherencyPrepareResult> GpuCoherencyManager::prepare_gpu_access_direct(
    GpuResourceId id,
    ID3D12GraphicsCommandList* cmd_list,
    GpuQueueType target_queue,
    memory::FenceDependency completion_fence,
    GpuResourceState target_state,
    bool rearm_page_trap_after_sync) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuCoherencyManager is not initialized"));
    }
    return impl_->prepare_impl(
        id,
        CommandSink{.recorder = nullptr, .raw_list = cmd_list},
        target_queue,
        completion_fence,
        target_state,
        rearm_page_trap_after_sync);
}

core::Status GpuCoherencyManager::record_gpu_write(
    GpuResourceId id,
    GpuQueueType writer_queue,
    memory::FenceDependency write_fence,
    GpuResourceState state_after_write) noexcept {
    if (!impl_ || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuResourceId"));
    }
    Impl::Shard& shard = impl_->shard_for(id);
    std::unique_lock lock{shard.mutex};
    const auto it = shard.entries.find(id.value());
    if (it == shard.entries.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "coherent resource not found"));
    }
    Impl::ResourceEntry& e = it->second;
    if (e.coherency_class == GpuResourceCoherencyClass::ImmutableGpu) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied, "ImmutableGpu resource is read-only"));
    }
    e.gpu_version = (std::max)(e.gpu_version, e.cpu_version) + 1ULL;
    e.gpu_dirty = true;
    e.last_gpu_write_fence = write_fence;
    e.current_gpu_state = sanitize_state_for_queue(state_after_write, writer_queue);
    const std::size_t q_idx = static_cast<std::size_t>(writer_queue);
    if (q_idx < 3) {
        e.queue_visible_version[q_idx] = e.gpu_version;
    }
    return core::Status{};
}

core::Status GpuCoherencyManager::schedule_cpu_readback(
    GpuResourceId id,
    std::uint64_t offset,
    std::uint64_t size,
    ICommandRecorder& recorder,
    GpuQueueType queue,
    memory::FenceDependency readback_fence) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuCoherencyManager is not initialized"));
    }
    return impl_->schedule_readback_impl(
        id,
        offset,
        size,
        CommandSink{.recorder = &recorder, .raw_list = nullptr},
        queue,
        readback_fence);
}

core::Status GpuCoherencyManager::schedule_cpu_readback_direct(
    GpuResourceId id,
    std::uint64_t offset,
    std::uint64_t size,
    ID3D12GraphicsCommandList* cmd_list,
    GpuQueueType queue,
    memory::FenceDependency readback_fence) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuCoherencyManager is not initialized"));
    }
    return impl_->schedule_readback_impl(
        id,
        offset,
        size,
        CommandSink{.recorder = nullptr, .raw_list = cmd_list},
        queue,
        readback_fence);
}

core::Status GpuCoherencyManager::read_cpu_range(
    GpuResourceId id,
    std::uint64_t offset,
    std::span<std::byte> out_dst) noexcept {
    if (!impl_ || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuResourceId"));
    }
    Impl::Shard& shard = impl_->shard_for(id);
    std::unique_lock lock{shard.mutex};
    const auto it = shard.entries.find(id.value());
    if (it == shard.entries.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "coherent resource not found"));
    }
    Impl::ResourceEntry& e = it->second;

    if (e.coherency_class == GpuResourceCoherencyClass::DirectGpuUploadHeap) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied,
            "DirectGpuUploadHeap is write-mostly WC memory; direct CPU readback is disallowed"));
    }

    if (const auto vr = core::validate_subrange(e.size_bytes, offset, out_dst.size());
        !vr.has_value()) {
        return std::unexpected(vr.error());
    }

    // Harvest any completed readbacks first.
    impl_->poll_pending_transfers_unlocked(e);

    // Gate CPU reads strictly on completed GPU->CPU readback fence when GPU-dirty!
    if (e.gpu_dirty || !e.pending_readbacks.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "GPU writes have not completed explicit readback fence for CPU visibility"));
    }

    const std::byte* const src = Impl::primary_cpu_ptr_unlocked(e);
    if (src == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "coherent resource has no readable CPU backing"));
    }
    if (!out_dst.empty()) {
        std::memcpy(out_dst.data(), src + offset, out_dst.size());
    }
    return core::Status{};
}

core::Status GpuCoherencyManager::retire_coherent_resource(
    GpuResourceId id,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuResourceId"));
    }

    Impl::ResourceEntry extracted{};
    {
        Impl::Shard& shard = impl_->shard_for(id);
        std::unique_lock lock{shard.mutex};
        const auto it = shard.entries.find(id.value());
        if (it == shard.entries.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "coherent resource not found"));
        }
        extracted = std::move(it->second);
        shard.entries.erase(it);
    }

    impl_->cleanup_entry_cpu_backing(extracted);
    return impl_->gpu_memory.retire_resource(extracted.id, deps);
}

core::Result<CoherentResourceStats> GpuCoherencyManager::query_stats(
    GpuResourceId id) const noexcept {
    if (!impl_ || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuResourceId"));
    }
    const Impl::Shard& shard = impl_->shard_for(id);
    std::unique_lock lock{shard.mutex};
    const auto it = shard.entries.find(id.value());
    if (it == shard.entries.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "coherent resource not found"));
    }
    const Impl::ResourceEntry& e = it->second;
    return CoherentResourceStats{
        .resource_id = e.id,
        .coherency_class = e.coherency_class,
        .size_bytes = e.size_bytes,
        .cpu_version = e.cpu_version,
        .gpu_version = e.gpu_version,
        .queue_visible_version = e.queue_visible_version,
        .pending_upload_count = e.pending_uploads.size(),
        .pending_readback_count = e.pending_readbacks.size(),
        .dirty_range_count = e.dirty_ranges.size(),
        .virtual_protect_calls =
            e.page_trap ? e.page_trap->virtual_protect_calls.load(std::memory_order_acquire) : 0ULL,
        .page_trap_faults =
            e.page_trap ? e.page_trap->page_trap_faults.load(std::memory_order_acquire) : 0ULL,
        .upload_bytes_copied = e.upload_bytes_copied,
        .readback_bytes_copied = e.readback_bytes_copied,
        .shadow_diff_scans = e.shadow_diff_scans,
        .avx2_diff_used = e.avx2_diff_used,
        .gpu_dirty = e.gpu_dirty,
        .immutable_sealed = e.immutable_sealed,
    };
}

core::Result<GpuResourceInfo> GpuCoherencyManager::query_gpu_resource(
    GpuResourceId id) const noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuCoherencyManager is not initialized"));
    }
    return impl_->gpu_memory.query_resource(id);
}

memory::LockContentionSnapshot GpuCoherencyManager::contention_stats() const noexcept {
    memory::LockContentionSnapshot total{};
    if (!impl_) {
        return total;
    }
    for (const Impl::Shard& shard : impl_->shards) {
        total += shard.mutex.snapshot();
    }
    return total;
}

CoherencyFrameDeltas GpuCoherencyManager::total_counters() const noexcept {
    CoherencyFrameDeltas totals{};
    if (!impl_) {
        return totals;
    }
    std::uint64_t active_vp = 0;
    std::uint64_t active_faults = 0;
    for (const Impl::Shard& shard : impl_->shards) {
        std::unique_lock lock{shard.mutex};
        for (const auto& [k, entry] : shard.entries) {
            (void)k;
            if (entry.page_trap) {
                active_vp +=
                    entry.page_trap->virtual_protect_calls.load(std::memory_order_acquire);
                active_faults +=
                    entry.page_trap->page_trap_faults.load(std::memory_order_acquire);
            }
        }
    }
    totals.virtual_protect_calls =
        impl_->retired_virtual_protect_calls.load(std::memory_order_acquire) + active_vp;
    totals.page_trap_faults =
        impl_->retired_page_trap_faults.load(std::memory_order_acquire) + active_faults;
    totals.shadow_diff_scan_ns = impl_->total_shadow_diff_scan_ns.load(std::memory_order_acquire);
    totals.shadow_diff_scans = impl_->total_shadow_diff_scans.load(std::memory_order_acquire);
    totals.uploaded_bytes = impl_->total_uploaded_bytes.load(std::memory_order_acquire);
    totals.readback_bytes = impl_->total_readback_bytes.load(std::memory_order_acquire);
    return totals;
}

CoherencyFrameDeltas GpuCoherencyManager::consume_frame_deltas() noexcept {
    CoherencyFrameDeltas delta{};
    if (!impl_) {
        return delta;
    }
    const CoherencyFrameDeltas cur = total_counters();
    std::unique_lock lock{impl_->delta_mutex};
    const auto sub_sat = [](std::uint64_t a, std::uint64_t b) noexcept {
        return (a >= b) ? (a - b) : 0ULL;
    };
    delta.virtual_protect_calls =
        sub_sat(cur.virtual_protect_calls, impl_->last_consumed_totals.virtual_protect_calls);
    delta.page_trap_faults =
        sub_sat(cur.page_trap_faults, impl_->last_consumed_totals.page_trap_faults);
    delta.shadow_diff_scan_ns =
        sub_sat(cur.shadow_diff_scan_ns, impl_->last_consumed_totals.shadow_diff_scan_ns);
    delta.shadow_diff_scans =
        sub_sat(cur.shadow_diff_scans, impl_->last_consumed_totals.shadow_diff_scans);
    delta.uploaded_bytes = sub_sat(cur.uploaded_bytes, impl_->last_consumed_totals.uploaded_bytes);
    delta.readback_bytes = sub_sat(cur.readback_bytes, impl_->last_consumed_totals.readback_bytes);
    impl_->last_consumed_totals = cur;
    return delta;
}

void GpuCoherencyManager::shutdown() noexcept {
    if (impl_) {
        impl_->shutdown_internal();
    }
}

}  // namespace pz::graphics
