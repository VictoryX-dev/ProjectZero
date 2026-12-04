// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/graphics/advanced_graphics.hpp"
#include "pz/graphics/dxil_ingestion.hpp"
#include "pz/graphics/graphics_runtime.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/raytracing.hpp"
#include "pz/graphics/shader_translation.hpp"
#include "pz/graphics/tiled_textures.hpp"

namespace pz::graphics {

struct DifferentialPassResult {
    std::string pass_name{};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint64_t total_pixels{0};
    std::uint64_t mismatched_pixels_over_1_ulp{0};
    std::uint32_t max_channel_diff{0};
    double mean_abs_diff{0.0};
    std::uint64_t fallback_substitutions{0};
    bool used_command_ir{false};
    bool passed{false};
    std::string error_message{};
};

struct DifferentialSuiteReport {
    std::vector<DifferentialPassResult> passes{};
    bool all_passed{false};
    std::uint64_t total_fallback_substitutions{0};

    // Captured composite final frame (RGBA8) from Path A (PZSH Guest), Path B (Native D3D12 Ref),
    // and an amplified visual difference heatmap for screenshot & diagnostic inspection.
    std::uint32_t image_width{0};
    std::uint32_t image_height{0};
    std::vector<std::uint8_t> guest_rgba_image{};
    std::vector<std::uint8_t> native_rgba_image{};
    std::vector<std::uint8_t> diff_heatmap_rgba{};
};

// Differential D3D12 Rendering Validator (ADR-038):
// Executes Project Zero's full translated PZSH shader IR -> PipelineReconstructor ->
// GuestCommandStream (both Direct AND Command IR lowering, StrictExactOnly, 0 fallbacks)
// pixel-by-pixel against an independent raw ID3D12Device native reference renderer across:
//   1. Reversed-Z Depth Occlusion (CompareFunc::GreaterEqual, clear 0.0f)
//   2. Stencil Portal Masking (StencilOp::Replace -> CompareFunc::Equal)
//   3. 2-RT MRT G-Buffer + Composite Lighting
//   4. Independent Alpha + Additive Blending with SetBlendFactor
//   5. Swizzled BGR1 + BC1 4x4 Block-Compressed Texture Sampling
//   6. Compute Post-Process Tone-Mapping
class DifferentialRenderValidator {
public:
    [[nodiscard]] static core::Result<DifferentialSuiteReport> run_full_suite(
        GraphicsRuntime& runtime,
        ShaderTranslator& translator,
        std::uint32_t width = 256u,
        std::uint32_t height = 256u,
        bool test_command_ir = true) noexcept;

    // Milestone 9 External SM 6.6 Bindless, NonUniformResourceIndex, Morton-Detiled +
    // Native D3D12 Reserved Tiled Textures & Placed Aliasing differential suite (ADR-043/044).
    // If external_shader_dir is non-empty, loads precompiled offline .dxil files from disk;
    // otherwise compiles shaders/m9_external_bindless_sm66.hlsl via SM 6.6 DXC and ingests.
    [[nodiscard]] static core::Result<DifferentialSuiteReport> run_m9_bindless_and_tiled_suite(
        GraphicsRuntime& runtime,
        ExternalDxilIngestor& ingestor,
        TiledTextureManager& tiled_mgr,
        std::string_view external_shader_dir = {},
        std::uint32_t width = 256u,
        std::uint32_t height = 256u,
        bool test_command_ir = true) noexcept;

    // Milestone 10 Production DXR 1.0/1.1, Mesh/Amplification Shaders, Tier-2 VRS &
    // Native Enhanced Barriers differential validation suite (ADR-049/050/051, 0 fallbacks).
    [[nodiscard]] static core::Result<DifferentialSuiteReport> run_m10_dxr_and_advanced_suite(
        GraphicsRuntime& runtime,
        RaytracingManager& rt_mgr,
        AdvancedGraphicsManager& adv_mgr,
        ExternalDxilIngestor& ingestor,
        std::string_view external_shader_dir = {},
        std::uint32_t width = 256u,
        std::uint32_t height = 256u,
        bool test_command_ir = true) noexcept;
};

}  // namespace pz::graphics
