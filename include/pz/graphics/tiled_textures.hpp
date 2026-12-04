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
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/format_compatibility.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/gpu_queues.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::graphics {

// =============================================================================
// Milestone 9 Standard 64 KiB Morton Detiling, Packed 16-bit Conversion &
// Native D3D12 Reserved (Virtual Tiled) Resources (ADR-044)
// =============================================================================

inline constexpr std::uint32_t kStandardTileBytes = 65536u;  // 64 KiB D3D12 standard tile

enum class TiledResourcesTier : std::uint8_t {
    NotSupported = 0,
    Tier1 = 1,
    Tier2 = 2,
    Tier3 = 3,
    Tier4 = 4,
};

struct MortonTileLayoutInfo {
    GuestTextureFormat format{GuestTextureFormat::Unknown};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t block_width{1};
    std::uint32_t block_height{1};
    std::uint32_t elements_x{0};        // texels or 4x4 BC blocks horizontally
    std::uint32_t elements_y{0};        // texels or 4x4 BC blocks vertically
    std::uint32_t bytes_per_element{0}; // 4 (RGBA8), 8 (RGBA16F/BC1), 16 (BC7)
    std::uint32_t tile_width_elements{0};
    std::uint32_t tile_height_elements{0};
    std::uint32_t tiles_x{0};
    std::uint32_t tiles_y{0};
    std::uint64_t total_tiled_bytes{0};
    std::uint32_t aligned_linear_row_pitch{0};  // 256-byte D3D12 row pitch alignment
    std::uint64_t total_linear_bytes{0};
};

// Pure CPU deterministic Standard 64 KiB 2D Morton (Z-order) tile layout & detiling APIs.
// Supports RGBA8_UNORM, RGBA8_UNORM_SRGB, RGBA16_FLOAT, BC1_UNORM, BC1_UNORM_SRGB,
// BC7_UNORM, BC7_UNORM_SRGB. Proprietary console swizzles remain rejected (ADR-038/044).
[[nodiscard]] core::Result<MortonTileLayoutInfo> query_morton_64kb_layout(
    GuestTextureFormat format,
    std::uint32_t width,
    std::uint32_t height) noexcept;

[[nodiscard]] core::Result<std::vector<std::byte>> encode_linear_to_morton_64kb(
    GuestTextureFormat format,
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::byte> linear_src,
    std::uint32_t linear_row_pitch) noexcept;

[[nodiscard]] core::Result<std::vector<std::byte>> detile_morton_64kb_to_d3d12_linear(
    GuestTextureFormat format,
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::byte> morton_src,
    std::uint32_t& out_aligned_row_pitch) noexcept;

// Deterministic packed 16-bit -> RGBA8_UNORM conversion (B5G6R5_UNORM, B5G5R5A1_UNORM,
// B4G4R4A4_UNORM). Output is tightly packed width * height * 4 bytes.
[[nodiscard]] core::Result<std::vector<std::byte>> convert_packed_format_to_rgba8(
    GuestTextureFormat src_format,
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::byte> packed_src) noexcept;

// =============================================================================
// Native D3D12 Reserved (Virtual Tiled) Texture Manager (64 KiB Tile Pools)
// =============================================================================

struct ReservedTiledTextureTag {};
using ReservedTiledTextureId = core::StrongId<ReservedTiledTextureTag, std::uint64_t>;

struct ReservedTiledTextureDesc {
    std::uint32_t width{256};
    std::uint32_t height{256};
    std::uint32_t dxgi_format{28u};  // DXGI_FORMAT_R8G8B8A8_UNORM
    std::uint16_t mip_levels{1};
    bool allow_uav{false};
    std::string_view debug_name{};
};

struct ReservedTiledTextureInfo {
    ReservedTiledTextureId id{};
    ID3D12Resource* resource{nullptr};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t dxgi_format{0};
    std::uint16_t mip_levels{1};
    std::uint32_t num_tiles_total{0};
    std::uint32_t tile_width_in_texels{0};
    std::uint32_t tile_height_in_texels{0};
    std::uint32_t tiles_x{0};
    std::uint32_t tiles_y{0};
    std::uint32_t standard_mip_count{0};
    std::uint32_t packed_mip_count{0};
    std::uint32_t mapped_tile_count{0};
};

struct TileMappingOp {
    std::uint32_t subresource{0};
    std::uint32_t tile_x{0};
    std::uint32_t tile_y{0};
    std::uint32_t tile_count_x{1};
    std::uint32_t tile_count_y{1};
    GpuHeapId heap_id{};
    std::uint32_t heap_tile_offset{0};
};

struct TiledTextureManagerMetrics {
    TiledResourcesTier tier{TiledResourcesTier::NotSupported};
    std::uint32_t active_reserved_textures{0};
    std::uint64_t total_mapped_tiles{0};
    std::uint64_t total_unmapped_tiles{0};
    std::uint64_t update_tile_mappings_calls{0};
    std::uint64_t copy_tiles_calls{0};
};

class TiledTextureManager {
public:
    [[nodiscard]] static TiledResourcesTier probe_tiled_resources_tier(
        const D3d12DeviceContext& device) noexcept;

    [[nodiscard]] static core::Result<std::unique_ptr<TiledTextureManager>> create(
        D3d12DeviceContext& device,
        GpuMemoryManager& gpu_memory,
        memory::RetirementManager& retirement) noexcept;

    ~TiledTextureManager() noexcept;

    TiledTextureManager(const TiledTextureManager&) = delete;
    TiledTextureManager& operator=(const TiledTextureManager&) = delete;

    [[nodiscard]] TiledResourcesTier tier() const noexcept;

    [[nodiscard]] core::Result<ReservedTiledTextureId> create_reserved_tiled_texture_2d(
        const ReservedTiledTextureDesc& desc) noexcept;

    // Maps virtual tiles on a Reserved resource to 64 KiB physical tile slots inside a
    // GpuMemoryManager tile-pool heap via ID3D12CommandQueue::UpdateTileMappings.
    [[nodiscard]] core::Status map_tiles_to_heap(
        ReservedTiledTextureId id,
        GpuQueueContext& queue,
        std::span<const TileMappingOp> mappings) noexcept;

    // Unmaps virtual tiles back to NULL mapping on the specified queue.
    [[nodiscard]] core::Status unmap_tiles(
        ReservedTiledTextureId id,
        GpuQueueContext& queue,
        std::uint32_t subresource,
        std::uint32_t tile_x,
        std::uint32_t tile_y,
        std::uint32_t tile_count_x,
        std::uint32_t tile_count_y) noexcept;

    // Records ID3D12GraphicsCommandList::CopyTiles between a linear buffer and mapped tiles.
    [[nodiscard]] core::Status copy_tiles(
        ReservedTiledTextureId id,
        ICommandRecorder& recorder,
        std::uint32_t subresource,
        std::uint32_t tile_x,
        std::uint32_t tile_y,
        std::uint32_t tile_count_x,
        std::uint32_t tile_count_y,
        ID3D12Resource* linear_buffer,
        std::uint64_t buffer_offset,
        bool buffer_to_texture = true) noexcept;

    [[nodiscard]] core::Result<ReservedTiledTextureInfo> query_texture(
        ReservedTiledTextureId id) const noexcept;

    [[nodiscard]] ID3D12Resource* native_resource(ReservedTiledTextureId id) const noexcept;

    [[nodiscard]] core::Status retire_texture(
        ReservedTiledTextureId id,
        std::span<const memory::FenceDependency> deps = {}) noexcept;

    [[nodiscard]] TiledTextureManagerMetrics metrics() const noexcept;
    void shutdown() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit TiledTextureManager(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
