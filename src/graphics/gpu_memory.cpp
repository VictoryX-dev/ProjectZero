// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/gpu_memory.hpp"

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
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;

constexpr std::uint64_t kPlacedAlignment = 65536ULL;  // 64 KiB D3D12 placement alignment
constexpr auto kD3d12HeapTypeGpuUpload = static_cast<D3D12_HEAP_TYPE>(5);

void set_d3d12_debug_name(ID3D12Object* obj, std::string_view name) noexcept {
    if (obj == nullptr || name.empty()) {
        return;
    }
    try {
        const int needed = MultiByteToWideChar(
            CP_UTF8, 0, name.data(), static_cast<int>(name.size()), nullptr, 0);
        if (needed <= 0) {
            return;
        }
        std::wstring wide(static_cast<std::size_t>(needed), L'\0');
        (void)MultiByteToWideChar(
            CP_UTF8, 0, name.data(), static_cast<int>(name.size()), wide.data(), needed);
        (void)obj->SetName(wide.c_str());
    } catch (...) {
    }
}

[[nodiscard]] bool all_dependencies_completed(
    const memory::ITimelineProvider& timelines,
    const std::vector<memory::FenceDependency>& deps) noexcept {
    for (const auto& dep : deps) {
        if (!dep.domain.is_valid() || dep.required_epoch == 0) {
            continue;
        }
        const auto cur = timelines.completed_epoch(dep.domain);
        if (!cur.has_value() || cur.value() < dep.required_epoch) {
            return false;
        }
    }
    return true;
}

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct GpuMemoryManager::Impl {
    struct FreeRange {
        std::uint64_t offset{0};
        std::uint64_t size{0};
    };

    struct PlacedHeap {
        GpuHeapId id{};
        ComPtr<ID3D12Heap> heap{};
        std::uint64_t capacity{0};
        std::vector<FreeRange> free_ranges{};
        bool allows_textures{false};
        bool resident{true};
        bool is_tile_pool{false};
    };

    // Shared across aliased placed resources so the 64 KiB suballocator block is only
    // returned to the free list after ALL aliased resources sharing that range are reclaimed.
    struct PlacedBlockToken {
        GpuHeapId heap_id{};
        std::uint64_t offset{0};
        std::uint64_t size{0};
    };

    struct ResourceRecord {
        GpuResourceId id{};
        ComPtr<ID3D12Resource> resource{};
        GpuHeapDomain domain{GpuHeapDomain::DefaultDeviceLocal};
        std::shared_ptr<PlacedBlockToken> placed_block{};
        std::uint64_t size_bytes{0};
        std::uint64_t aligned_size_bytes{0};
        std::uint64_t gpu_va{0};
        std::byte* mapped_cpu_ptr{nullptr};
        bool is_placed{false};
        bool is_texture{false};
        bool is_aliased{false};
        bool charged_host_gpu{false};
        bool charged_staging{false};
        bool committed_stats_accounted{false};
        GpuResourceState initial_state{GpuResourceState::Common};
        std::uint32_t width{0};
        std::uint32_t height{0};
        std::uint32_t dxgi_format{0};
        std::uint16_t mip_levels{1};
        std::uint16_t array_size{1};
    };

    struct PendingUploadSpan {
        std::uint64_t token{0};
        std::uint64_t start_offset{0};
        std::uint64_t consumed_bytes{0};
        bool sealed{false};
        std::vector<memory::FenceDependency> deps{};
    };

    D3d12DeviceContext& device;
    memory::MemoryBudgetTracker& budget;
    memory::RetirementManager& retirement;
    memory::ITimelineProvider& timelines;
    GpuMemoryConfig config{};

    // Level 0.72 lock (ADR-023): never drop ComPtr<ID3D12Resource> or invoke
    // RetirementManager::retire() while holding this mutex.
    mutable memory::ContentionMutex mutex{};

    // Persistent DEFAULT heaps for 64 KiB placed suballocation.
    std::vector<PlacedHeap> placed_heaps{};
    std::uint64_t persistent_heap_reserved_bytes{0};
    std::uint64_t placed_in_use_bytes{0};
    std::uint64_t peak_placed_in_use_bytes{0};

    // Committed resource accounting.
    std::uint64_t committed_resource_bytes{0};
    std::uint64_t peak_committed_resource_bytes{0};
    std::uint64_t readback_bytes{0};

    // Persistent submission-fenced UPLOAD ring buffer.
    ComPtr<ID3D12Resource> upload_ring_resource{};
    std::byte* upload_ring_mapped_ptr{nullptr};
    std::uint64_t upload_ring_gpu_va{0};
    std::uint64_t upload_ring_capacity{0};
    std::uint64_t upload_ring_head{0};
    std::uint64_t upload_ring_tail{0};
    std::uint64_t upload_ring_in_flight{0};
    std::uint64_t next_upload_token{1};
    std::deque<PendingUploadSpan> pending_upload_spans{};
    bool upload_ring_charged{false};

    std::unordered_map<std::uint64_t, ResourceRecord> resources{};
    std::atomic<std::uint64_t> next_heap_id{1};
    std::atomic<std::uint64_t> next_resource_id{1};
    std::atomic<std::uint64_t> next_retire_key{1};
    std::shared_ptr<std::atomic<bool>> alive_flag{std::make_shared<std::atomic<bool>>(true)};

    Impl(
        D3d12DeviceContext& dev,
        memory::MemoryBudgetTracker& bud,
        memory::RetirementManager& ret,
        memory::ITimelineProvider& tl,
        const GpuMemoryConfig& cfg) noexcept
        : device(dev), budget(bud), retirement(ret), timelines(tl), config(cfg) {}

    ~Impl() noexcept {
        shutdown_internal();
    }

    void reclaim_completed_uploads_unlocked() noexcept {
        while (!pending_upload_spans.empty()) {
            const auto& front = pending_upload_spans.front();
            if (!front.sealed || !all_dependencies_completed(timelines, front.deps)) {
                break;
            }
            const std::uint64_t end_off =
                (front.start_offset + front.consumed_bytes) % upload_ring_capacity;
            upload_ring_tail = end_off;
            if (upload_ring_in_flight >= front.consumed_bytes) {
                upload_ring_in_flight -= front.consumed_bytes;
            } else {
                upload_ring_in_flight = 0;
            }
            pending_upload_spans.pop_front();
        }
        if (pending_upload_spans.empty()) {
            upload_ring_head = 0;
            upload_ring_tail = 0;
            upload_ring_in_flight = 0;
        }
    }

    void return_placed_block_unlocked(const PlacedBlockToken& blk) noexcept {
        for (PlacedHeap& h : placed_heaps) {
            if (h.id != blk.heap_id) {
                continue;
            }
            try {
                auto it = std::lower_bound(
                    h.free_ranges.begin(),
                    h.free_ranges.end(),
                    blk.offset,
                    [](const FreeRange& r, std::uint64_t off) noexcept {
                        return r.offset < off;
                    });
                it = h.free_ranges.insert(it, FreeRange{blk.offset, blk.size});

                // Coalesce with next range.
                if (auto next = std::next(it); next != h.free_ranges.end()) {
                    if (it->offset + it->size == next->offset) {
                        it->size += next->size;
                        h.free_ranges.erase(next);
                    }
                }
                // Coalesce with previous range.
                if (it != h.free_ranges.begin()) {
                    auto prev = std::prev(it);
                    if (prev->offset + prev->size == it->offset) {
                        prev->size += it->size;
                        h.free_ranges.erase(it);
                    }
                }
            } catch (...) {
            }
            if (placed_in_use_bytes >= blk.size) {
                placed_in_use_bytes -= blk.size;
            } else {
                placed_in_use_bytes = 0;
            }
            return;
        }
    }

    core::Result<std::pair<ID3D12Heap*, std::shared_ptr<PlacedBlockToken>>>
    allocate_placed_block_unlocked(std::uint64_t aligned_size, bool needs_texture_heap) noexcept {
        // First-fit search across existing resident persistent DEFAULT heaps.
        for (PlacedHeap& h : placed_heaps) {
            if (!h.resident) {
                continue;
            }
            if (needs_texture_heap && !h.allows_textures) {
                continue;
            }
            for (auto it = h.free_ranges.begin(); it != h.free_ranges.end(); ++it) {
                if (it->size >= aligned_size) {
                    const std::uint64_t alloc_off = it->offset;
                    if (it->size == aligned_size) {
                        h.free_ranges.erase(it);
                    } else {
                        it->offset += aligned_size;
                        it->size -= aligned_size;
                    }
                    try {
                        auto token = std::make_shared<PlacedBlockToken>(
                            PlacedBlockToken{h.id, alloc_off, aligned_size});
                        placed_in_use_bytes += aligned_size;
                        peak_placed_in_use_bytes =
                            (std::max)(peak_placed_in_use_bytes, placed_in_use_bytes);
                        return std::make_pair(h.heap.Get(), std::move(token));
                    } catch (const std::bad_alloc&) {
                        return_placed_block_unlocked(PlacedBlockToken{h.id, alloc_off, aligned_size});
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::OutOfMemory, "failed to allocate PlacedBlockToken"));
                    }
                }
            }
        }

        if (config.max_placed_heaps > 0u && placed_heaps.size() >= config.max_placed_heaps) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "GpuMemoryConfig::max_placed_heaps limit reached"));
        }

        // Grow by allocating a new persistent DEFAULT ID3D12Heap.
        const std::uint64_t heap_size = (std::max)(config.default_placed_heap_size_bytes, aligned_size);
        const auto aligned_heap_size = core::align_up(heap_size, kPlacedAlignment);
        if (!aligned_heap_size.has_value()) {
            return std::unexpected(aligned_heap_size.error());
        }

        const auto charge = budget.try_charge_physical_backing(
            core::ByteSize{aligned_heap_size.value()},
            /*charge_title_budget=*/false,
            /*is_host_gpu=*/true);
        if (!charge.has_value()) {
            return std::unexpected(charge.error());
        }

        const bool tier2 = (device.capabilities().resource_heap_tier >= 2u);
        D3D12_HEAP_DESC hd{};
        hd.SizeInBytes = aligned_heap_size.value();
        hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        hd.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        hd.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        hd.Properties.CreationNodeMask = 1;
        hd.Properties.VisibleNodeMask = 1;
        hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        hd.Flags = tier2 ? D3D12_HEAP_FLAG_NONE : D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;

        ComPtr<ID3D12Heap> new_heap{};
        const HRESULT hr = device.native_device()->CreateHeap(&hd, IID_PPV_ARGS(&new_heap));
        if (FAILED(hr)) {
            budget.release_physical_backing(
                core::ByteSize{aligned_heap_size.value()}, false, true);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "ID3D12Device::CreateHeap(DEFAULT) failed",
                static_cast<std::uint32_t>(hr)));
        }

        const GpuHeapId new_id{next_heap_id.fetch_add(1, std::memory_order_relaxed)};
        set_d3d12_debug_name(new_heap.Get(), "PZ_DefaultPlacedHeap");

        try {
            PlacedHeap ph{};
            ph.id = new_id;
            ph.heap = new_heap;
            ph.capacity = aligned_heap_size.value();
            ph.allows_textures = tier2;
            if (aligned_heap_size.value() > aligned_size) {
                ph.free_ranges.push_back(
                    FreeRange{aligned_size, aligned_heap_size.value() - aligned_size});
            }
            auto token = std::make_shared<PlacedBlockToken>(
                PlacedBlockToken{new_id, 0ULL, aligned_size});
            placed_heaps.push_back(std::move(ph));
            persistent_heap_reserved_bytes += aligned_heap_size.value();
            placed_in_use_bytes += aligned_size;
            peak_placed_in_use_bytes = (std::max)(peak_placed_in_use_bytes, placed_in_use_bytes);
            return std::make_pair(new_heap.Get(), std::move(token));
        } catch (const std::bad_alloc&) {
            new_heap.Reset();
            budget.release_physical_backing(
                core::ByteSize{aligned_heap_size.value()}, false, true);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to record new PlacedHeap"));
        }
    }

    void release_resource_record_outside_lock(ResourceRecord&& rec) noexcept {
        // Unmap persistently mapped resources before releasing COM pointer.
        if (rec.resource && rec.mapped_cpu_ptr != nullptr) {
            if (rec.domain == GpuHeapDomain::Readback) {
                const D3D12_RANGE empty_write{0, 0};
                rec.resource->Unmap(0, &empty_write);
            } else {
                rec.resource->Unmap(0, nullptr);
            }
            rec.mapped_cpu_ptr = nullptr;
        }
        rec.resource.Reset();

        // Check PlacedBlockToken alias ref-count AND drop it strictly under mutex so
        // concurrent retirement of two aliased resources cannot TOCTOU-leak the 64 KiB block.
        std::shared_ptr<PlacedBlockToken> blk = std::move(rec.placed_block);
        {
            std::unique_lock lock{mutex};
            if (rec.is_placed && blk) {
                if (blk.use_count() == 1) {
                    return_placed_block_unlocked(*blk);
                }
                blk.reset();
            }
            if (rec.committed_stats_accounted) {
                if (committed_resource_bytes >= rec.aligned_size_bytes) {
                    committed_resource_bytes -= rec.aligned_size_bytes;
                } else {
                    committed_resource_bytes = 0;
                }
                if (rec.domain == GpuHeapDomain::Readback) {
                    if (readback_bytes >= rec.aligned_size_bytes) {
                        readback_bytes -= rec.aligned_size_bytes;
                    } else {
                        readback_bytes = 0;
                    }
                }
            }
        }

        if (rec.charged_host_gpu) {
            budget.release_physical_backing(
                core::ByteSize{rec.aligned_size_bytes}, false, true);
        }
        if (rec.charged_staging) {
            budget.release_staging(core::ByteSize{rec.aligned_size_bytes});
        }
    }

    void shutdown_internal() noexcept {
        alive_flag->store(false, std::memory_order_release);

        // Drain any remaining retired resources whose fences have completed.
        (void)retirement.poll();

        std::vector<ResourceRecord> leftover_resources{};
        std::vector<ComPtr<ID3D12Heap>> leftover_heaps{};
        ComPtr<ID3D12Resource> ring_res{};
        bool had_ring_charge = false;
        std::uint64_t ring_cap = 0;
        std::uint64_t reserved_heaps_bytes = 0;

        {
            std::unique_lock lock{mutex};
            leftover_resources.reserve(resources.size());
            for (auto& [k, rec] : resources) {
                (void)k;
                leftover_resources.push_back(std::move(rec));
            }
            resources.clear();

            leftover_heaps.reserve(placed_heaps.size());
            for (auto& h : placed_heaps) {
                leftover_heaps.push_back(std::move(h.heap));
            }
            placed_heaps.clear();
            reserved_heaps_bytes = persistent_heap_reserved_bytes;
            persistent_heap_reserved_bytes = 0;
            placed_in_use_bytes = 0;

            if (upload_ring_resource && upload_ring_mapped_ptr != nullptr) {
                upload_ring_resource->Unmap(0, nullptr);
                upload_ring_mapped_ptr = nullptr;
            }
            ring_res = std::move(upload_ring_resource);
            had_ring_charge = upload_ring_charged;
            ring_cap = upload_ring_capacity;
            upload_ring_charged = false;
            pending_upload_spans.clear();
            upload_ring_head = 0;
            upload_ring_tail = 0;
            upload_ring_in_flight = 0;
        }

        // Release all child resources BEFORE releasing their backing ID3D12Heaps.
        for (auto& rec : leftover_resources) {
            release_resource_record_outside_lock(std::move(rec));
        }
        leftover_resources.clear();
        ring_res.Reset();
        leftover_heaps.clear();

        if (had_ring_charge && ring_cap > 0) {
            budget.release_staging(core::ByteSize{ring_cap});
        }
        if (reserved_heaps_bytes > 0) {
            budget.release_physical_backing(core::ByteSize{reserved_heaps_bytes}, false, true);
        }
    }
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void GpuMemoryManager::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

