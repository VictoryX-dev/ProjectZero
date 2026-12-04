// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string_view>

#include "pz/core/error.hpp"

namespace pz::graphics {

// 4-channel SRV swizzle mapping matching D3D12_SHADER_COMPONENT_MAPPING (ADR-038).
enum class SwizzleComponent : std::uint8_t {
    Red = 0,
    Green = 1,
    Blue = 2,
    Alpha = 3,
    ForceZero = 4,
    ForceOne = 5,
};

struct ShaderChannelSwizzle {
    SwizzleComponent r{SwizzleComponent::Red};
    SwizzleComponent g{SwizzleComponent::Green};
    SwizzleComponent b{SwizzleComponent::Blue};
    SwizzleComponent a{SwizzleComponent::Alpha};

    // Exact D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(r, g, b, a):
    // bit 12 (0x1000) = D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES.
    // Identity (R, G, B, A) encodes to 0x1688 == D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING.
    [[nodiscard]] constexpr std::uint32_t encode_d3d12_mapping() const noexcept {
        return (static_cast<std::uint32_t>(r) & 0x7u) |
               ((static_cast<std::uint32_t>(g) & 0x7u) << 3u) |
               ((static_cast<std::uint32_t>(b) & 0x7u) << 6u) |
               ((static_cast<std::uint32_t>(a) & 0x7u) << 9u) |
               (1u << 12u);
    }

    [[nodiscard]] static constexpr ShaderChannelSwizzle identity() noexcept {
        return ShaderChannelSwizzle{};
    }

    [[nodiscard]] static constexpr ShaderChannelSwizzle bgr1() noexcept {
        return ShaderChannelSwizzle{
            SwizzleComponent::Blue,
            SwizzleComponent::Green,
            SwizzleComponent::Red,
            SwizzleComponent::ForceOne,
        };
    }

    [[nodiscard]] static constexpr ShaderChannelSwizzle rrr1() noexcept {
        return ShaderChannelSwizzle{
            SwizzleComponent::Red,
            SwizzleComponent::Red,
            SwizzleComponent::Red,
            SwizzleComponent::ForceOne,
        };
    }

    [[nodiscard]] static constexpr ShaderChannelSwizzle gbra() noexcept {
        return ShaderChannelSwizzle{
            SwizzleComponent::Green,
            SwizzleComponent::Blue,
            SwizzleComponent::Red,
            SwizzleComponent::Alpha,
        };
    }

    [[nodiscard]] constexpr bool operator==(const ShaderChannelSwizzle&) const noexcept = default;
};

static_assert(ShaderChannelSwizzle::identity().encode_d3d12_mapping() == 0x1688u);

enum class GuestTextureLayout : std::uint8_t {
    LinearOrStandardTile = 0,
    BlockCompressed4x4 = 1,
    ConsoleTiledUnsupported = 2,
    PlanarVideoUnsupported = 3,
    // Milestone 9 (ADR-044): Standard 64 KiB Morton-swizzled texture layout (detiled cleanly
    // into D3D12 linear/reserved textures; proprietary console swizzles remain rejected!).
    Standard64KB_MortonTiled = 4,
};

// Numeric values for supported formats match documented DXGI_FORMAT enumerants.
enum class GuestTextureFormat : std::uint32_t {
    Unknown = 0u,

    // Supported Color / HDR / Integer formats
    RGBA32_FLOAT = 2u,
    RGBA16_FLOAT = 10u,
    R10G10B10A2_UNORM = 24u,
    R11G11B10_FLOAT = 26u,
    RGBA8_UNORM = 28u,
    RGBA8_UNORM_SRGB = 29u,
    RG16_FLOAT = 34u,
    R32_FLOAT = 41u,
    R32_UINT = 42u,
    R16_FLOAT = 54u,
    R16_UNORM = 56u,
    R16_UINT = 57u,
    R8_UNORM = 61u,
    BGRA8_UNORM = 87u,
    BGRA8_UNORM_SRGB = 91u,

