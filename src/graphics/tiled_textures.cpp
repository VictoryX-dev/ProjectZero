// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/tiled_textures.hpp"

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
#include <cstring>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;

// Exact 2D Morton bit interleaving (part1by1) for 8x8 micro-tiles inside 64 KiB standard tiles.
[[nodiscard]] constexpr std::uint32_t part1by1(std::uint32_t n) noexcept {
    n &= 0x0000FFFFu;
    n = (n ^ (n << 8u)) & 0x00FF00FFu;
    n = (n ^ (n << 4u)) & 0x0F0F0F0Fu;
    n = (n ^ (n << 2u)) & 0x33333333u;
    n = (n ^ (n << 1u)) & 0x55555555u;
    return n;
}

[[nodiscard]] constexpr std::uint32_t morton2d_8x8(std::uint32_t x, std::uint32_t y) noexcept {
    return part1by1(x & 7u) | (part1by1(y & 7u) << 1u);
}

void set_debug_name_utf8(ID3D12Object* obj, std::string_view name) noexcept {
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

[[nodiscard]] std::size_t morton_element_offset_in_tile(
    std::uint32_t local_x,
    std::uint32_t local_y,
    std::uint32_t tile_width_elements,
    std::uint32_t bytes_per_element) noexcept {
    const std::uint32_t micro_tiles_x = tile_width_elements / 8u;
    const std::uint32_t mx = local_x >> 3u;
    const std::uint32_t my = local_y >> 3u;
    const std::uint32_t micro_idx = my * micro_tiles_x + mx;
    const std::uint32_t elem_in_micro = morton2d_8x8(local_x, local_y);
    return static_cast<std::size_t>(micro_idx * 64u + elem_in_micro) *
           static_cast<std::size_t>(bytes_per_element);
}

}  // namespace

// =============================================================================
// Pure CPU Standard 64 KiB Morton Detiling & Packed 16-bit Conversion (ADR-044)
// =============================================================================

core::Result<MortonTileLayoutInfo> query_morton_64kb_layout(
    GuestTextureFormat format,
    std::uint32_t width,
    std::uint32_t height) noexcept {
    auto info_r = validate_texture_format_and_layout(
        format, GuestTextureLayout::Standard64KB_MortonTiled, width, height, true);
    if (!info_r.has_value()) {
        return std::unexpected(info_r.error());
    }
    const auto& info = *info_r;

    const std::uint32_t elements_x = (width + info.block_width - 1u) / info.block_width;
    const std::uint32_t elements_y = (height + info.block_height - 1u) / info.block_height;

    std::uint32_t tile_w = 0u;
    std::uint32_t tile_h = 0u;
    switch (info.bytes_per_block_or_pixel) {
        case 4u:
            tile_w = 128u;
            tile_h = 128u;
            break;
        case 8u:
            tile_w = 128u;
            tile_h = 64u;
            break;
        case 16u:
            tile_w = 64u;
            tile_h = 64u;
            break;
        default:
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "unsupported element byte size for Standard64KB_MortonTiled"));
    }

    const std::uint32_t tiles_x = (elements_x + tile_w - 1u) / tile_w;
    const std::uint32_t tiles_y = (elements_y + tile_h - 1u) / tile_h;
    const std::uint64_t total_tiles =
        static_cast<std::uint64_t>(tiles_x) * static_cast<std::uint64_t>(tiles_y);
    const std::uint64_t total_tiled_bytes = total_tiles * static_cast<std::uint64_t>(kStandardTileBytes);

    const std::uint64_t row_bytes =
        static_cast<std::uint64_t>(elements_x) * static_cast<std::uint64_t>(info.bytes_per_block_or_pixel);
    const std::uint64_t aligned_pitch = (row_bytes + 255ULL) & ~255ULL;
    if (aligned_pitch > 0xFFFFFFFFULL) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "Morton linear row pitch exceeds uint32_t range"));
    }

    return MortonTileLayoutInfo{
        .format = format,
        .width = width,
        .height = height,
        .block_width = info.block_width,
        .block_height = info.block_height,
        .elements_x = elements_x,
        .elements_y = elements_y,
        .bytes_per_element = info.bytes_per_block_or_pixel,
        .tile_width_elements = tile_w,
        .tile_height_elements = tile_h,
        .tiles_x = tiles_x,
        .tiles_y = tiles_y,
        .total_tiled_bytes = total_tiled_bytes,
        .aligned_linear_row_pitch = static_cast<std::uint32_t>(aligned_pitch),
        .total_linear_bytes = aligned_pitch * static_cast<std::uint64_t>(elements_y),
    };
}