GpuMemoryManager::GpuMemoryManager(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

GpuMemoryManager::~GpuMemoryManager() noexcept = default;

core::Result<std::unique_ptr<GpuMemoryManager>> GpuMemoryManager::create(
    D3d12DeviceContext& device,
    memory::MemoryBudgetTracker& budget,
    memory::RetirementManager& retirement,
    memory::ITimelineProvider& timelines,
    const GpuMemoryConfig& config) noexcept {
    if (device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "D3d12DeviceContext has null native device"));
    }
    if (config.upload_ring_capacity_bytes < kPlacedAlignment ||
        config.default_placed_heap_size_bytes < kPlacedAlignment) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "GPU heap and upload ring capacities must be >= 64 KiB"));
    }

    const auto aligned_ring = core::align_up(config.upload_ring_capacity_bytes, kPlacedAlignment);
    if (!aligned_ring.has_value()) {
        return std::unexpected(aligned_ring.error());
    }

    std::unique_ptr<Impl, ImplDeleter> impl(
        new (std::nothrow) Impl(device, budget, retirement, timelines, config));
    if (!impl) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate GpuMemoryManager::Impl"));
    }

    // Charge staging budget for persistent UPLOAD ring.
    const auto stg = budget.try_charge_staging(core::ByteSize{aligned_ring.value()});
    if (!stg.has_value()) {
        return std::unexpected(stg.error());
    }
    impl->upload_ring_charged = true;
    impl->upload_ring_capacity = aligned_ring.value();

    D3D12_HEAP_PROPERTIES upload_hp{};
    upload_hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    upload_hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    upload_hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    upload_hp.CreationNodeMask = 1;
    upload_hp.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC ring_desc{};
    ring_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    ring_desc.Alignment = 0;
    ring_desc.Width = aligned_ring.value();
    ring_desc.Height = 1;
    ring_desc.DepthOrArraySize = 1;
    ring_desc.MipLevels = 1;
    ring_desc.Format = DXGI_FORMAT_UNKNOWN;
    ring_desc.SampleDesc = {1, 0};
    ring_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ring_desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    const HRESULT hr = device.native_device()->CreateCommittedResource(
        &upload_hp,
        D3D12_HEAP_FLAG_NONE,
        &ring_desc,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr,
        IID_PPV_ARGS(&impl->upload_ring_resource));
    if (FAILED(hr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "failed to create persistent UPLOAD ring buffer",
            static_cast<std::uint32_t>(hr)));
    }
    set_d3d12_debug_name(impl->upload_ring_resource.Get(), "PZ_PersistentUploadRing");

    D3D12_RANGE empty_read{0, 0};
    void* mapped = nullptr;
    const HRESULT mhr = impl->upload_ring_resource->Map(0, &empty_read, &mapped);
    if (FAILED(mhr) || mapped == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "failed to persistently map UPLOAD ring buffer",
            static_cast<std::uint32_t>(mhr)));
    }
    impl->upload_ring_mapped_ptr = static_cast<std::byte*>(mapped);
    impl->upload_ring_gpu_va = impl->upload_ring_resource->GetGPUVirtualAddress();

    try {
        return std::unique_ptr<GpuMemoryManager>(new GpuMemoryManager(std::move(impl)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate GpuMemoryManager"));
    }
}

core::Result<GpuResourceId> GpuMemoryManager::create_buffer(const GpuBufferDesc& desc) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuMemoryManager is not initialized"));
    }
    if (desc.size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "buffer size must be non-zero"));
    }
    if (desc.initial_raytracing_as_state &&
        desc.domain != GpuHeapDomain::DefaultDeviceLocal) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "initial_raytracing_as_state requires GpuHeapDomain::DefaultDeviceLocal"));
    }
    if (desc.allow_uav &&
        (desc.domain == GpuHeapDomain::Upload || desc.domain == GpuHeapDomain::Readback)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "Upload and Readback buffers cannot enable allow_uav"));
    }
    if (desc.domain == GpuHeapDomain::GpuUploadDirect &&
        (!impl_->config.enable_gpu_upload_heap ||
         !impl_->device.capabilities().gpu_upload_heap_supported)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "D3D12_HEAP_TYPE_GPU_UPLOAD is not supported by this adapter/runtime"));
    }

    std::uint64_t effective_width = desc.size.value();
    if (desc.initial_raytracing_as_state) {
        const auto as_aligned = core::align_up(effective_width, 256ULL);
        if (!as_aligned.has_value()) {
            return std::unexpected(as_aligned.error());
        }
        effective_width = as_aligned.value();
    }

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Alignment = 0;
    rd.Width = effective_width;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = (desc.allow_uav || desc.initial_raytracing_as_state)
                   ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                   : D3D12_RESOURCE_FLAG_NONE;

    const auto aligned_sz = core::align_up(effective_width, kPlacedAlignment);
    if (!aligned_sz.has_value()) {
        return std::unexpected(aligned_sz.error());
    }

    Impl::ResourceRecord rec{};
    rec.id = GpuResourceId{impl_->next_resource_id.fetch_add(1, std::memory_order_relaxed)};
    rec.domain = desc.domain;
    rec.size_bytes = effective_width;
    rec.aligned_size_bytes = aligned_sz.value();
    rec.is_texture = false;

    const bool can_place =
        desc.use_placed_suballocation &&
        desc.domain == GpuHeapDomain::DefaultDeviceLocal &&
        !desc.initial_raytracing_as_state;

    if (can_place) {
        std::unique_lock lock{impl_->mutex};
        auto blk_res = impl_->allocate_placed_block_unlocked(aligned_sz.value(), false);
        if (!blk_res.has_value()) {
            return std::unexpected(blk_res.error());
        }
        ID3D12Heap* const heap_ptr = blk_res->first;
        auto blk_token = std::move(blk_res->second);

        ComPtr<ID3D12Resource> placed_res{};
        const HRESULT hr = impl_->device.native_device()->CreatePlacedResource(
            heap_ptr,
            blk_token->offset,
            &rd,
            D3D12_RESOURCE_STATE_COMMON,
            nullptr,
            IID_PPV_ARGS(&placed_res));
        if (FAILED(hr)) {
            impl_->return_placed_block_unlocked(*blk_token);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "CreatePlacedResource(buffer) failed",
                static_cast<std::uint32_t>(hr)));
        }
        set_d3d12_debug_name(placed_res.Get(), desc.debug_name);
        rec.resource = std::move(placed_res);
        rec.placed_block = std::move(blk_token);
        rec.gpu_va = rec.resource->GetGPUVirtualAddress();
        rec.is_placed = true;
        rec.initial_state = GpuResourceState::Common;

        try {
            impl_->resources.emplace(rec.id.value(), std::move(rec));
            return rec.id;
        } catch (const std::bad_alloc&) {
            lock.unlock();
            impl_->release_resource_record_outside_lock(std::move(rec));
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to insert placed buffer record"));
        }
    }

    // Committed resource path (DefaultDeviceLocal non-placed, Upload, Readback, GpuUploadDirect).
    D3D12_HEAP_PROPERTIES hp{};
    hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;

    D3D12_RESOURCE_STATES init_state = D3D12_RESOURCE_STATE_COMMON;
    switch (desc.domain) {
        case GpuHeapDomain::DefaultDeviceLocal:
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            if (desc.initial_raytracing_as_state) {
                init_state = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
                rec.initial_state = GpuResourceState::RaytracingAccelerationStructure;
            } else {
                init_state = D3D12_RESOURCE_STATE_COMMON;
                rec.initial_state = GpuResourceState::Common;
            }
            break;
        case GpuHeapDomain::Upload:
            hp.Type = D3D12_HEAP_TYPE_UPLOAD;
            init_state = D3D12_RESOURCE_STATE_GENERIC_READ;
            rec.initial_state = GpuResourceState::GenericRead;
            break;
        case GpuHeapDomain::Readback:
            hp.Type = D3D12_HEAP_TYPE_READBACK;
            init_state = D3D12_RESOURCE_STATE_COPY_DEST;
            rec.initial_state = GpuResourceState::CopyDest;
            break;
        case GpuHeapDomain::GpuUploadDirect:
            hp.Type = kD3d12HeapTypeGpuUpload;
            init_state = D3D12_RESOURCE_STATE_COMMON;
            rec.initial_state = GpuResourceState::Common;
            break;
    }

    const bool is_gpu_vram =
        (desc.domain == GpuHeapDomain::DefaultDeviceLocal ||
         desc.domain == GpuHeapDomain::GpuUploadDirect);
    if (is_gpu_vram) {
        const auto ch = impl_->budget.try_charge_physical_backing(
            core::ByteSize{aligned_sz.value()}, false, true);
        if (!ch.has_value()) {
            return std::unexpected(ch.error());
        }
        rec.charged_host_gpu = true;
    } else {
        const auto ch = impl_->budget.try_charge_staging(core::ByteSize{aligned_sz.value()});
        if (!ch.has_value()) {
            return std::unexpected(ch.error());
        }
        rec.charged_staging = true;
    }

    const HRESULT hr = impl_->device.native_device()->CreateCommittedResource(
        &hp,
        D3D12_HEAP_FLAG_NONE,
        &rd,
        init_state,
        nullptr,
        IID_PPV_ARGS(&rec.resource));
    if (FAILED(hr)) {
        impl_->release_resource_record_outside_lock(std::move(rec));
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "CreateCommittedResource(buffer) failed",
            static_cast<std::uint32_t>(hr)));
    }
    set_d3d12_debug_name(rec.resource.Get(), desc.debug_name);
    rec.gpu_va = rec.resource->GetGPUVirtualAddress();

    if (desc.domain == GpuHeapDomain::Upload ||
        desc.domain == GpuHeapDomain::Readback ||
        desc.domain == GpuHeapDomain::GpuUploadDirect) {
        D3D12_RANGE read_range{
            0,
            (desc.domain == GpuHeapDomain::Readback) ? static_cast<SIZE_T>(desc.size.value()) : 0u};
        void* mapped = nullptr;
        const HRESULT mhr = rec.resource->Map(0, &read_range, &mapped);
        if (FAILED(mhr) || mapped == nullptr) {
            impl_->release_resource_record_outside_lock(std::move(rec));
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "ID3D12Resource::Map failed",
                static_cast<std::uint32_t>(mhr)));
        }
        rec.mapped_cpu_ptr = static_cast<std::byte*>(mapped);
    }

    const GpuResourceId id = rec.id;
    {
        std::unique_lock lock{impl_->mutex};
        try {
            const std::uint64_t sz = rec.aligned_size_bytes;
            const GpuHeapDomain dom = rec.domain;
            rec.committed_stats_accounted = true;
            impl_->resources.emplace(id.value(), std::move(rec));
            impl_->committed_resource_bytes += sz;
            impl_->peak_committed_resource_bytes =
                (std::max)(impl_->peak_committed_resource_bytes, impl_->committed_resource_bytes);
            if (dom == GpuHeapDomain::Readback) {
                impl_->readback_bytes += sz;
            }
        } catch (const std::bad_alloc&) {
            rec.committed_stats_accounted = false;
            lock.unlock();
            impl_->release_resource_record_outside_lock(std::move(rec));
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to insert committed buffer record"));
        }
    }
    return id;
}

