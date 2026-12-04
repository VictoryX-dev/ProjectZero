// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::graphics {

struct GpuMemoryConfig {
    std::uint64_t default_placed_heap_size_bytes{64ULL * 1024ULL * 1024ULL};
    std::uint64_t upload_ring_capacity_bytes{32ULL * 1024ULL * 1024ULL};
    bool enable_gpu_upload_heap{true};
    std::uint32_t max_placed_heaps{256u};
};

struct GpuBufferDesc {
    core::ByteSize size{0};
    GpuHeapDomain domain{GpuHeapDomain::DefaultDeviceLocal};
    bool allow_uav{false};
    bool use_placed_suballocation{true};
    std::string_view debug_name{};
    // ADR-049: allocates a 256B-aligned UAV buffer in permanent
    // D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE (0x400000).
    bool initial_raytracing_as_state{false};
};

struct GpuTexture2DDesc {
    std::uint32_t width{1};
    std::uint32_t height{1};
    // DXGI_FORMAT numeric values: R8G8B8A8_UNORM = 28, D32_FLOAT = 40
    std::uint32_t dxgi_format{28};
    bool allow_render_target{false};
    bool allow_depth_stencil{false};
    bool allow_uav{false};
    bool use_placed_suballocation{false};
    std::string_view debug_name{};
    std::uint16_t mip_levels{1};
    std::uint16_t array_size{1};
};

struct SubresourceFootprintInfo {
    std::uint64_t offset{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t row_pitch{0};
    std::uint32_t num_rows{0};
    std::uint64_t total_bytes{0};
};

struct PlacedBlockMetadataHandle {
    GpuHeapId heap_id{};
    std::uint64_t offset{0};
    std::uint64_t size{0};

    [[nodiscard]] constexpr bool is_valid() const noexcept {
        return heap_id.is_valid() && size != 0;
    }
};

struct UploadSlice {
    ID3D12Resource* upload_resource{nullptr};
    std::uint64_t offset{0};
    std::uint64_t size{0};
    std::uint64_t gpu_va{0};
    std::byte* mapped_cpu_ptr{nullptr};
    std::uint64_t slice_token{0};
};

struct GpuResourceInfo {
    GpuResourceId id{};
    ID3D12Resource* resource{nullptr};
    GpuHeapDomain domain{GpuHeapDomain::DefaultDeviceLocal};
    GpuHeapId heap_id{};
    std::uint64_t heap_offset{0};
    std::uint64_t size_bytes{0};
    std::uint64_t aligned_size_bytes{0};
    std::uint64_t gpu_va{0};
    std::byte* mapped_cpu_ptr{nullptr};
    bool is_placed{false};
    bool is_texture{false};
    bool is_aliased{false};
    GpuResourceState initial_state{GpuResourceState::Common};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t dxgi_format{0};
    std::uint16_t mip_levels{1};
    std::uint16_t array_size{1};
};

struct GpuHeapFragmentationStats {
    std::uint64_t total_heap_capacity_bytes{0};
    std::uint64_t total_in_use_bytes{0};
    std::uint64_t total_free_bytes{0};
    std::uint64_t largest_free_contiguous_bytes{0};
    std::uint32_t free_block_count{0};
    std::uint32_t placed_heap_count{0};
    double external_fragmentation_ratio{0.0};
};

// ADR-047: Explicit accounting separating logical placed-heap residency from live OS/DXGI
// local/non-local usage and WDDM/driver metadata overhead.
struct ResidencyOverheadBreakdown {
    std::uint64_t logical_resident_placed_heap_bytes{0};
    std::uint64_t non_placed_committed_gpu_bytes{0};
    std::uint64_t actual_dxgi_local_usage_bytes{0};
    std::uint64_t actual_dxgi_non_local_usage_bytes{0};
    std::uint64_t driver_and_metadata_overhead_bytes{0};
};

struct GpuMemoryMetrics {
    std::uint64_t persistent_heap_reserved_bytes{0};
    std::uint64_t placed_in_use_bytes{0};
    std::uint64_t peak_placed_in_use_bytes{0};
    std::uint64_t committed_resource_bytes{0};
    std::uint64_t peak_committed_resource_bytes{0};
    std::uint64_t upload_ring_capacity_bytes{0};
    std::uint64_t upload_ring_in_flight_bytes{0};
    std::uint64_t readback_bytes{0};
    double fragmentation_ratio{0.0};
    DxgiMemoryBudgetInfo dxgi_budget{};
    memory::LockContentionSnapshot contention{};
};

class GpuMemoryManager {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<GpuMemoryManager>> create(
        D3d12DeviceContext& device,
        memory::MemoryBudgetTracker& budget,
        memory::RetirementManager& retirement,
        memory::ITimelineProvider& timelines,
        const GpuMemoryConfig& config = {}) noexcept;