core::Result<std::vector<std::byte>> encode_linear_to_morton_64kb(
    GuestTextureFormat format,
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::byte> linear_src,
    std::uint32_t linear_row_pitch) noexcept {
    auto layout_r = query_morton_64kb_layout(format, width, height);
    if (!layout_r.has_value()) {
        return std::unexpected(layout_r.error());
    }
    const auto& lay = *layout_r;

    const std::uint64_t min_row_bytes =
        static_cast<std::uint64_t>(lay.elements_x) * static_cast<std::uint64_t>(lay.bytes_per_element);
    if (linear_row_pitch < min_row_bytes) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "linear_row_pitch smaller than packed row bytes"));
    }
    const std::uint64_t required_src =
        static_cast<std::uint64_t>(lay.elements_y - 1u) * static_cast<std::uint64_t>(linear_row_pitch) +
        min_row_bytes;
    if (linear_src.size() < required_src) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "linear_src buffer smaller than texture dimensions * linear_row_pitch"));
    }

    try {
        std::vector<std::byte> out(static_cast<std::size_t>(lay.total_tiled_bytes), std::byte{0});
        for (std::uint32_t ey = 0; ey < lay.elements_y; ++ey) {
            const std::uint32_t ty = ey / lay.tile_height_elements;
            const std::uint32_t ly = ey % lay.tile_height_elements;
            const std::size_t src_row = static_cast<std::size_t>(ey) * static_cast<std::size_t>(linear_row_pitch);

            for (std::uint32_t ex = 0; ex < lay.elements_x; ++ex) {
                const std::uint32_t tx = ex / lay.tile_width_elements;
                const std::uint32_t lx = ex % lay.tile_width_elements;
                const std::size_t tile_base =
                    (static_cast<std::size_t>(ty) * static_cast<std::size_t>(lay.tiles_x) +
                     static_cast<std::size_t>(tx)) *
                    static_cast<std::size_t>(kStandardTileBytes);
                const std::size_t dst_off =
                    tile_base + morton_element_offset_in_tile(
                                    lx, ly, lay.tile_width_elements, lay.bytes_per_element);
                const std::size_t src_off =
                    src_row + static_cast<std::size_t>(ex) * static_cast<std::size_t>(lay.bytes_per_element);
                std::memcpy(out.data() + dst_off, linear_src.data() + src_off, lay.bytes_per_element);
            }
        }
        return out;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate 64 KiB Morton-tiled texture buffer"));
    }
}

core::Result<std::vector<std::byte>> detile_morton_64kb_to_d3d12_linear(
    GuestTextureFormat format,
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::byte> morton_src,
    std::uint32_t& out_aligned_row_pitch) noexcept {
    auto layout_r = query_morton_64kb_layout(format, width, height);
    if (!layout_r.has_value()) {
        return std::unexpected(layout_r.error());
    }
    const auto& lay = *layout_r;

    if (morton_src.size() < lay.total_tiled_bytes) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "morton_src buffer smaller than required 64 KiB tile count"));
    }

    try {
        std::vector<std::byte> out(static_cast<std::size_t>(lay.total_linear_bytes), std::byte{0});
        for (std::uint32_t ey = 0; ey < lay.elements_y; ++ey) {
            const std::uint32_t ty = ey / lay.tile_height_elements;
            const std::uint32_t ly = ey % lay.tile_height_elements;
            const std::size_t dst_row =
                static_cast<std::size_t>(ey) * static_cast<std::size_t>(lay.aligned_linear_row_pitch);

            for (std::uint32_t ex = 0; ex < lay.elements_x; ++ex) {
                const std::uint32_t tx = ex / lay.tile_width_elements;
                const std::uint32_t lx = ex % lay.tile_width_elements;
                const std::size_t tile_base =
                    (static_cast<std::size_t>(ty) * static_cast<std::size_t>(lay.tiles_x) +
                     static_cast<std::size_t>(tx)) *
                    static_cast<std::size_t>(kStandardTileBytes);
                const std::size_t src_off =
                    tile_base + morton_element_offset_in_tile(
                                    lx, ly, lay.tile_width_elements, lay.bytes_per_element);
                const std::size_t dst_off =
                    dst_row + static_cast<std::size_t>(ex) * static_cast<std::size_t>(lay.bytes_per_element);
                std::memcpy(out.data() + dst_off, morton_src.data() + src_off, lay.bytes_per_element);
            }
        }
        out_aligned_row_pitch = lay.aligned_linear_row_pitch;
        return out;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate D3D12 linear detile output buffer"));
    }
}