core::Result<GpuResourceId> GpuMemoryManager::create_texture_2d(
    const GpuTexture2DDesc& desc) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuMemoryManager is not initialized"));
    }
    if (desc.width == 0 || desc.height == 0 || desc.dxgi_format == 0 ||
        desc.mip_levels == 0 || desc.array_size == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid 2D texture dimensions, format, mip_levels, or array_size"));
    }
    if (desc.allow_render_target && desc.allow_depth_stencil) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "texture cannot simultaneously allow render target and depth stencil"));
    }

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Alignment = 0;
    rd.Width = desc.width;
    rd.Height = desc.height;
    rd.DepthOrArraySize = desc.array_size;
    rd.MipLevels = desc.mip_levels;
    rd.Format = static_cast<DXGI_FORMAT>(desc.dxgi_format);
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (desc.allow_render_target) {
        rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    }
    if (desc.allow_depth_stencil) {
        rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    }
    if (desc.allow_uav) {
        rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }

    D3D12_CLEAR_VALUE clear_val{};
    const D3D12_CLEAR_VALUE* clear_ptr = nullptr;
    D3D12_RESOURCE_STATES init_state = D3D12_RESOURCE_STATE_COMMON;
    GpuResourceState init_state_enum = GpuResourceState::Common;

    if (desc.allow_render_target) {
        clear_val.Format = rd.Format;
        clear_val.Color[0] = 0.0f;
        clear_val.Color[1] = 0.0f;
        clear_val.Color[2] = 0.0f;
        clear_val.Color[3] = 1.0f;
        clear_ptr = &clear_val;
        init_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        init_state_enum = GpuResourceState::RenderTarget;
    } else if (desc.allow_depth_stencil) {
        clear_val.Format = rd.Format;
        clear_val.DepthStencil.Depth = 1.0f;
        clear_val.DepthStencil.Stencil = 0;
        clear_ptr = &clear_val;
        init_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        init_state_enum = GpuResourceState::DepthWrite;
    }

    const D3D12_RESOURCE_ALLOCATION_INFO alloc_info =
        impl_->device.native_device()->GetResourceAllocationInfo(0, 1, &rd);
    if (alloc_info.SizeInBytes == (std::numeric_limits<UINT64>::max)()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "GetResourceAllocationInfo rejected texture description"));
    }

    const std::uint64_t align_req = (std::max<std::uint64_t>)(alloc_info.Alignment, kPlacedAlignment);
    const auto aligned_sz = core::align_up(alloc_info.SizeInBytes, align_req);
    if (!aligned_sz.has_value()) {
        return std::unexpected(aligned_sz.error());
    }

    Impl::ResourceRecord rec{};
    rec.id = GpuResourceId{impl_->next_resource_id.fetch_add(1, std::memory_order_relaxed)};
    rec.domain = GpuHeapDomain::DefaultDeviceLocal;
    rec.size_bytes = alloc_info.SizeInBytes;
    rec.aligned_size_bytes = aligned_sz.value();
    rec.is_texture = true;
    rec.initial_state = init_state_enum;
    rec.width = desc.width;
    rec.height = desc.height;
    rec.dxgi_format = desc.dxgi_format;
    rec.mip_levels = desc.mip_levels;
    rec.array_size = desc.array_size;

    const bool can_place =
        desc.use_placed_suballocation &&
        impl_->device.capabilities().resource_heap_tier >= 2u &&
        align_req <= kPlacedAlignment;

    if (can_place) {
        std::unique_lock lock{impl_->mutex};
        auto blk_res = impl_->allocate_placed_block_unlocked(aligned_sz.value(), true);
        if (!blk_res.has_value()) {
            return std::unexpected(blk_res.error());
        }
        ID3D12Heap* const heap_ptr = blk_res->first;
        auto blk_token = std::move(blk_res->second);

        ComPtr<ID3D12Resource> placed_tex{};
        const HRESULT hr = impl_->device.native_device()->CreatePlacedResource(
            heap_ptr,
            blk_token->offset,
            &rd,
            init_state,
            clear_ptr,
            IID_PPV_ARGS(&placed_tex));
        if (FAILED(hr)) {
            impl_->return_placed_block_unlocked(*blk_token);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "CreatePlacedResource(texture2d) failed",
                static_cast<std::uint32_t>(hr)));
        }
        set_d3d12_debug_name(placed_tex.Get(), desc.debug_name);
        rec.resource = std::move(placed_tex);
        rec.placed_block = std::move(blk_token);
        rec.is_placed = true;

        try {
            impl_->resources.emplace(rec.id.value(), std::move(rec));
            return rec.id;
        } catch (const std::bad_alloc&) {
            lock.unlock();
            impl_->release_resource_record_outside_lock(std::move(rec));
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to insert placed texture record"));
        }
    }

    const auto ch = impl_->budget.try_charge_physical_backing(
        core::ByteSize{aligned_sz.value()}, false, true);
    if (!ch.has_value()) {
        return std::unexpected(ch.error());
    }
    rec.charged_host_gpu = true;

    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;

    const HRESULT hr = impl_->device.native_device()->CreateCommittedResource(
        &hp,
        D3D12_HEAP_FLAG_NONE,
        &rd,
        init_state,
        clear_ptr,
        IID_PPV_ARGS(&rec.resource));
    if (FAILED(hr)) {
        impl_->release_resource_record_outside_lock(std::move(rec));
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "CreateCommittedResource(texture2d) failed",
            static_cast<std::uint32_t>(hr)));
    }
    set_d3d12_debug_name(rec.resource.Get(), desc.debug_name);

    const GpuResourceId id = rec.id;
    {
        std::unique_lock lock{impl_->mutex};
        try {
            const std::uint64_t sz = rec.aligned_size_bytes;
            rec.committed_stats_accounted = true;
            impl_->resources.emplace(id.value(), std::move(rec));
            impl_->committed_resource_bytes += sz;
            impl_->peak_committed_resource_bytes =
                (std::max)(impl_->peak_committed_resource_bytes, impl_->committed_resource_bytes);
        } catch (const std::bad_alloc&) {
            rec.committed_stats_accounted = false;
            lock.unlock();
            impl_->release_resource_record_outside_lock(std::move(rec));
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to insert committed texture record"));
        }
    }
    return id;
}