    ~GpuMemoryManager() noexcept;

    GpuMemoryManager(const GpuMemoryManager&) = delete;
    GpuMemoryManager& operator=(const GpuMemoryManager&) = delete;

    [[nodiscard]] core::Result<GpuResourceId> create_buffer(
        const GpuBufferDesc& desc) noexcept;

    [[nodiscard]] core::Result<GpuResourceId> create_texture_2d(
        const GpuTexture2DDesc& desc) noexcept;

    // Computes D3D12 GetCopyableFootprints (512 B placement alignment, 256 B row pitch)
    // for all mip_levels * array_size subresources and returns total required upload bytes.
    [[nodiscard]] core::Result<std::uint64_t> query_texture_footprints(
        const GpuTexture2DDesc& desc,
        std::span<SubresourceFootprintInfo> out_footprints) const noexcept;

    // Section 14 benchmark helpers: strictly separate metadata-only heap block suballocation
    // and explicit OS residency calls (MakeResident / Evict) from CreatePlacedResource.
    [[nodiscard]] core::Result<PlacedBlockMetadataHandle> allocate_placed_block_metadata_only(
        std::uint64_t size_bytes) noexcept;
    [[nodiscard]] core::Status free_placed_block_metadata_only(
        PlacedBlockMetadataHandle handle) noexcept;
    [[nodiscard]] core::Status make_resource_resident(GpuResourceId id) noexcept;
    [[nodiscard]] core::Status evict_resource(GpuResourceId id) noexcept;

    // Heap-level residency & tiled-resource primitives (ADR-033, ADR-044).
    [[nodiscard]] core::Status make_heap_resident(GpuHeapId heap_id) noexcept;
    [[nodiscard]] core::Status evict_heap(GpuHeapId heap_id) noexcept;
    [[nodiscard]] bool is_heap_resident(GpuHeapId heap_id) const noexcept;
    [[nodiscard]] std::vector<GpuHeapId> active_placed_heaps() const;
    [[nodiscard]] std::size_t placed_heap_count() const noexcept;
    [[nodiscard]] ID3D12Heap* native_heap(GpuHeapId heap_id) const noexcept;
    [[nodiscard]] core::Result<GpuHeapId> create_tile_pool_heap(
        std::uint64_t size_bytes,
        bool allow_textures = true) noexcept;
    [[nodiscard]] core::Status retire_tile_pool_heap(
        GpuHeapId heap_id,
        std::span<const memory::FenceDependency> deps = {}) noexcept;

    // Creates a placed buffer aliasing the exact physical [heap, offset] range of an
    // existing placed buffer (for explicit D3D12 Aliasing barrier verification).
    [[nodiscard]] core::Result<GpuResourceId> create_aliased_buffer_in_heap(
        GpuResourceId existing_placed_resource,
        core::ByteSize size,
        bool allow_uav = false,
        std::string_view debug_name = {}) noexcept;

    [[nodiscard]] core::Result<UploadSlice> allocate_upload_slice(
        std::uint64_t size,
        std::uint64_t alignment = 256,
        std::span<const memory::FenceDependency> fence_deps = {}) noexcept;

    // Stamps final fence dependencies onto a previously unsealed upload slice.
    void seal_upload_slice(
        std::uint64_t slice_token,
        std::span<const memory::FenceDependency> fence_deps) noexcept;

    void reclaim_completed_uploads() noexcept;

    [[nodiscard]] core::Result<GpuResourceInfo> query_resource(
        GpuResourceId id) const noexcept;

    [[nodiscard]] ID3D12Resource* native_resource(GpuResourceId id) const noexcept;

    [[nodiscard]] core::Status retire_resource(
        GpuResourceId id,
        std::span<const memory::FenceDependency> deps = {}) noexcept;

    [[nodiscard]] std::size_t active_resource_count() const noexcept;
    [[nodiscard]] GpuMemoryMetrics metrics() const noexcept;
    [[nodiscard]] GpuHeapFragmentationStats fragmentation_stats() const noexcept;
    [[nodiscard]] memory::MemoryFootprintSnapshot memory_footprint(
        std::uint64_t resident_gpu_heap_bytes = 0) const noexcept;
    [[nodiscard]] ResidencyOverheadBreakdown residency_overhead_breakdown(
        std::uint64_t logical_resident_placed_heap_bytes = 0) const noexcept;

    // Must be called after GPU idle + retirement poll so all D3D12 heaps/resources drop cleanly.
    void shutdown() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit GpuMemoryManager(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
