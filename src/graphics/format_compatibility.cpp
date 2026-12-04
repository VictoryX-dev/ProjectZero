// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/format_compatibility.hpp"

#include "pz/core/compatibility_diagnostics.hpp"

namespace pz::graphics {

namespace {

[[nodiscard]] FormatCompatibilityInfo make_supported_color(
    GuestTextureFormat fmt,
    std::uint32_t bytes_per_pixel,
    bool is_srgb,
    bool supports_rtv,
    bool supports_uav,
    std::string_view name) noexcept {
    const auto dxgi = static_cast<std::uint32_t>(fmt);
    return FormatCompatibilityInfo{
        .guest_format = fmt,
        .dxgi_format = dxgi,
        .resource_typeless_dxgi_format = dxgi,
        .srv_dxgi_format = dxgi,
        .dsv_dxgi_format = 0u,
        .block_width = 1u,
        .block_height = 1u,
        .bytes_per_block_or_pixel = bytes_per_pixel,
        .is_block_compressed = false,
        .is_srgb = is_srgb,
        .is_depth_stencil = false,
        .supports_rtv = supports_rtv,
        .supports_uav = supports_uav,
        .supported = true,
        .name = name,
        .rejection_reason = {},
    };
}

[[nodiscard]] FormatCompatibilityInfo make_supported_bc(
    GuestTextureFormat fmt,
    std::uint32_t bytes_per_block,
    bool is_srgb,
    std::string_view name) noexcept {
    const auto dxgi = static_cast<std::uint32_t>(fmt);
    return FormatCompatibilityInfo{
        .guest_format = fmt,
        .dxgi_format = dxgi,
        .resource_typeless_dxgi_format = dxgi,
        .srv_dxgi_format = dxgi,
        .dsv_dxgi_format = 0u,
        .block_width = 4u,
        .block_height = 4u,
        .bytes_per_block_or_pixel = bytes_per_block,
        .is_block_compressed = true,
        .is_srgb = is_srgb,
        .is_depth_stencil = false,
        .supports_rtv = false,
        .supports_uav = false,
        .supported = true,
        .name = name,
        .rejection_reason = {},
    };
}

[[nodiscard]] FormatCompatibilityInfo make_supported_depth(
    GuestTextureFormat fmt,
    std::uint32_t typeless_dxgi,
    std::uint32_t srv_dxgi,
    std::uint32_t dsv_dxgi,
    std::uint32_t bytes_per_pixel,
    std::string_view name) noexcept {
    return FormatCompatibilityInfo{
        .guest_format = fmt,
        .dxgi_format = static_cast<std::uint32_t>(fmt),
        .resource_typeless_dxgi_format = typeless_dxgi,
        .srv_dxgi_format = srv_dxgi,
        .dsv_dxgi_format = dsv_dxgi,
        .block_width = 1u,
        .block_height = 1u,
        .bytes_per_block_or_pixel = bytes_per_pixel,
        .is_block_compressed = false,
        .is_srgb = false,
        .is_depth_stencil = true,
        .supports_rtv = false,
        .supports_uav = false,
        .supported = true,
        .name = name,
        .rejection_reason = {},
    };
}

[[nodiscard]] FormatCompatibilityInfo make_supported_packed_16bit(
    GuestTextureFormat fmt,
    std::string_view name) noexcept {
    const auto dxgi = static_cast<std::uint32_t>(fmt);
    return FormatCompatibilityInfo{
        .guest_format = fmt,
        .dxgi_format = dxgi,
        .resource_typeless_dxgi_format = 28u,  // Converted to RGBA8_UNORM for universal GPU SRV
        .srv_dxgi_format = 28u,
        .dsv_dxgi_format = 0u,
        .block_width = 1u,
        .block_height = 1u,
        .bytes_per_block_or_pixel = 2u,
        .is_block_compressed = false,
        .is_srgb = false,
        .is_depth_stencil = false,
        .supports_rtv = false,
        .supports_uav = false,
        .supported = true,
        .name = name,
        .rejection_reason = {},
        .requires_software_conversion = true,
    };
}

[[nodiscard]] FormatCompatibilityInfo make_rejected(
    GuestTextureFormat fmt,
    std::string_view name,
    std::string_view reason) noexcept {
    return FormatCompatibilityInfo{
        .guest_format = fmt,
        .dxgi_format = static_cast<std::uint32_t>(fmt),
        .resource_typeless_dxgi_format = 0u,
        .srv_dxgi_format = 0u,
        .dsv_dxgi_format = 0u,
        .block_width = 1u,
        .block_height = 1u,
        .bytes_per_block_or_pixel = 0u,
        .is_block_compressed = false,
        .is_srgb = false,
        .is_depth_stencil = false,
        .supports_rtv = false,
        .supports_uav = false,
        .supported = false,
        .name = name,
        .rejection_reason = reason,
    };
}

}  // namespace

FormatCompatibilityInfo query_format_compatibility(
    GuestTextureFormat format,
    GuestTextureLayout layout) noexcept {
    if (layout == GuestTextureLayout::ConsoleTiledUnsupported) {
        return make_rejected(
            format,
            "ConsoleTiledUnsupported",
            "undocumented console tiled/macro-tiled texture layout is deterministically rejected (ADR-038)");
    }
    if (layout == GuestTextureLayout::PlanarVideoUnsupported) {
        return make_rejected(
            format,
            "PlanarVideoUnsupported",
            "planar YUV video texture layout is deterministically rejected (ADR-038)");
    }

    FormatCompatibilityInfo info{};
    switch (format) {
        case GuestTextureFormat::RGBA32_FLOAT:
            info = make_supported_color(format, 16u, false, true, true, "RGBA32_FLOAT");
            break;
        case GuestTextureFormat::RGBA16_FLOAT:
            info = make_supported_color(format, 8u, false, true, true, "RGBA16_FLOAT");
            break;
        case GuestTextureFormat::R10G10B10A2_UNORM:
            info = make_supported_color(format, 4u, false, true, true, "R10G10B10A2_UNORM");
            break;
        case GuestTextureFormat::R11G11B10_FLOAT:
            info = make_supported_color(format, 4u, false, true, true, "R11G11B10_FLOAT");
            break;
        case GuestTextureFormat::RGBA8_UNORM:
            info = make_supported_color(format, 4u, false, true, true, "RGBA8_UNORM");
            break;
        case GuestTextureFormat::RGBA8_UNORM_SRGB:
            info = make_supported_color(format, 4u, true, true, false, "RGBA8_UNORM_SRGB");
            break;
        case GuestTextureFormat::RG16_FLOAT:
            info = make_supported_color(format, 4u, false, true, true, "RG16_FLOAT");
            break;
        case GuestTextureFormat::R32_FLOAT:
            info = make_supported_color(format, 4u, false, true, true, "R32_FLOAT");
            break;
        case GuestTextureFormat::R32_UINT:
            info = make_supported_color(format, 4u, false, true, true, "R32_UINT");
            break;
        case GuestTextureFormat::R16_FLOAT:
            info = make_supported_color(format, 2u, false, true, true, "R16_FLOAT");
            break;
        case GuestTextureFormat::R16_UNORM:
            info = make_supported_color(format, 2u, false, true, true, "R16_UNORM");
            break;
        case GuestTextureFormat::R16_UINT:
            info = make_supported_color(format, 2u, false, true, true, "R16_UINT");
            break;
        case GuestTextureFormat::R8_UNORM:
            info = make_supported_color(format, 1u, false, true, true, "R8_UNORM");
            break;
        case GuestTextureFormat::BGRA8_UNORM:
            info = make_supported_color(format, 4u, false, true, true, "BGRA8_UNORM");
            break;
        case GuestTextureFormat::BGRA8_UNORM_SRGB:
            info = make_supported_color(format, 4u, true, true, false, "BGRA8_UNORM_SRGB");
            break;

        // Block-compressed formats (4x4 blocks)
        case GuestTextureFormat::BC1_UNORM:
            info = make_supported_bc(format, 8u, false, "BC1_UNORM");
            break;
        case GuestTextureFormat::BC1_UNORM_SRGB:
            info = make_supported_bc(format, 8u, true, "BC1_UNORM_SRGB");
            break;
        case GuestTextureFormat::BC3_UNORM:
            info = make_supported_bc(format, 16u, false, "BC3_UNORM");
            break;
        case GuestTextureFormat::BC4_UNORM:
            info = make_supported_bc(format, 8u, false, "BC4_UNORM");
            break;
        case GuestTextureFormat::BC5_UNORM:
            info = make_supported_bc(format, 16u, false, "BC5_UNORM");
            break;
        case GuestTextureFormat::BC6H_UF16:
            info = make_supported_bc(format, 16u, false, "BC6H_UF16");
            break;
        case GuestTextureFormat::BC7_UNORM:
            info = make_supported_bc(format, 16u, false, "BC7_UNORM");
            break;
        case GuestTextureFormat::BC7_UNORM_SRGB:
            info = make_supported_bc(format, 16u, true, "BC7_UNORM_SRGB");
            break;

        // Depth / Stencil & Typeless pairs
        case GuestTextureFormat::D32_FLOAT:
        case GuestTextureFormat::R32_TYPELESS:
            info = make_supported_depth(format, 39u, 41u, 40u, 4u, "D32_FLOAT/R32_TYPELESS");
            break;
        case GuestTextureFormat::D24_UNORM_S8_UINT:
        case GuestTextureFormat::R24G8_TYPELESS:
        case GuestTextureFormat::R24_UNORM_X8_TYPELESS:
            info = make_supported_depth(format, 44u, 46u, 45u, 4u, "D24_UNORM_S8_UINT/R24G8_TYPELESS");
            break;
        case GuestTextureFormat::D16_UNORM:
        case GuestTextureFormat::R16_TYPELESS:
            info = make_supported_depth(format, 53u, 56u, 55u, 2u, "D16_UNORM/R16_TYPELESS");
            break;
        case GuestTextureFormat::D32_FLOAT_S8X24_UINT:
        case GuestTextureFormat::R32G8X24_TYPELESS:
        case GuestTextureFormat::R32_FLOAT_X8X24_TYPELESS:
            info = make_supported_depth(format, 19u, 21u, 20u, 8u, "D32_FLOAT_S8X24_UINT/R32G8X24_TYPELESS");
            break;

        // Packed 16-bit formats (ADR-044: deterministic software conversion -> RGBA8_UNORM)
        case GuestTextureFormat::B5G6R5_UNORM:
            info = make_supported_packed_16bit(format, "B5G6R5_UNORM");
            break;
        case GuestTextureFormat::B5G5R5A1_UNORM:
            info = make_supported_packed_16bit(format, "B5G5R5A1_UNORM");
            break;
        case GuestTextureFormat::B4G4R4A4_UNORM:
            info = make_supported_packed_16bit(format, "B4G4R4A4_UNORM");
            break;

        // Deterministically rejected formats
        case GuestTextureFormat::NV12_UNSUPPORTED:
            return make_rejected(format, "NV12", "planar video format NV12 is deterministically rejected in M8 (ADR-038)");
        case GuestTextureFormat::P010_UNSUPPORTED:
            return make_rejected(format, "P010", "planar video format P010 is deterministically rejected in M8 (ADR-038)");
        case GuestTextureFormat::ASTC_4X4_UNSUPPORTED:
            return make_rejected(format, "ASTC_4X4", "mobile ASTC texture format is not supported on desktop D3D12 (ADR-038)");
        case GuestTextureFormat::ETC2_RGB8_UNSUPPORTED:
            return make_rejected(format, "ETC2_RGB8", "mobile ETC2 texture format is not supported on desktop D3D12 (ADR-038)");
        case GuestTextureFormat::Unknown:
        default:
            return make_rejected(format, "Unknown", "unknown or unsupported DXGI texture format (ADR-038)");
    }

    if (layout == GuestTextureLayout::BlockCompressed4x4 && !info.is_block_compressed) {
        return make_rejected(
            format,
            info.name,
            "BlockCompressed4x4 layout specified for non-block-compressed format");
    }
    if (layout == GuestTextureLayout::Standard64KB_MortonTiled) {
        const bool morton_supported =
            format == GuestTextureFormat::RGBA8_UNORM ||
            format == GuestTextureFormat::RGBA8_UNORM_SRGB ||
            format == GuestTextureFormat::RGBA16_FLOAT ||
            format == GuestTextureFormat::BC1_UNORM ||
            format == GuestTextureFormat::BC1_UNORM_SRGB ||
            format == GuestTextureFormat::BC7_UNORM ||
            format == GuestTextureFormat::BC7_UNORM_SRGB;
        if (!morton_supported) {
            return make_rejected(
                format,
                info.name,
                "Standard64KB_MortonTiled layout is supported for RGBA8/RGBA16F/BC1/BC7 only (ADR-044)");
        }
    }
    return info;
}

FormatCompatibilityInfo query_format_compatibility_by_dxgi(
    std::uint32_t dxgi_format,
    GuestTextureLayout layout) noexcept {
    return query_format_compatibility(static_cast<GuestTextureFormat>(dxgi_format), layout);
}

core::Result<FormatCompatibilityInfo> validate_texture_format_and_layout(
    GuestTextureFormat format,
    GuestTextureLayout layout,
    std::uint32_t width,
    std::uint32_t height,
    bool record_diagnostic) noexcept {
    if (width == 0u || height == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "texture width and height must be non-zero"));
    }

    const auto info = query_format_compatibility(format, layout);
    if (!info.supported) {
        if (record_diagnostic) {
            core::CompatibilityDiagnostics::instance().record(
                core::DiagnosticCategory::UnsupportedResourceFormatOrLayout,
                core::ErrorCategory::UnsupportedFeature,
                "pz_graphics::FormatCompatibility",
                info.rejection_reason,
                static_cast<std::uint64_t>(format));
        }
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            info.rejection_reason));
    }

    // D3D12 requires BC texture mip-0 dimensions to be multiples of 4 (for w>=4 / h>=4).
    if (info.is_block_compressed && ((width >= 4u && (width % 4u) != 0u) ||
                                     (height >= 4u && (height % 4u) != 0u))) {
        if (record_diagnostic) {
            core::CompatibilityDiagnostics::instance().record(
                core::DiagnosticCategory::UnsupportedResourceFormatOrLayout,
                core::ErrorCategory::InvalidArgument,
                "pz_graphics::FormatCompatibility",
                "block-compressed BC1-BC7 dimensions >= 4 must be multiples of 4",
                static_cast<std::uint64_t>(format));
        }
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "block-compressed BC1-BC7 dimensions >= 4 must be multiples of 4"));
    }

    return info;
}