core::Result<std::uint64_t> GpuMemoryManager::query_texture_footprints(
    const GpuTexture2DDesc& desc,
    std::span<SubresourceFootprintInfo> out_footprints) const noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuMemoryManager is not initialized"));
    }
    if (desc.width == 0 || desc.height == 0 || desc.dxgi_format == 0 ||
        desc.mip_levels == 0 || desc.array_size == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid 2D texture description for footprint query"));
    }

    const std::uint32_t subresource_count =
        static_cast<std::uint32_t>(desc.mip_levels) * static_cast<std::uint32_t>(desc.array_size);
    if (!out_footprints.empty() && out_footprints.size() < subresource_count) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "out_footprints span smaller than mip_levels * array_size"));
    }

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Alignment = 0;
    rd.Width = desc.width;
    rd.Height = desc.height;
    rd.DepthOrArraySize = desc.array_size;
    rd.MipLevels = desc.mip_levels;
    rd.Format = static_cast<DXGI_FORMAT>(desc.dxgi_format);
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (desc.allow_render_target) {
        rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    }
    if (desc.allow_depth_stencil) {
        rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    }
    if (desc.allow_uav) {
        rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    }

    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts{};
    std::vector<UINT> num_rows{};
    std::vector<UINT64> row_sizes{};
    try {
        layouts.resize(subresource_count);
        num_rows.resize(subresource_count);
        row_sizes.resize(subresource_count);
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate footprint scratch buffers"));
    }

    UINT64 total_bytes = 0;
    impl_->device.native_device()->GetCopyableFootprints(
        &rd, 0, subresource_count, 0, layouts.data(), num_rows.data(), row_sizes.data(), &total_bytes);

    if (total_bytes == (std::numeric_limits<UINT64>::max)()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "GetCopyableFootprints rejected texture description"));
    }

    if (!out_footprints.empty()) {
        for (std::uint32_t i = 0; i < subresource_count; ++i) {
            out_footprints[i] = SubresourceFootprintInfo{
                .offset = layouts[i].Offset,
                .width = layouts[i].Footprint.Width,
                .height = layouts[i].Footprint.Height,
                .row_pitch = layouts[i].Footprint.RowPitch,
                .num_rows = num_rows[i],
                .total_bytes =
                    static_cast<std::uint64_t>(layouts[i].Footprint.RowPitch) *
                    static_cast<std::uint64_t>(num_rows[i]),
            };
        }
    }
    return static_cast<std::uint64_t>(total_bytes);
}