core::Result<std::vector<std::byte>> convert_packed_format_to_rgba8(
    GuestTextureFormat src_format,
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::byte> packed_src) noexcept {
    if (width == 0u || height == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "convert_packed_format_to_rgba8 requires non-zero dimensions"));
    }
    if (src_format != GuestTextureFormat::B5G6R5_UNORM &&
        src_format != GuestTextureFormat::B5G5R5A1_UNORM &&
        src_format != GuestTextureFormat::B4G4R4A4_UNORM) {
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedResourceFormatOrLayout,
            core::ErrorCategory::UnsupportedFeature,
            "pz_graphics::TiledTextures",
            "unsupported source format for packed 16-bit -> RGBA8 conversion",
            static_cast<std::uint64_t>(src_format));
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "unsupported source format for packed 16-bit -> RGBA8 conversion"));
    }

    const std::uint64_t pixel_count =
        static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
    const std::uint64_t required_src_bytes = pixel_count * 2ULL;
    if (packed_src.size() < required_src_bytes) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "packed_src buffer smaller than width * height * 2 bytes"));
    }

    try {
        std::vector<std::byte> out(static_cast<std::size_t>(pixel_count * 4ULL));
        const auto* src_bytes = reinterpret_cast<const std::uint8_t*>(packed_src.data());
        auto* dst = reinterpret_cast<std::uint8_t*>(out.data());

        for (std::uint64_t i = 0; i < pixel_count; ++i) {
            const std::uint16_t p = static_cast<std::uint16_t>(
                static_cast<std::uint16_t>(src_bytes[i * 2u]) |
                (static_cast<std::uint16_t>(src_bytes[i * 2u + 1u]) << 8u));
            std::uint8_t r = 0, g = 0, b = 0, a = 255;

            if (src_format == GuestTextureFormat::B5G6R5_UNORM) {
                const auto b5 = static_cast<std::uint8_t>(p & 0x1Fu);
                const auto g6 = static_cast<std::uint8_t>((p >> 5u) & 0x3Fu);
                const auto r5 = static_cast<std::uint8_t>((p >> 11u) & 0x1Fu);
                r = static_cast<std::uint8_t>((r5 << 3u) | (r5 >> 2u));
                g = static_cast<std::uint8_t>((g6 << 2u) | (g6 >> 4u));
                b = static_cast<std::uint8_t>((b5 << 3u) | (b5 >> 2u));
                a = 255u;
            } else if (src_format == GuestTextureFormat::B5G5R5A1_UNORM) {
                const auto b5 = static_cast<std::uint8_t>(p & 0x1Fu);
                const auto g5 = static_cast<std::uint8_t>((p >> 5u) & 0x1Fu);
                const auto r5 = static_cast<std::uint8_t>((p >> 10u) & 0x1Fu);
                const auto a1 = static_cast<std::uint8_t>((p >> 15u) & 0x1u);
                r = static_cast<std::uint8_t>((r5 << 3u) | (r5 >> 2u));
                g = static_cast<std::uint8_t>((g5 << 3u) | (g5 >> 2u));
                b = static_cast<std::uint8_t>((b5 << 3u) | (b5 >> 2u));
                a = a1 ? 255u : 0u;
            } else {
                // B4G4R4A4_UNORM
                const auto b4 = static_cast<std::uint8_t>(p & 0x0Fu);
                const auto g4 = static_cast<std::uint8_t>((p >> 4u) & 0x0Fu);
                const auto r4 = static_cast<std::uint8_t>((p >> 8u) & 0x0Fu);
                const auto a4 = static_cast<std::uint8_t>((p >> 12u) & 0x0Fu);
                r = static_cast<std::uint8_t>((r4 << 4u) | r4);
                g = static_cast<std::uint8_t>((g4 << 4u) | g4);
                b = static_cast<std::uint8_t>((b4 << 4u) | b4);
                a = static_cast<std::uint8_t>((a4 << 4u) | a4);
            }

            dst[i * 4u + 0u] = r;
            dst[i * 4u + 1u] = g;
            dst[i * 4u + 2u] = b;
            dst[i * 4u + 3u] = a;
        }
        return out;
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate RGBA8 conversion output buffer"));
    }
}