    // Supported Block-Compressed formats (4x4 blocks, 256-byte row-pitch alignment)
    BC1_UNORM = 71u,
    BC1_UNORM_SRGB = 72u,
    BC3_UNORM = 77u,
    BC4_UNORM = 80u,
    BC5_UNORM = 83u,
    BC6H_UF16 = 95u,
    BC7_UNORM = 98u,
    BC7_UNORM_SRGB = 99u,

    // Supported Depth / Stencil & Typeless formats
    R32G8X24_TYPELESS = 19u,
    D32_FLOAT_S8X24_UINT = 20u,
    R32_FLOAT_X8X24_TYPELESS = 21u,
    R32_TYPELESS = 39u,
    D32_FLOAT = 40u,
    R24G8_TYPELESS = 44u,
    D24_UNORM_S8_UINT = 45u,
    R24_UNORM_X8_TYPELESS = 46u,
    R16_TYPELESS = 53u,
    D16_UNORM = 55u,

    // Supported Packed 16-bit Formats (ADR-044: deterministic software conversion -> RGBA8_UNORM)
    B5G6R5_UNORM = 85u,
    B5G5R5A1_UNORM = 86u,
    B4G4R4A4_UNORM = 115u,

    // Deterministically rejected formats (ADR-038)
    NV12_UNSUPPORTED = 103u,
    P010_UNSUPPORTED = 104u,
    ASTC_4X4_UNSUPPORTED = 0x1001u,
    ETC2_RGB8_UNSUPPORTED = 0x1002u,
};

struct FormatCompatibilityInfo {
    GuestTextureFormat guest_format{GuestTextureFormat::Unknown};
    std::uint32_t dxgi_format{0};
    std::uint32_t resource_typeless_dxgi_format{0};
    std::uint32_t srv_dxgi_format{0};
    std::uint32_t dsv_dxgi_format{0};
    std::uint32_t block_width{1};
    std::uint32_t block_height{1};
    std::uint32_t bytes_per_block_or_pixel{0};
    bool is_block_compressed{false};
    bool is_srgb{false};
    bool is_depth_stencil{false};
    bool supports_rtv{false};
    bool supports_uav{false};
    bool supported{false};
    std::string_view name{};
    std::string_view rejection_reason{};
    bool requires_software_conversion{false};
};

struct BlockTextureFootprint {
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t blocks_x{0};
    std::uint32_t blocks_y{0};
    std::uint32_t row_bytes{0};
    std::uint32_t aligned_row_pitch{0};  // 256-byte D3D12_TEXTURE_DATA_PITCH_ALIGNMENT
    std::uint64_t total_slice_bytes{0};
};

[[nodiscard]] FormatCompatibilityInfo query_format_compatibility(
    GuestTextureFormat format,
    GuestTextureLayout layout = GuestTextureLayout::LinearOrStandardTile) noexcept;

[[nodiscard]] FormatCompatibilityInfo query_format_compatibility_by_dxgi(
    std::uint32_t dxgi_format,
    GuestTextureLayout layout = GuestTextureLayout::LinearOrStandardTile) noexcept;

// Validates format + layout + dimensions (enforcing 4x4 block rules for BC formats).
// On rejection, emits a CompatibilityDiagnostics record (when record_diagnostic == true)
// and returns ErrorCategory::UnsupportedFeature (or InvalidArgument for 0 dimensions).
[[nodiscard]] core::Result<FormatCompatibilityInfo> validate_texture_format_and_layout(
    GuestTextureFormat format,
    GuestTextureLayout layout,
    std::uint32_t width,
    std::uint32_t height,
    bool record_diagnostic = true) noexcept;

// Computes D3D12-compliant subresource upload footprint (4x4 BC blocks & 256-byte row pitch).
[[nodiscard]] core::Result<BlockTextureFootprint> compute_texture_footprint(
    GuestTextureFormat format,
    std::uint32_t width,
    std::uint32_t height) noexcept;

}  // namespace pz::graphics