core::Result<PlacedBlockMetadataHandle> GpuMemoryManager::allocate_placed_block_metadata_only(
    std::uint64_t size_bytes) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuMemoryManager is not initialized"));
    }
    if (size_bytes == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "metadata block size must be non-zero"));
    }
    const auto aligned_sz = core::align_up(size_bytes, kPlacedAlignment);
    if (!aligned_sz.has_value()) {
        return std::unexpected(aligned_sz.error());
    }
    std::unique_lock lock{impl_->mutex};
    auto blk = impl_->allocate_placed_block_unlocked(aligned_sz.value(), false);
    if (!blk.has_value()) {
        return std::unexpected(blk.error());
    }
    return PlacedBlockMetadataHandle{
        .heap_id = blk->second->heap_id,
        .offset = blk->second->offset,
        .size = blk->second->size,
    };
}

core::Status GpuMemoryManager::free_placed_block_metadata_only(
    PlacedBlockMetadataHandle handle) noexcept {
    if (!impl_ || !handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid PlacedBlockMetadataHandle"));
    }
    std::unique_lock lock{impl_->mutex};
    impl_->return_placed_block_unlocked(
        Impl::PlacedBlockToken{handle.heap_id, handle.offset, handle.size});
    return core::Status{};
}

core::Status GpuMemoryManager::make_resource_resident(GpuResourceId id) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuResourceId"));
    }
    ComPtr<ID3D12Pageable> pageable{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->resources.find(id.value());
        if (it == impl_->resources.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "GpuResourceId not found"));
        }
        const Impl::ResourceRecord& rec = it->second;
        if (rec.is_placed && rec.placed_block) {
            for (const auto& h : impl_->placed_heaps) {
                if (h.id == rec.placed_block->heap_id) {
                    pageable = h.heap;
                    break;
                }
            }
        } else {
            pageable = rec.resource;
        }
    }
    if (!pageable) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "backing pageable object not found"));
    }
    ID3D12Pageable* raw = pageable.Get();
    const HRESULT hr = impl_->device.native_device()->MakeResident(1, &raw);
    if (FAILED(hr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Device::MakeResident failed",
            static_cast<std::uint32_t>(hr)));
    }
    return core::Status{};
}

core::Status GpuMemoryManager::evict_resource(GpuResourceId id) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuResourceId"));
    }
    ComPtr<ID3D12Pageable> pageable{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->resources.find(id.value());
        if (it == impl_->resources.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "GpuResourceId not found"));
        }
        const Impl::ResourceRecord& rec = it->second;
        if (rec.is_placed && rec.placed_block) {
            for (const auto& h : impl_->placed_heaps) {
                if (h.id == rec.placed_block->heap_id) {
                    pageable = h.heap;
                    break;
                }
            }
        } else {
            pageable = rec.resource;
        }
    }
    if (!pageable) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "backing pageable object not found"));
    }
    ID3D12Pageable* raw = pageable.Get();
    const HRESULT hr = impl_->device.native_device()->Evict(1, &raw);
    if (FAILED(hr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Device::Evict failed",
            static_cast<std::uint32_t>(hr)));
    }
    return core::Status{};
}

core::Status GpuMemoryManager::make_heap_resident(GpuHeapId heap_id) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr || !heap_id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuHeapId"));
    }

    ComPtr<ID3D12Pageable> pageable{};
    {
        std::unique_lock lock{impl_->mutex};
        bool found = false;
        for (const auto& h : impl_->placed_heaps) {
            if (h.id == heap_id) {
                found = true;
                if (h.resident) {
                    return core::Status{};
                }
                pageable = h.heap;
                break;
            }
        }
        if (!found) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "GpuHeapId not found"));
        }
    }

    if (!pageable) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "placed heap COM object is null"));
    }

    // Invoke OS MakeResident strictly outside Level 0.72 mutex (ADR-033).
    ID3D12Pageable* raw = pageable.Get();
    const HRESULT hr = impl_->device.native_device()->MakeResident(1, &raw);
    if (FAILED(hr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Device::MakeResident(heap) failed",
            static_cast<std::uint32_t>(hr)));
    }

    {
        std::unique_lock lock{impl_->mutex};
        for (auto& h : impl_->placed_heaps) {
            if (h.id == heap_id) {
                h.resident = true;
                break;
            }
        }
    }
    return core::Status{};
}