// =============================================================================
// Native D3D12 Reserved (Virtual Tiled) Texture Manager (ADR-044)
// =============================================================================

struct TiledTextureManager::Impl {
    struct Entry {
        ReservedTiledTextureInfo info{};
        ComPtr<ID3D12Resource> resource{};
    };

    D3d12DeviceContext& device;
    GpuMemoryManager& gpu_memory;
    memory::RetirementManager& retirement;
    TiledResourcesTier tier{TiledResourcesTier::NotSupported};

    mutable std::mutex mutex{};
    std::unordered_map<std::uint64_t, Entry> entries{};
    std::atomic<std::uint64_t> next_id{1};
    std::atomic<std::uint64_t> next_retire_key{1};
    std::atomic<std::uint64_t> total_mapped_tiles{0};
    std::atomic<std::uint64_t> total_unmapped_tiles{0};
    std::atomic<std::uint64_t> update_tile_mappings_calls{0};
    std::atomic<std::uint64_t> copy_tiles_calls{0};

    Impl(D3d12DeviceContext& d, GpuMemoryManager& gm, memory::RetirementManager& ret, TiledResourcesTier t) noexcept
        : device(d), gpu_memory(gm), retirement(ret), tier(t) {}
};

void TiledTextureManager::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

TiledTextureManager::TiledTextureManager(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

TiledTextureManager::~TiledTextureManager() noexcept {
    shutdown();
}

TiledResourcesTier TiledTextureManager::probe_tiled_resources_tier(
    const D3d12DeviceContext& device) noexcept {
    ID3D12Device* dev = device.native_device();
    if (dev == nullptr) {
        return TiledResourcesTier::NotSupported;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
    if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts)))) {
        return TiledResourcesTier::NotSupported;
    }
    switch (opts.TiledResourcesTier) {
        case D3D12_TILED_RESOURCES_TIER_1: return TiledResourcesTier::Tier1;
        case D3D12_TILED_RESOURCES_TIER_2: return TiledResourcesTier::Tier2;
        case D3D12_TILED_RESOURCES_TIER_3: return TiledResourcesTier::Tier3;
        case D3D12_TILED_RESOURCES_TIER_4: return TiledResourcesTier::Tier4;
        default:
            return (opts.TiledResourcesTier > D3D12_TILED_RESOURCES_TIER_4)
                       ? TiledResourcesTier::Tier4
                       : TiledResourcesTier::NotSupported;
    }
}

