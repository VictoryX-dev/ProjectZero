// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::graphics {

// =============================================================================
// Milestone 10 Advanced GPU Features: Mesh/Amplification Shaders, Tier 1/2 VRS,
// Sampler Feedback (ID3D12Device8), & Native Enhanced Barriers (ADR-050)
// =============================================================================

struct MeshPipelineTag {};
using MeshPipelineHandle = core::StrongId<MeshPipelineTag, std::uint64_t>;

struct SamplerFeedbackTag {};
using SamplerFeedbackTextureId = core::StrongId<SamplerFeedbackTag, std::uint64_t>;

// Matches D3D12_SHADING_RATE numeric values.
enum class VrsRate : std::uint8_t {
    Rate1x1 = 0x0,
    Rate1x2 = 0x1,
    Rate2x1 = 0x4,
    Rate2x2 = 0x5,
    Rate2x4 = 0x6,
    Rate4x2 = 0x9,
    Rate4x4 = 0xA,
};

// Matches D3D12_SHADING_RATE_COMBINER numeric values.
enum class VrsCombiner : std::uint8_t {
    Passthrough = 0,
    Override = 1,
    Min = 2,
    Max = 3,
    Sum = 4,
};

struct MeshPipelineDesc {
    RootSignatureHandle root_signature{};
    std::span<const std::byte> as_dxil{};  // Optional Amplification Shader (as_6_5+)
    std::span<const std::byte> ms_dxil{};  // Mandatory Mesh Shader (ms_6_5+)
    std::span<const std::byte> ps_dxil{};  // Optional Pixel Shader (ps_6_5+)
    std::array<std::uint32_t, 8> rtv_formats{28u, 0, 0, 0, 0, 0, 0, 0};
    std::uint32_t num_render_targets{1};
    std::uint32_t dsv_format{0};
    bool depth_enable{false};
    bool depth_write{true};
    CompareFunc depth_func{CompareFunc::Less};
    bool blend_enable{false};
    std::uint32_t cull_mode{1u};  // 1=NONE, 2=FRONT, 3=BACK
    bool wireframe{false};
    std::string debug_name{};
};

struct SamplerFeedbackDesc {
    std::uint32_t target_width{256};
    std::uint32_t target_height{256};
    std::uint16_t target_mip_levels{1};
    std::uint32_t mip_region_width{4};
    std::uint32_t mip_region_height{4};
    std::string_view debug_name{};
};

struct SamplerFeedbackInfo {
    SamplerFeedbackTextureId id{};
    ID3D12Resource* feedback_resource{nullptr};
    ID3D12Resource* resolved_buffer{nullptr};
    std::uint32_t resolved_width{0};
    std::uint32_t resolved_height{0};
    std::uint64_t resolved_bytes{0};
};

struct AdvancedGraphicsCapabilities {
    std::uint32_t mesh_shader_tier{0};              // 0=None, 10=Tier_1
    std::uint32_t variable_shading_rate_tier{0};    // 0=None, 1=Tier_1, 2=Tier_2
    std::uint32_t shading_rate_image_tile_size{0};  // e.g. 8 or 16 texels/tile
    std::uint32_t sampler_feedback_tier{0};         // 0=None, 90=Tier_0_9, 100=Tier_1_0
    bool enhanced_barriers_supported{false};
};

struct AdvancedGraphicsMetrics {
    std::uint64_t mesh_pso_count{0};
    std::uint64_t mesh_pso_cache_hits{0};
    std::uint64_t mesh_pso_cache_misses{0};
    std::uint64_t vrs_images_created{0};
    std::uint64_t sampler_feedback_maps_created{0};
    std::uint64_t sampler_feedback_resolves{0};
    std::uint64_t sampler_feedback_unsupported_rejections{0};
};

// Manages Mesh/Amplification PSOs (ID3D12Device2::CreatePipelineState stream),
// Tier-2 VRS ShadingRateImage textures, and capability-gated ID3D12Device8 Sampler Feedback.
class AdvancedGraphicsManager {
public:
    [[nodiscard]] static AdvancedGraphicsCapabilities probe_capabilities(
        const D3d12DeviceContext& device) noexcept;

    [[nodiscard]] static core::Result<std::unique_ptr<AdvancedGraphicsManager>> create(
        D3d12DeviceContext& device,
        PipelineCache& pipeline_cache,
        GpuMemoryManager& gpu_memory,
        memory::RetirementManager& retirement) noexcept;

    ~AdvancedGraphicsManager() noexcept;

    AdvancedGraphicsManager(const AdvancedGraphicsManager&) = delete;
    AdvancedGraphicsManager& operator=(const AdvancedGraphicsManager&) = delete;

    [[nodiscard]] const AdvancedGraphicsCapabilities& capabilities() const noexcept;
    [[nodiscard]] PipelineCache& pipeline_cache() noexcept;

    // Creates or looks up a Mesh/Amplification Pipeline State Object via ID3D12Device2
    // D3D12_PIPELINE_STATE_STREAM_DESC (rejects deterministically if mesh_shader_tier == 0).
    [[nodiscard]] core::Result<MeshPipelineHandle> create_mesh_pipeline(
        const MeshPipelineDesc& desc) noexcept;

    [[nodiscard]] ID3D12PipelineState* native_mesh_pipeline(MeshPipelineHandle h) const noexcept;
    [[nodiscard]] ID3D12RootSignature* native_mesh_root_signature(MeshPipelineHandle h) const noexcept;

    [[nodiscard]] core::Status retire_mesh_pipeline(
        MeshPipelineHandle h,
        std::span<const memory::FenceDependency> deps = {}) noexcept;

    // Creates a Tier-2 VRS R8_UINT shading rate image texture initialized to COMMON
    // sized for (render_width, render_height) given adapter shading_rate_image_tile_size.
    [[nodiscard]] core::Result<GpuResourceId> create_vrs_shading_rate_image(
        std::uint32_t render_width,
        std::uint32_t render_height,
        std::uint32_t& out_tiles_x,
        std::uint32_t& out_tiles_y,
        std::string_view debug_name = {}) noexcept;

    // Capability-gated native ID3D12Device8 Sampler Feedback (MIN_MIP_OPAQUE).
    // Returns ErrorCategory::UnsupportedFeature + CompatibilityDiagnostics if tier == 0.
    [[nodiscard]] core::Result<SamplerFeedbackTextureId> create_sampler_feedback_map(
        const SamplerFeedbackDesc& desc,
        ID3D12Resource* targeted_texture,
        DescriptorSystem& descriptors,
        CpuDescriptorHandle dst_uav_cpu) noexcept;

    [[nodiscard]] core::Status record_resolve_sampler_feedback(
        SamplerFeedbackTextureId id,
        ICommandRecorder& recorder) noexcept;

    [[nodiscard]] core::Result<SamplerFeedbackInfo> query_sampler_feedback(
        SamplerFeedbackTextureId id) const noexcept;

    [[nodiscard]] core::Status retire_sampler_feedback_map(
        SamplerFeedbackTextureId id,
        std::span<const memory::FenceDependency> deps = {}) noexcept;

    // Validates DispatchMesh bounds (groups_x/y/z <= 65535 and x*y*z <= 4,194,304).
    [[nodiscard]] static core::Status validate_dispatch_mesh_args(
        std::uint32_t groups_x,
        std::uint32_t groups_y,
        std::uint32_t groups_z) noexcept;

    [[nodiscard]] AdvancedGraphicsMetrics metrics() const noexcept;
    void shutdown() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit AdvancedGraphicsManager(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