core::Status GpuMemoryManager::evict_heap(GpuHeapId heap_id) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr || !heap_id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuHeapId"));
    }

    ComPtr<ID3D12Pageable> pageable{};
    {
        std::unique_lock lock{impl_->mutex};
        bool found = false;
        for (const auto& h : impl_->placed_heaps) {
            if (h.id == heap_id) {
                found = true;
                if (!h.resident) {
                    return core::Status{};
                }
                pageable = h.heap;
                break;
            }
        }
        if (!found) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "GpuHeapId not found"));
        }
    }

    if (!pageable) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "placed heap COM object is null"));
    }

    // Invoke OS Evict strictly outside Level 0.72 mutex (ADR-033).
    ID3D12Pageable* raw = pageable.Get();
    const HRESULT hr = impl_->device.native_device()->Evict(1, &raw);
    if (FAILED(hr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Device::Evict(heap) failed",
            static_cast<std::uint32_t>(hr)));
    }

    {
        std::unique_lock lock{impl_->mutex};
        for (auto& h : impl_->placed_heaps) {
            if (h.id == heap_id) {
                h.resident = false;
                break;
            }
        }
    }
    return core::Status{};
}

bool GpuMemoryManager::is_heap_resident(GpuHeapId heap_id) const noexcept {
    if (!impl_ || !heap_id.is_valid()) {
        return false;
    }
    std::unique_lock lock{impl_->mutex};
    for (const auto& h : impl_->placed_heaps) {
        if (h.id == heap_id) {
            return h.resident;
        }
    }
    return false;
}

std::vector<GpuHeapId> GpuMemoryManager::active_placed_heaps() const {
    std::vector<GpuHeapId> ids{};
    if (!impl_) {
        return ids;
    }
    std::unique_lock lock{impl_->mutex};
    ids.reserve(impl_->placed_heaps.size());
    for (const auto& h : impl_->placed_heaps) {
        ids.push_back(h.id);
    }
    return ids;
}

std::size_t GpuMemoryManager::placed_heap_count() const noexcept {
    if (!impl_) {
        return 0;
    }
    std::unique_lock lock{impl_->mutex};
    return impl_->placed_heaps.size();
}

ID3D12Heap* GpuMemoryManager::native_heap(GpuHeapId heap_id) const noexcept {
    if (!impl_ || !heap_id.is_valid()) {
        return nullptr;
    }
    std::unique_lock lock{impl_->mutex};
    for (const auto& h : impl_->placed_heaps) {
        if (h.id == heap_id) {
            return h.heap.Get();
        }
    }
    return nullptr;
}

core::Result<GpuHeapId> GpuMemoryManager::create_tile_pool_heap(
    std::uint64_t size_bytes,
    bool allow_textures) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuMemoryManager is not initialized"));
    }
    if (size_bytes == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "tile pool heap size must be non-zero"));
    }
    const auto aligned = core::align_up(size_bytes, kPlacedAlignment);
    if (!aligned.has_value()) {
        return std::unexpected(aligned.error());
    }

    std::unique_lock lock{impl_->mutex};
    if (impl_->config.max_placed_heaps > 0u &&
        impl_->placed_heaps.size() >= impl_->config.max_placed_heaps) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "GpuMemoryConfig::max_placed_heaps limit reached"));
    }

    const auto charge = impl_->budget.try_charge_physical_backing(
        core::ByteSize{aligned.value()}, false, true);
    if (!charge.has_value()) {
        return std::unexpected(charge.error());
    }

    const bool tier2 = (impl_->device.capabilities().resource_heap_tier >= 2u);
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = aligned.value();
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    hd.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    hd.Properties.CreationNodeMask = 1;
    hd.Properties.VisibleNodeMask = 1;
    hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    if (tier2) {
        hd.Flags = D3D12_HEAP_FLAG_NONE;
    } else {
        hd.Flags = allow_textures ? D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES
                                  : D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    }

    ComPtr<ID3D12Heap> new_heap{};
    const HRESULT hr = impl_->device.native_device()->CreateHeap(&hd, IID_PPV_ARGS(&new_heap));
    if (FAILED(hr)) {
        impl_->budget.release_physical_backing(core::ByteSize{aligned.value()}, false, true);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Device::CreateHeap(TilePool) failed",
            static_cast<std::uint32_t>(hr)));
    }
    const GpuHeapId new_id{impl_->next_heap_id.fetch_add(1, std::memory_order_relaxed)};
    set_d3d12_debug_name(new_heap.Get(), "PZ_TilePoolHeap");

    try {
        Impl::PlacedHeap ph{};
        ph.id = new_id;
        ph.heap = std::move(new_heap);
        ph.capacity = aligned.value();
        ph.allows_textures = tier2 || allow_textures;
        ph.resident = true;
        ph.is_tile_pool = true;
        // Dedicated tile pool: leave free_ranges empty so suballocator does not overlap tiles.
        impl_->placed_heaps.push_back(std::move(ph));
        impl_->persistent_heap_reserved_bytes += aligned.value();
        return new_id;
    } catch (const std::bad_alloc&) {
        impl_->budget.release_physical_backing(core::ByteSize{aligned.value()}, false, true);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to record tile pool heap"));
    }
}

core::Status GpuMemoryManager::retire_tile_pool_heap(
    GpuHeapId heap_id,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || !heap_id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuHeapId"));
    }

    Impl::PlacedHeap extracted{};
    {
        std::unique_lock lock{impl_->mutex};
        auto it = impl_->placed_heaps.end();
        for (auto cur = impl_->placed_heaps.begin(); cur != impl_->placed_heaps.end(); ++cur) {
            if (cur->id == heap_id) {
                it = cur;
                break;
            }
        }
        if (it == impl_->placed_heaps.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "GpuHeapId not found or already retired"));
        }
        if (!it->is_tile_pool) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "GpuHeapId is not a dedicated tile pool heap"));
        }
        extracted = std::move(*it);
        impl_->placed_heaps.erase(it);
        if (impl_->persistent_heap_reserved_bytes >= extracted.capacity) {
            impl_->persistent_heap_reserved_bytes -= extracted.capacity;
        } else {
            impl_->persistent_heap_reserved_bytes = 0;
        }
    }

    auto release_heap_outside_lock = [&](Impl::PlacedHeap&& h) noexcept {
        const std::uint64_t cap = h.capacity;
        h.heap.Reset();
        if (cap > 0) {
            impl_->budget.release_physical_backing(core::ByteSize{cap}, false, true);
        }
    };

    if (deps.empty()) {
        release_heap_outside_lock(std::move(extracted));
        return core::Status{};
    }

    const std::uint64_t retire_key =
        (0xA600'0000'0000'0000ULL) | impl_->next_retire_key.fetch_add(1, std::memory_order_relaxed);
    Impl* const raw_impl = impl_.get();
    auto alive = impl_->alive_flag;

    auto restore_or_drop = [&](Impl::PlacedHeap&& h) noexcept {
        std::unique_lock lock{impl_->mutex};
        try {
            const std::uint64_t cap = h.capacity;
            impl_->placed_heaps.push_back(std::move(h));
            impl_->persistent_heap_reserved_bytes += cap;
        } catch (const std::bad_alloc&) {
            lock.unlock();
            release_heap_outside_lock(std::move(h));
        }
    };

    std::shared_ptr<Impl::PlacedHeap> holder{};
    try {
        holder = std::make_shared<Impl::PlacedHeap>(std::move(extracted));
        auto ret_res = impl_->retirement.retire(
            retire_key,
            deps,
            [raw_impl, alive = std::move(alive), holder]() mutable noexcept {
                const std::uint64_t cap = holder->capacity;
                holder->heap.Reset();
                if (alive->load(std::memory_order_acquire) && cap > 0) {
                    raw_impl->budget.release_physical_backing(core::ByteSize{cap}, false, true);
                }
            });
        if (!ret_res.has_value()) {
            restore_or_drop(std::move(*holder));
            return std::unexpected(ret_res.error());
        }
    } catch (const std::bad_alloc&) {
        if (holder) {
            restore_or_drop(std::move(*holder));
        } else {
            restore_or_drop(std::move(extracted));
        }
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to enqueue tile pool heap retirement"));
    }

    return core::Status{};
}