core::Result<std::unique_ptr<TiledTextureManager>> TiledTextureManager::create(
    D3d12DeviceContext& device,
    GpuMemoryManager& gpu_memory,
    memory::RetirementManager& retirement) noexcept {
    if (device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "TiledTextureManager requires valid D3d12DeviceContext"));
    }
    const TiledResourcesTier t = probe_tiled_resources_tier(device);
    std::unique_ptr<Impl, ImplDeleter> impl(new (std::nothrow) Impl(device, gpu_memory, retirement, t));
    if (!impl) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate TiledTextureManager::Impl"));
    }
    try {
        return std::unique_ptr<TiledTextureManager>(new TiledTextureManager(std::move(impl)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate TiledTextureManager"));
    }
}

TiledResourcesTier TiledTextureManager::tier() const noexcept {
    return impl_ ? impl_->tier : TiledResourcesTier::NotSupported;
}

core::Result<ReservedTiledTextureId> TiledTextureManager::create_reserved_tiled_texture_2d(
    const ReservedTiledTextureDesc& desc) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "TiledTextureManager is not initialized"));
    }
    if (impl_->tier == TiledResourcesTier::NotSupported) {
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedResourceFormatOrLayout,
            core::ErrorCategory::UnsupportedFeature,
            "pz_graphics::TiledTextureManager",
            "host GPU does not support D3D12 Tiled Resources (Reserved Resources)");
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "host GPU does not support D3D12 Tiled Resources"));
    }
    if (desc.width == 0u || desc.height == 0u || desc.mip_levels == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "ReservedTiledTextureDesc requires non-zero width, height, and mip_levels"));
    }

    D3D12_RESOURCE_DESC rdesc{};
    rdesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rdesc.Alignment = 0;
    rdesc.Width = desc.width;
    rdesc.Height = desc.height;
    rdesc.DepthOrArraySize = 1;
    rdesc.MipLevels = desc.mip_levels;
    rdesc.Format = static_cast<DXGI_FORMAT>(desc.dxgi_format);
    rdesc.SampleDesc = {1, 0};
    rdesc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    rdesc.Flags = desc.allow_uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                                 : D3D12_RESOURCE_FLAG_NONE;

    ComPtr<ID3D12Resource> res;
    const HRESULT hr = impl_->device.native_device()->CreateReservedResource(
        &rdesc,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        IID_PPV_ARGS(&res));
    if (FAILED(hr) || !res) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Device::CreateReservedResource failed",
            static_cast<std::uint32_t>(hr)));
    }
    set_debug_name_utf8(res.Get(), desc.debug_name);

    UINT num_tiles_total = 0;
    D3D12_PACKED_MIP_INFO packed_info{};
    D3D12_TILE_SHAPE tile_shape{};
    UINT subresource_tiling_count = 1;
    D3D12_SUBRESOURCE_TILING mip0_tiling{};
    impl_->device.native_device()->GetResourceTiling(
        res.Get(),
        &num_tiles_total,
        &packed_info,
        &tile_shape,
        &subresource_tiling_count,
        0,
        &mip0_tiling);

    const ReservedTiledTextureId id{impl_->next_id.fetch_add(1, std::memory_order_relaxed)};
    ReservedTiledTextureInfo info{};
    info.id = id;
    info.resource = res.Get();
    info.width = desc.width;
    info.height = desc.height;
    info.dxgi_format = desc.dxgi_format;
    info.mip_levels = desc.mip_levels;
    info.num_tiles_total = num_tiles_total;
    info.tile_width_in_texels = tile_shape.WidthInTexels;
    info.tile_height_in_texels = tile_shape.HeightInTexels;
    info.tiles_x = mip0_tiling.WidthInTiles;
    info.tiles_y = mip0_tiling.HeightInTiles;
    info.standard_mip_count = packed_info.NumStandardMips;
    info.packed_mip_count = packed_info.NumPackedMips;
    info.mapped_tile_count = 0u;

    {
        std::lock_guard lock(impl_->mutex);
        try {
            impl_->entries.emplace(id.value(), Impl::Entry{info, std::move(res)});
        } catch (...) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "failed to register ReservedTiledTexture entry"));
        }
    }
    return id;
}