core::Result<BlockTextureFootprint> compute_texture_footprint(
    GuestTextureFormat format,
    std::uint32_t width,
    std::uint32_t height) noexcept {
    const auto layout = query_format_compatibility(format).is_block_compressed
                            ? GuestTextureLayout::BlockCompressed4x4
                            : GuestTextureLayout::LinearOrStandardTile;
    auto info_r = validate_texture_format_and_layout(format, layout, width, height, true);
    if (!info_r.has_value()) {
        return std::unexpected(info_r.error());
    }
    const auto& info = *info_r;
    const std::uint32_t blocks_x = (width + info.block_width - 1u) / info.block_width;
    const std::uint32_t blocks_y = (height + info.block_height - 1u) / info.block_height;
    const std::uint64_t row_bytes_u64 =
        static_cast<std::uint64_t>(blocks_x) * static_cast<std::uint64_t>(info.bytes_per_block_or_pixel);
    const std::uint64_t aligned_pitch_u64 = (row_bytes_u64 + 255ULL) & ~255ULL;
    if (aligned_pitch_u64 > 0xFFFFFFFFULL) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "texture row pitch exceeds uint32_t range"));
    }
    return BlockTextureFootprint{
        .width = width,
        .height = height,
        .blocks_x = blocks_x,
        .blocks_y = blocks_y,
        .row_bytes = static_cast<std::uint32_t>(row_bytes_u64),
        .aligned_row_pitch = static_cast<std::uint32_t>(aligned_pitch_u64),
        .total_slice_bytes = aligned_pitch_u64 * static_cast<std::uint64_t>(blocks_y),
    };
}

}  // namespace pz::graphics