core::Result<GpuResourceId> GpuMemoryManager::create_aliased_buffer_in_heap(
    GpuResourceId existing_placed_resource,
    core::ByteSize size,
    bool allow_uav,
    std::string_view debug_name) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuMemoryManager is not initialized"));
    }
    if (!existing_placed_resource.is_valid() || size.is_zero()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid source resource or zero alias size"));
    }

    const auto aligned_sz = core::align_up(size.value(), kPlacedAlignment);
    if (!aligned_sz.has_value()) {
        return std::unexpected(aligned_sz.error());
    }

    std::unique_lock lock{impl_->mutex};
    const auto it = impl_->resources.find(existing_placed_resource.value());
    if (it == impl_->resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "existing_placed_resource not found"));
    }
    const Impl::ResourceRecord& src = it->second;
    if (!src.is_placed || !src.placed_block) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "aliasing requires an existing placed resource"));
    }
    if (aligned_sz.value() > src.placed_block->size) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "aliased buffer exceeds existing placed block size"));
    }

    ID3D12Heap* target_heap = nullptr;
    for (const auto& h : impl_->placed_heaps) {
        if (h.id == src.placed_block->heap_id) {
            target_heap = h.heap.Get();
            break;
        }
    }
    if (target_heap == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "backing placed heap not found"));
    }

    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size.value();
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = allow_uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;

    ComPtr<ID3D12Resource> aliased_res{};
    const HRESULT hr = impl_->device.native_device()->CreatePlacedResource(
        target_heap,
        src.placed_block->offset,
        &rd,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        IID_PPV_ARGS(&aliased_res));
    if (FAILED(hr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "CreatePlacedResource(aliased buffer) failed",
            static_cast<std::uint32_t>(hr)));
    }
    set_d3d12_debug_name(aliased_res.Get(), debug_name);

    Impl::ResourceRecord rec{};
    rec.id = GpuResourceId{impl_->next_resource_id.fetch_add(1, std::memory_order_relaxed)};
    rec.resource = std::move(aliased_res);
    rec.domain = GpuHeapDomain::DefaultDeviceLocal;
    // Share the PlacedBlockToken so the physical range stays pinned until ALL aliases are reclaimed.
    rec.placed_block = src.placed_block;
    rec.size_bytes = size.value();
    rec.aligned_size_bytes = src.placed_block->size;
    rec.gpu_va = rec.resource->GetGPUVirtualAddress();
    rec.is_placed = true;
    rec.is_texture = false;
    rec.is_aliased = true;
    rec.initial_state = GpuResourceState::Common;

    const GpuResourceId new_id = rec.id;
    try {
        impl_->resources.emplace(new_id.value(), std::move(rec));
    } catch (const std::bad_alloc&) {
        lock.unlock();
        impl_->release_resource_record_outside_lock(std::move(rec));
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to insert aliased buffer record"));
    }
    return new_id;
}

core::Result<UploadSlice> GpuMemoryManager::allocate_upload_slice(
    std::uint64_t size,
    std::uint64_t alignment,
    std::span<const memory::FenceDependency> fence_deps) noexcept {
    if (!impl_ || !impl_->upload_ring_resource) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "upload ring is not initialized"));
    }
    if (size == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "upload slice size must be non-zero"));
    }
    const std::uint64_t eff_align = (alignment == 0) ? 256ULL : alignment;
    if (!core::is_power_of_two(eff_align)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation, "upload slice alignment must be power of 2"));
    }
    if (size > impl_->upload_ring_capacity) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "upload slice exceeds total upload ring capacity"));
    }

    std::unique_lock lock{impl_->mutex};
    impl_->reclaim_completed_uploads_unlocked();

    const std::uint64_t cap = impl_->upload_ring_capacity;
    const std::uint64_t head = impl_->upload_ring_head;
    const std::uint64_t tail = impl_->upload_ring_tail;
    const std::uint64_t free_bytes =
        (cap >= impl_->upload_ring_in_flight) ? (cap - impl_->upload_ring_in_flight) : 0ULL;

    if (free_bytes < size) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "upload ring exhausted by in-flight GPU submissions"));
    }

    std::uint64_t slice_offset = 0;
    std::uint64_t consumed = 0;
    std::uint64_t next_head = 0;
    bool allocated = false;

    const auto aligned_head_res = core::align_up(head, eff_align);
    if (!aligned_head_res.has_value()) {
        return std::unexpected(aligned_head_res.error());
    }
    const std::uint64_t aligned_head = aligned_head_res.value();

    if (head >= tail && impl_->upload_ring_in_flight < cap) {
        if (aligned_head <= cap && size <= (cap - aligned_head)) {
            slice_offset = aligned_head;
            consumed = (aligned_head - head) + size;
            next_head = (aligned_head + size) % cap;
            allocated = (consumed <= free_bytes);
        } else if (size <= tail) {
            // Wrap around to offset 0 (always aligned to any power-of-two alignment).
            const std::uint64_t wrap_consumed = (cap - head) + size;
            if (wrap_consumed <= free_bytes) {
                slice_offset = 0;
                consumed = wrap_consumed;
                next_head = size % cap;
                allocated = true;
            }
        }
    } else if (head < tail) {
        if (aligned_head <= tail && size <= (tail - aligned_head)) {
            slice_offset = aligned_head;
            consumed = (aligned_head - head) + size;
            next_head = aligned_head + size;
            allocated = (consumed <= free_bytes);
        }
    }

    if (!allocated) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "upload ring has insufficient contiguous space for in-flight slice"));
    }

    const std::uint64_t token = impl_->next_upload_token++;
    try {
        Impl::PendingUploadSpan span{};
        span.token = token;
        span.start_offset = head;
        span.consumed_bytes = consumed;
        span.sealed = !fence_deps.empty();
        span.deps.assign(fence_deps.begin(), fence_deps.end());
        impl_->pending_upload_spans.push_back(std::move(span));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to record pending upload span"));
    }

    impl_->upload_ring_head = next_head;
    impl_->upload_ring_in_flight += consumed;

    return UploadSlice{
        .upload_resource = impl_->upload_ring_resource.Get(),
        .offset = slice_offset,
        .size = size,
        .gpu_va = impl_->upload_ring_gpu_va + slice_offset,
        .mapped_cpu_ptr = impl_->upload_ring_mapped_ptr + slice_offset,
        .slice_token = token,
    };
}

void GpuMemoryManager::seal_upload_slice(
    std::uint64_t slice_token,
    std::span<const memory::FenceDependency> fence_deps) noexcept {
    if (!impl_ || slice_token == 0) {
        return;
    }
    std::unique_lock lock{impl_->mutex};
    for (auto& span : impl_->pending_upload_spans) {
        if (span.token == slice_token) {
            try {
                span.deps.assign(fence_deps.begin(), fence_deps.end());
                span.sealed = true;
            } catch (...) {
                // Leave unsealed rather than risking premature reclamation on OOM.
            }
            break;
        }
    }
}

void GpuMemoryManager::reclaim_completed_uploads() noexcept {
    if (!impl_) {
        return;
    }
    std::unique_lock lock{impl_->mutex};
    impl_->reclaim_completed_uploads_unlocked();
}

core::Result<GpuResourceInfo> GpuMemoryManager::query_resource(GpuResourceId id) const noexcept {
    if (!impl_ || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuResourceId"));
    }
    std::unique_lock lock{impl_->mutex};
    const auto it = impl_->resources.find(id.value());
    if (it == impl_->resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "GpuResourceId not found or already retired"));
    }
    const Impl::ResourceRecord& r = it->second;
    return GpuResourceInfo{
        .id = r.id,
        .resource = r.resource.Get(),
        .domain = r.domain,
        .heap_id = r.placed_block ? r.placed_block->heap_id : GpuHeapId{},
        .heap_offset = r.placed_block ? r.placed_block->offset : 0ULL,
        .size_bytes = r.size_bytes,
        .aligned_size_bytes = r.aligned_size_bytes,
        .gpu_va = r.gpu_va,
        .mapped_cpu_ptr = r.mapped_cpu_ptr,
        .is_placed = r.is_placed,
        .is_texture = r.is_texture,
        .is_aliased = r.is_aliased,
        .initial_state = r.initial_state,
        .width = r.width,
        .height = r.height,
        .dxgi_format = r.dxgi_format,
        .mip_levels = r.mip_levels,
        .array_size = r.array_size,
    };
}

ID3D12Resource* GpuMemoryManager::native_resource(GpuResourceId id) const noexcept {
    const auto info = query_resource(id);
    return info.has_value() ? info->resource : nullptr;
}