core::Status TiledTextureManager::map_tiles_to_heap(
    ReservedTiledTextureId id,
    GpuQueueContext& queue,
    std::span<const TileMappingOp> mappings) noexcept {
    if (!impl_ || !id.is_valid() || mappings.empty() || queue.native_queue() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid arguments for TiledTextureManager::map_tiles_to_heap"));
    }

    ComPtr<ID3D12Resource> res;
    ReservedTiledTextureInfo tex_info{};
    {
        std::lock_guard lock(impl_->mutex);
        const auto it = impl_->entries.find(id.value());
        if (it == impl_->entries.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "unknown ReservedTiledTextureId"));
        }
        res = it->second.resource;
        tex_info = it->second.info;
    }

    auto validate_subresource_tile_box = [&](
        std::uint32_t subresource,
        std::uint32_t tile_x,
        std::uint32_t tile_y,
        std::uint32_t tile_count_x,
        std::uint32_t tile_count_y,
        std::uint64_t& out_tile_count) noexcept -> core::Status {
        if (subresource >= tex_info.mip_levels ||
            tile_count_x == 0u || tile_count_y == 0u || tile_count_y > 0xFFFFu) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "invalid subresource or tile region dimensions for UpdateTileMappings"));
        }
        const std::uint64_t tc64 =
            static_cast<std::uint64_t>(tile_count_x) * static_cast<std::uint64_t>(tile_count_y);
        if (tc64 == 0ULL || tc64 > 0xFFFFFFFFULL || tc64 > tex_info.num_tiles_total) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds,
                "tile count overflows uint32_t or exceeds resource total tile count"));
        }
        std::uint32_t sub_w = tex_info.tiles_x;
        std::uint32_t sub_h = tex_info.tiles_y;
        if (subresource > 0u) {
            UINT dummy_total = 0;
            D3D12_PACKED_MIP_INFO packed{};
            D3D12_TILE_SHAPE shape{};
            UINT sub_cnt = 1;
            D3D12_SUBRESOURCE_TILING sub_tiling{};
            impl_->device.native_device()->GetResourceTiling(
                res.Get(), &dummy_total, &packed, &shape, &sub_cnt, subresource, &sub_tiling);
            sub_w = sub_tiling.WidthInTiles;
            sub_h = sub_tiling.HeightInTiles;
        }
        if (static_cast<std::uint64_t>(tile_x) + static_cast<std::uint64_t>(tile_count_x) > sub_w ||
            static_cast<std::uint64_t>(tile_y) + static_cast<std::uint64_t>(tile_count_y) > sub_h) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds,
                "tile coordinates exceed subresource tile bounds"));
        }
        out_tile_count = tc64;
        return {};
    };

    // Fail-closed pre-validation of ALL mappings before touching GPU page tables.
    std::vector<ID3D12Heap*> resolved_heaps;
    try {
        resolved_heaps.reserve(mappings.size());
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate heap lookup table for map_tiles_to_heap"));
    }
    for (const auto& op : mappings) {
        std::uint64_t tc64 = 0;
        if (auto vst = validate_subresource_tile_box(
                op.subresource, op.tile_x, op.tile_y, op.tile_count_x, op.tile_count_y, tc64);
            !vst.has_value()) {
            return vst;
        }
        ID3D12Heap* heap = impl_->gpu_memory.native_heap(op.heap_id);
        if (heap == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "TileMappingOp references unknown GpuHeapId"));
        }
        const std::uint64_t heap_tile_capacity = heap->GetDesc().SizeInBytes / kStandardTileBytes;
        if (static_cast<std::uint64_t>(op.heap_tile_offset) + tc64 > heap_tile_capacity) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds,
                "TileMappingOp heap_tile_offset + tile_count exceeds tile pool heap capacity"));
        }
        resolved_heaps.push_back(heap);
    }

    std::uint64_t mapped_delta = 0;
    for (std::size_t idx = 0; idx < mappings.size(); ++idx) {
        const auto& op = mappings[idx];
        ID3D12Heap* heap = resolved_heaps[idx];

        D3D12_TILED_RESOURCE_COORDINATE coord{};
        coord.X = op.tile_x;
        coord.Y = op.tile_y;
        coord.Z = 0;
        coord.Subresource = op.subresource;

        const UINT tile_count = op.tile_count_x * op.tile_count_y;
        D3D12_TILE_REGION_SIZE region{};
        region.NumTiles = tile_count;
        region.UseBox = TRUE;
        region.Width = op.tile_count_x;
        region.Height = static_cast<UINT16>(op.tile_count_y);
        region.Depth = 1;

        const D3D12_TILE_RANGE_FLAGS range_flag = D3D12_TILE_RANGE_FLAG_NONE;
        const UINT heap_offset = op.heap_tile_offset;
        const UINT range_tile_count = tile_count;

        queue.native_queue()->UpdateTileMappings(
            res.Get(),
            1,
            &coord,
            &region,
            heap,
            1,
            &range_flag,
            &heap_offset,
            &range_tile_count,
            D3D12_TILE_MAPPING_FLAG_NONE);

        mapped_delta += tile_count;
        impl_->update_tile_mappings_calls.fetch_add(1, std::memory_order_relaxed);
    }

    impl_->total_mapped_tiles.fetch_add(mapped_delta, std::memory_order_relaxed);
    {
        std::lock_guard lock(impl_->mutex);
        if (auto it = impl_->entries.find(id.value()); it != impl_->entries.end()) {
            it->second.info.mapped_tile_count += static_cast<std::uint32_t>(mapped_delta);
        }
    }
    return {};
}