core::Status GpuMemoryManager::retire_resource(
    GpuResourceId id,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid GpuResourceId"));
    }

    Impl::ResourceRecord extracted{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->resources.find(id.value());
        if (it == impl_->resources.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "GpuResourceId not found or already retired"));
        }
        extracted = std::move(it->second);
        impl_->resources.erase(it);
    }

    // If no fence dependencies were supplied, reclaim immediately outside mutex.
    if (deps.empty()) {
        impl_->release_resource_record_outside_lock(std::move(extracted));
        return core::Status{};
    }

    // Defer COM release and suballocator block return strictly via RetirementManager.
    // Encode a unique retirement key in the high range to avoid collisions with M2/M4 keys.
    const std::uint64_t retire_key =
        (0xA500'0000'0000'0000ULL) | impl_->next_retire_key.fetch_add(1, std::memory_order_relaxed);
    Impl* const raw_impl = impl_.get();
    auto alive = impl_->alive_flag;

    auto restore_or_drop = [&](Impl::ResourceRecord&& rec) noexcept {
        std::unique_lock lock{impl_->mutex};
        try {
            impl_->resources.emplace(id.value(), std::move(rec));
        } catch (const std::bad_alloc&) {
            lock.unlock();
            impl_->release_resource_record_outside_lock(std::move(rec));
        }
    };

    std::shared_ptr<Impl::ResourceRecord> holder{};
    try {
        holder = std::make_shared<Impl::ResourceRecord>(std::move(extracted));
        // Capture holder by copy so outer holder stays non-null if retire() fails or throws.
        auto ret_res = impl_->retirement.retire(
            retire_key,
            deps,
            [raw_impl, alive = std::move(alive), holder]() mutable noexcept {
                if (alive->load(std::memory_order_acquire)) {
                    raw_impl->release_resource_record_outside_lock(std::move(*holder));
                } else {
                    // Manager already shut down; drop COM resource safely.
                    if (holder->resource && holder->mapped_cpu_ptr != nullptr) {
                        if (holder->domain == GpuHeapDomain::Readback) {
                            const D3D12_RANGE empty_write{0, 0};
                            holder->resource->Unmap(0, &empty_write);
                        } else {
                            holder->resource->Unmap(0, nullptr);
                        }
                        holder->mapped_cpu_ptr = nullptr;
                    }
                    holder->resource.Reset();
                    holder->placed_block.reset();
                }
            });
        if (!ret_res.has_value()) {
            restore_or_drop(std::move(*holder));
            return std::unexpected(ret_res.error());
        }
    } catch (const std::bad_alloc&) {
        if (holder) {
            restore_or_drop(std::move(*holder));
        } else {
            restore_or_drop(std::move(extracted));
        }
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to enqueue GPU resource retirement"));
    }

    return core::Status{};
}

std::size_t GpuMemoryManager::active_resource_count() const noexcept {
    if (!impl_) {
        return 0;
    }
    std::unique_lock lock{impl_->mutex};
    return impl_->resources.size();
}

GpuMemoryMetrics GpuMemoryManager::metrics() const noexcept {
    GpuMemoryMetrics m{};
    if (!impl_) {
        return m;
    }

    {
        std::unique_lock lock{impl_->mutex};
        m.persistent_heap_reserved_bytes = impl_->persistent_heap_reserved_bytes;
        m.placed_in_use_bytes = impl_->placed_in_use_bytes;
        m.peak_placed_in_use_bytes = impl_->peak_placed_in_use_bytes;
        m.committed_resource_bytes = impl_->committed_resource_bytes;
        m.peak_committed_resource_bytes = impl_->peak_committed_resource_bytes;
        m.upload_ring_capacity_bytes = impl_->upload_ring_capacity;
        m.upload_ring_in_flight_bytes = impl_->upload_ring_in_flight;
        m.readback_bytes = impl_->readback_bytes;

        std::uint64_t total_free = 0;
        std::uint64_t largest_free = 0;
        for (const auto& h : impl_->placed_heaps) {
            for (const auto& fr : h.free_ranges) {
                total_free += fr.size;
                largest_free = (std::max)(largest_free, fr.size);
            }
        }
        if (total_free > 0) {
            m.fragmentation_ratio =
                1.0 - (static_cast<double>(largest_free) / static_cast<double>(total_free));
        }
        m.contention = impl_->mutex.snapshot();
    }

    const auto dxgi = impl_->device.query_dxgi_memory_budget();
    if (dxgi.has_value()) {
        m.dxgi_budget = dxgi.value();
    }
    return m;
}

GpuHeapFragmentationStats GpuMemoryManager::fragmentation_stats() const noexcept {
    GpuHeapFragmentationStats s{};
    if (!impl_) {
        return s;
    }
    std::unique_lock lock{impl_->mutex};
    s.placed_heap_count = static_cast<std::uint32_t>(impl_->placed_heaps.size());
    s.total_heap_capacity_bytes = impl_->persistent_heap_reserved_bytes;
    s.total_in_use_bytes = impl_->placed_in_use_bytes;
    for (const auto& h : impl_->placed_heaps) {
        for (const auto& fr : h.free_ranges) {
            s.total_free_bytes += fr.size;
            s.largest_free_contiguous_bytes = (std::max)(s.largest_free_contiguous_bytes, fr.size);
            ++s.free_block_count;
        }
    }
    if (s.total_free_bytes > 0ULL) {
        s.external_fragmentation_ratio =
            1.0 - (static_cast<double>(s.largest_free_contiguous_bytes) /
                   static_cast<double>(s.total_free_bytes));
    }
    return s;
}

memory::MemoryFootprintSnapshot GpuMemoryManager::memory_footprint(
    std::uint64_t resident_gpu_heap_bytes) const noexcept {
    if (!impl_) {
        return {};
    }
    std::uint64_t gpu_reserved_heaps = 0;
    std::uint64_t gpu_mapped = 0;
    {
        std::unique_lock lock{impl_->mutex};
        gpu_reserved_heaps = impl_->persistent_heap_reserved_bytes;
        gpu_mapped = impl_->upload_ring_capacity;
        for (const auto& [k, rec] : impl_->resources) {
            (void)k;
            if (rec.mapped_cpu_ptr != nullptr) {
                gpu_mapped += rec.aligned_size_bytes;
            }
        }
    }
    std::uint64_t dxgi_usage = 0;
    if (const auto dxgi = impl_->device.query_dxgi_memory_budget(); dxgi.has_value()) {
        dxgi_usage = dxgi->local_current_usage_bytes;
    }
    return impl_->budget.footprint_snapshot(
        resident_gpu_heap_bytes,
        dxgi_usage,
        gpu_mapped,
        gpu_reserved_heaps);
}

ResidencyOverheadBreakdown GpuMemoryManager::residency_overhead_breakdown(
    std::uint64_t logical_resident_placed_heap_bytes) const noexcept {
    ResidencyOverheadBreakdown out{};
    if (!impl_) {
        return out;
    }
    {
        std::unique_lock lock{impl_->mutex};
        if (logical_resident_placed_heap_bytes > 0ULL) {
            out.logical_resident_placed_heap_bytes = logical_resident_placed_heap_bytes;
        } else {
            for (const auto& h : impl_->placed_heaps) {
                if (h.resident) {
                    out.logical_resident_placed_heap_bytes += h.capacity;
                }
            }
        }
        out.non_placed_committed_gpu_bytes = impl_->committed_resource_bytes;
    }
    if (const auto dxgi = impl_->device.query_dxgi_memory_budget(); dxgi.has_value()) {
        out.actual_dxgi_local_usage_bytes = dxgi->local_current_usage_bytes;
        out.actual_dxgi_non_local_usage_bytes = dxgi->non_local_current_usage_bytes;
    }
    const std::uint64_t tracked =
        out.logical_resident_placed_heap_bytes + out.non_placed_committed_gpu_bytes;
    if (out.actual_dxgi_local_usage_bytes > tracked) {
        out.driver_and_metadata_overhead_bytes = out.actual_dxgi_local_usage_bytes - tracked;
    }
    return out;
}

void GpuMemoryManager::shutdown() noexcept {
    if (impl_) {
        impl_->shutdown_internal();
    }
}

}  // namespace pz::graphics