core::Status TiledTextureManager::unmap_tiles(
    ReservedTiledTextureId id,
    GpuQueueContext& queue,
    std::uint32_t subresource,
    std::uint32_t tile_x,
    std::uint32_t tile_y,
    std::uint32_t tile_count_x,
    std::uint32_t tile_count_y) noexcept {
    if (!impl_ || !id.is_valid() || queue.native_queue() == nullptr ||
        tile_count_x == 0u || tile_count_y == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid arguments for TiledTextureManager::unmap_tiles"));
    }

    ComPtr<ID3D12Resource> res;
    ReservedTiledTextureInfo tex_info{};
    {
        std::lock_guard lock(impl_->mutex);
        const auto it = impl_->entries.find(id.value());
        if (it == impl_->entries.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "unknown ReservedTiledTextureId"));
        }
        res = it->second.resource;
        tex_info = it->second.info;
    }

    if (subresource >= tex_info.mip_levels || tile_count_y > 0xFFFFu) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid subresource or tile_count_y for unmap_tiles"));
    }
    const std::uint64_t tc64 =
        static_cast<std::uint64_t>(tile_count_x) * static_cast<std::uint64_t>(tile_count_y);
    if (tc64 == 0ULL || tc64 > 0xFFFFFFFFULL || tc64 > tex_info.num_tiles_total) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "unmap_tiles tile count overflows uint32_t or exceeds resource total tile count"));
    }
    std::uint32_t sub_w = tex_info.tiles_x;
    std::uint32_t sub_h = tex_info.tiles_y;
    if (subresource > 0u) {
        UINT dummy_total = 0;
        D3D12_PACKED_MIP_INFO packed{};
        D3D12_TILE_SHAPE shape{};
        UINT sub_cnt = 1;
        D3D12_SUBRESOURCE_TILING sub_tiling{};
        impl_->device.native_device()->GetResourceTiling(
            res.Get(), &dummy_total, &packed, &shape, &sub_cnt, subresource, &sub_tiling);
        sub_w = sub_tiling.WidthInTiles;
        sub_h = sub_tiling.HeightInTiles;
    }
    if (static_cast<std::uint64_t>(tile_x) + static_cast<std::uint64_t>(tile_count_x) > sub_w ||
        static_cast<std::uint64_t>(tile_y) + static_cast<std::uint64_t>(tile_count_y) > sub_h) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "unmap_tiles coordinates exceed subresource tile bounds"));
    }

    D3D12_TILED_RESOURCE_COORDINATE coord{};
    coord.X = tile_x;
    coord.Y = tile_y;
    coord.Z = 0;
    coord.Subresource = subresource;

    const UINT tile_count = static_cast<UINT>(tc64);
    D3D12_TILE_REGION_SIZE region{};
    region.NumTiles = tile_count;
    region.UseBox = TRUE;
    region.Width = tile_count_x;
    region.Height = static_cast<UINT16>(tile_count_y);
    region.Depth = 1;

    const D3D12_TILE_RANGE_FLAGS range_flag = D3D12_TILE_RANGE_FLAG_NULL;
    const UINT range_tile_count = tile_count;

    queue.native_queue()->UpdateTileMappings(
        res.Get(),
        1,
        &coord,
        &region,
        nullptr,
        1,
        &range_flag,
        nullptr,
        &range_tile_count,
        D3D12_TILE_MAPPING_FLAG_NONE);

    impl_->update_tile_mappings_calls.fetch_add(1, std::memory_order_relaxed);
    impl_->total_unmapped_tiles.fetch_add(tile_count, std::memory_order_relaxed);
    {
        std::lock_guard lock(impl_->mutex);
        if (auto it = impl_->entries.find(id.value()); it != impl_->entries.end()) {
            auto& cur = it->second.info.mapped_tile_count;
            cur = (cur >= tile_count) ? (cur - tile_count) : 0u;
        }
    }
    return {};
}

core::Status TiledTextureManager::copy_tiles(
    ReservedTiledTextureId id,
    ICommandRecorder& recorder,
    std::uint32_t subresource,
    std::uint32_t tile_x,
    std::uint32_t tile_y,
    std::uint32_t tile_count_x,
    std::uint32_t tile_count_y,
    ID3D12Resource* linear_buffer,
    std::uint64_t buffer_offset,
    bool buffer_to_texture) noexcept {
    if (!impl_ || !id.is_valid() || linear_buffer == nullptr ||
        recorder.native_command_list() == nullptr ||
        tile_count_x == 0u || tile_count_y == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid arguments for TiledTextureManager::copy_tiles"));
    }

    ID3D12Resource* res = native_resource(id);
    if (res == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "unknown ReservedTiledTextureId"));
    }

    recorder.flush_barriers();

    D3D12_TILED_RESOURCE_COORDINATE coord{};
    coord.X = tile_x;
    coord.Y = tile_y;
    coord.Z = 0;
    coord.Subresource = subresource;

    D3D12_TILE_REGION_SIZE region{};
    region.NumTiles = tile_count_x * tile_count_y;
    region.UseBox = TRUE;
    region.Width = tile_count_x;
    region.Height = static_cast<UINT16>(tile_count_y);
    region.Depth = 1;

    const D3D12_TILE_COPY_FLAGS copy_flags =
        buffer_to_texture ? D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE
                          : D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER;

    recorder.native_command_list()->CopyTiles(
        res,
        &coord,
        &region,
        linear_buffer,
        buffer_offset,
        copy_flags);

    impl_->copy_tiles_calls.fetch_add(1, std::memory_order_relaxed);
    return {};
}

core::Result<ReservedTiledTextureInfo> TiledTextureManager::query_texture(
    ReservedTiledTextureId id) const noexcept {
    if (!impl_ || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid ReservedTiledTextureId"));
    }
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->entries.find(id.value());
    if (it == impl_->entries.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "unknown ReservedTiledTextureId"));
    }
    return it->second.info;
}

ID3D12Resource* TiledTextureManager::native_resource(ReservedTiledTextureId id) const noexcept {
    if (!impl_ || !id.is_valid()) {
        return nullptr;
    }
    std::lock_guard lock(impl_->mutex);
    const auto it = impl_->entries.find(id.value());
    return (it != impl_->entries.end()) ? it->second.resource.Get() : nullptr;
}

core::Status TiledTextureManager::retire_texture(
    ReservedTiledTextureId id,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid ReservedTiledTextureId"));
    }

    ComPtr<ID3D12Resource> res;
    {
        std::lock_guard lock(impl_->mutex);
        const auto it = impl_->entries.find(id.value());
        if (it == impl_->entries.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "unknown ReservedTiledTextureId"));
        }
        res = std::move(it->second.resource);
        impl_->entries.erase(it);
    }

    const std::uint64_t rkey =
        0x0700000000000000ULL | impl_->next_retire_key.fetch_add(1, std::memory_order_relaxed);
    ID3D12Resource* raw = res.Detach();
    auto st = impl_->retirement.retire(
        rkey,
        deps,
        [raw]() noexcept {
            if (raw != nullptr) {
                raw->Release();
            }
        });
    if (!st.has_value()) {
        if (raw != nullptr) {
            raw->Release();
        }
        return std::unexpected(st.error());
    }
    return {};
}

TiledTextureManagerMetrics TiledTextureManager::metrics() const noexcept {
    TiledTextureManagerMetrics m{};
    if (!impl_) {
        return m;
    }
    m.tier = impl_->tier;
    {
        std::lock_guard lock(impl_->mutex);
        m.active_reserved_textures = static_cast<std::uint32_t>(impl_->entries.size());
    }
    m.total_mapped_tiles = impl_->total_mapped_tiles.load(std::memory_order_relaxed);
    m.total_unmapped_tiles = impl_->total_unmapped_tiles.load(std::memory_order_relaxed);
    m.update_tile_mappings_calls = impl_->update_tile_mappings_calls.load(std::memory_order_relaxed);
    m.copy_tiles_calls = impl_->copy_tiles_calls.load(std::memory_order_relaxed);
    return m;
}

void TiledTextureManager::shutdown() noexcept {
    if (!impl_) {
        return;
    }
    std::lock_guard lock(impl_->mutex);
    impl_->entries.clear();
}

}  // namespace pz::graphics
