// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::graphics {

struct PipelineCacheKey {
    std::uint64_t lo{0};
    std::uint64_t hi{0};

    [[nodiscard]] constexpr bool is_valid() const noexcept { return lo != 0 || hi != 0; }
    [[nodiscard]] constexpr auto operator<=>(const PipelineCacheKey&) const noexcept = default;
};

// 128-bit FNV-1a / mixing dual hash behind every PipelineCacheKey (pipeline cache and the
// console shader cache key share this one definition; changing it invalidates both caches).
struct DualHash128 {
    std::uint64_t lo{14695981039346656037ULL};
    std::uint64_t hi{0x9E37'79B9'7F4A'7C15ULL};

    void feed_bytes(const void* data, std::size_t len) noexcept {
        const auto* p = static_cast<const std::uint8_t*>(data);
        for (std::size_t i = 0; i < len; ++i) {
            lo ^= static_cast<std::uint64_t>(p[i]);
            lo *= 1099511628211ULL;
            hi ^= static_cast<std::uint64_t>(p[i]) + 0x9E37'79B9'7F4A'7C15ULL + (hi << 6u) + (hi >> 2u);
            hi *= 0xBF58'476D'1CE4'E5B9ULL;
        }
    }

    template <typename T>
    void feed_pod(const T& val) noexcept {
        feed_bytes(&val, sizeof(T));
    }

    void feed_string(std::string_view s) noexcept {
        const std::uint64_t len = s.size();
        feed_pod(len);
        if (len > 0) {
            feed_bytes(s.data(), s.size());
        }
    }

    [[nodiscard]] PipelineCacheKey finalize() const noexcept {
        PipelineCacheKey k{lo, hi};
        if (!k.is_valid()) {
            k.lo = 1ULL;
        }
        return k;
    }
};

enum class RootParamKind : std::uint8_t {
    Constants32Bit = 0,
    Cbv = 1,
    Srv = 2,
    Uav = 3,
    DescriptorTableSrv = 4,
    DescriptorTableUav = 5,
    DescriptorTableCbv = 6,
    DescriptorTableSampler = 7,
};

enum class ShaderVisibility : std::uint8_t {
    All = 0,
    Vertex = 1,
    Pixel = 5,
};

struct RootParamDesc {
    RootParamKind kind{RootParamKind::Constants32Bit};
    std::uint32_t shader_register{0};
    std::uint32_t register_space{0};
    std::uint32_t count{1};  // num 32-bit values for Constants32Bit, or descriptor count for Table
    ShaderVisibility visibility{ShaderVisibility::All};
    // Milestone 9 (ADR-043): Root Signature 1.1 bindless descriptor table flags.
    bool unbounded_descriptor_table{false};
    bool volatile_descriptors{false};
};

struct StaticSamplerDesc {
    std::uint32_t shader_register{0};
    std::uint32_t register_space{0};
    bool linear_filter{true};
    bool anisotropic{false};
    std::uint32_t max_anisotropy{4};
    bool clamp_address{false};
    ShaderVisibility visibility{ShaderVisibility::Pixel};
};

struct RootSignatureDesc {
    std::vector<RootParamDesc> params{};
    std::vector<StaticSamplerDesc> static_samplers{};
    bool allow_input_assembler{true};
    std::string debug_name{};
    // Milestone 9 (ADR-043): SM 6.6 dynamic heap indexing root signature flags:
    //   0x400 = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED
    //   0x800 = D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED
    bool cbv_srv_uav_heap_directly_indexed{false};
    bool sampler_heap_directly_indexed{false};
};

struct InputElementDesc {
    std::string semantic_name{};
    std::uint32_t semantic_index{0};
    std::uint32_t dxgi_format{6};  // DXGI_FORMAT_R32G32B32_FLOAT = 6, R32G32_FLOAT = 16, R32G32B32A32_FLOAT = 2
    std::uint32_t input_slot{0};
    std::uint32_t aligned_byte_offset{0xFFFFFFFFu};
    bool per_instance{false};
    std::uint32_t instance_step_rate{0};
};

// Full D3D12 comparison, stencil, blend & fallback policy enums (ADR-038).
// Numeric values match documented D3D12 enumerants.
enum class CompareFunc : std::uint8_t {
    Never = 1,
    Less = 2,
    Equal = 3,
    LessEqual = 4,
    Greater = 5,
    NotEqual = 6,
    GreaterEqual = 7,  // Reversed-Z standard depth test
    Always = 8,
};

enum class StencilOp : std::uint8_t {
    Keep = 1,
    Zero = 2,
    Replace = 3,
    IncrSat = 4,
    DecrSat = 5,
    Invert = 6,
    Incr = 7,
    Decr = 8,
};

struct StencilFaceDesc {
    StencilOp fail_op{StencilOp::Keep};
    StencilOp depth_fail_op{StencilOp::Keep};
    StencilOp pass_op{StencilOp::Keep};
    CompareFunc func{CompareFunc::Always};

    [[nodiscard]] constexpr bool operator==(const StencilFaceDesc&) const noexcept = default;
};

enum class BlendFactor : std::uint8_t {
    Zero = 1,
    One = 2,
    SrcColor = 3,
    InvSrcColor = 4,
    SrcAlpha = 5,
    InvSrcAlpha = 6,
    DestAlpha = 7,
    InvDestAlpha = 8,
    DestColor = 9,
    InvDestColor = 10,
    SrcAlphaSat = 11,
    BlendFactor = 14,
    InvBlendFactor = 15,
};

enum class BlendOp : std::uint8_t {
    Add = 1,
    Subtract = 2,
    RevSubtract = 3,
    Min = 4,
    Max = 5,
};

struct RenderTargetBlendDesc {
    bool blend_enable{false};
    BlendFactor src_blend{BlendFactor::One};
    BlendFactor dst_blend{BlendFactor::Zero};
    BlendOp blend_op{BlendOp::Add};
    BlendFactor src_blend_alpha{BlendFactor::One};
    BlendFactor dst_blend_alpha{BlendFactor::Zero};
    BlendOp blend_op_alpha{BlendOp::Add};
    std::uint8_t write_mask{0x0Fu};  // D3D12_COLOR_WRITE_ENABLE_ALL

    [[nodiscard]] static constexpr RenderTargetBlendDesc alpha_blend() noexcept {
        return RenderTargetBlendDesc{
            .blend_enable = true,
            .src_blend = BlendFactor::SrcAlpha,
            .dst_blend = BlendFactor::InvSrcAlpha,
            .blend_op = BlendOp::Add,
            .src_blend_alpha = BlendFactor::One,
            .dst_blend_alpha = BlendFactor::InvSrcAlpha,
            .blend_op_alpha = BlendOp::Add,
            .write_mask = 0x0Fu,
        };
    }

    [[nodiscard]] static constexpr RenderTargetBlendDesc additive_blend() noexcept {
        return RenderTargetBlendDesc{
            .blend_enable = true,
            .src_blend = BlendFactor::One,
            .dst_blend = BlendFactor::One,
            .blend_op = BlendOp::Add,
            .src_blend_alpha = BlendFactor::One,
            .dst_blend_alpha = BlendFactor::One,
            .blend_op_alpha = BlendOp::Add,
            .write_mask = 0x0Fu,
        };
    }

    [[nodiscard]] constexpr bool operator==(const RenderTargetBlendDesc&) const noexcept = default;
};

// ADR-038: Fallback PSOs NEVER count as rendering correctness.
// StrictExactOnly rejects any fallback substitution deterministically.
enum class PipelineFallbackPolicy : std::uint8_t {
    StrictExactOnly = 0,
    DiagnosticLoadingFallback = 1,
};

struct GraphicsPipelineDesc {
    PipelineKind kind{PipelineKind::Graphics};
    RootSignatureHandle root_signature{};
    std::span<const std::byte> vs_dxil{};
    std::span<const std::byte> ps_dxil{};
    std::vector<InputElementDesc> input_layout{};
    std::array<std::uint32_t, 8> rtv_formats{28u, 0, 0, 0, 0, 0, 0, 0};  // R8G8B8A8_UNORM = 28
    std::uint32_t num_render_targets{1};
    std::uint32_t dsv_format{0};  // 0 = none, 40 = D32_FLOAT, 45 = D24_UNORM_S8_UINT
    bool depth_enable{false};
    bool depth_write{true};
    bool blend_enable{false};
    std::uint32_t cull_mode{3};  // 1=NONE, 2=FRONT, 3=BACK
    bool wireframe{false};
    std::uint32_t primitive_topology_type{3};  // 1=POINT, 2=LINE, 3=TRIANGLE
    std::string debug_name{};

    // Milestone 8 full multi-pass render state extensions (ADR-038; backward-compatible defaults)
    CompareFunc depth_func{CompareFunc::Less};
    bool stencil_enable{false};
    std::uint8_t stencil_read_mask{0xFFu};
    std::uint8_t stencil_write_mask{0xFFu};
    StencilFaceDesc front_stencil{};
    StencilFaceDesc back_stencil{};
    bool independent_blend_enable{false};
    std::array<RenderTargetBlendDesc, 8> rt_blends{};
    bool front_counter_clockwise{false};
    std::int32_t depth_bias{0};
    float slope_scaled_depth_bias{0.0f};
    float depth_bias_clamp{0.0f};
};

struct ComputePipelineDesc {
    PipelineKind kind{PipelineKind::Compute};
    RootSignatureHandle root_signature{};
    std::span<const std::byte> cs_dxil{};
    std::string debug_name{};
};

enum class AsyncCompileStatus : std::uint8_t {
    Pending = 0,
    Ready = 1,
    Failed = 2,
};

struct PipelineCacheMetrics {
    std::uint64_t cache_hits{0};
    std::uint64_t cache_misses{0};
    std::uint64_t graphics_pso_count{0};
    std::uint64_t compute_pso_count{0};
    std::uint64_t root_signature_count{0};
    std::uint64_t async_jobs_submitted{0};
    std::uint64_t async_jobs_completed{0};
    std::uint64_t async_jobs_pending{0};
    std::uint64_t fallback_substitutions{0};
    std::uint64_t total_compile_time_ns{0};
    std::uint64_t compile_p50_ns{0};
    std::uint64_t compile_p95_ns{0};
    std::uint64_t compile_p99_ns{0};
    std::uint64_t compile_max_ns{0};
    std::uint64_t disk_cache_loads{0};
    std::uint64_t disk_cache_rejections{0};
    bool using_pipeline_library{false};
    memory::LockContentionSnapshot contention{};
};

// Deterministic D3D12 PSO + Root Signature cache with canonical 128-bit keys, concurrent
// ContentionSharedMutex lookup, background async graphics PSO compilation, fence-retired
// lifetime, and validated persistent cache blob envelope (ADR-028).
class PipelineCache {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<PipelineCache>> create(
        D3d12DeviceContext& device,
        memory::RetirementManager& retirement,
        std::uint32_t async_worker_threads = 2) noexcept;

    ~PipelineCache() noexcept;

    PipelineCache(const PipelineCache&) = delete;
    PipelineCache& operator=(const PipelineCache&) = delete;

    [[nodiscard]] core::Result<RootSignatureHandle> create_root_signature(
        const RootSignatureDesc& desc) noexcept;

    [[nodiscard]] core::Result<PipelineCacheKey> compute_graphics_key(
        const GraphicsPipelineDesc& desc) const noexcept;
    [[nodiscard]] core::Result<PipelineCacheKey> compute_compute_key(
        const ComputePipelineDesc& desc) const noexcept;

    // Rejects PipelineKind::RaytracingUnsupportedInM6 deterministically with UnsupportedFeature.
    [[nodiscard]] core::Result<PipelineHandle> get_or_create_graphics(
        const GraphicsPipelineDesc& desc) noexcept;

    [[nodiscard]] core::Result<PipelineHandle> get_or_create_compute(
        const ComputePipelineDesc& desc) noexcept;

    // Non-blocking background PSO compilation (allows rendering with a fallback material until Ready).
    [[nodiscard]] core::Result<std::uint64_t> compile_graphics_async(
        const GraphicsPipelineDesc& desc) noexcept;

    [[nodiscard]] core::Result<std::uint64_t> compile_compute_async(
        const ComputePipelineDesc& desc) noexcept;

    [[nodiscard]] AsyncCompileStatus poll_async_compile(
        std::uint64_t job_id,
        PipelineHandle& out_handle) noexcept;

    void record_fallback_substitution() noexcept;

    // ADR-038 Strict PSO Fallback Policy:
    // Under StrictExactOnly, request_fallback_substitution() returns ErrorCategory::InvalidState
    // and never increments fallback_substitutions. Under DiagnosticLoadingFallback, records a
    // CompatibilityDiagnostics::DiagnosticPipelineFallbackUsed entry and increments counter.
    void set_fallback_policy(PipelineFallbackPolicy policy) noexcept;
    [[nodiscard]] PipelineFallbackPolicy fallback_policy() const noexcept;
    [[nodiscard]] core::Status request_fallback_substitution(
        std::string_view context_label = {}) noexcept;

    [[nodiscard]] ID3D12PipelineState* native_pipeline(PipelineHandle h) const noexcept;
    [[nodiscard]] ID3D12RootSignature* native_root_signature(RootSignatureHandle h) const noexcept;
    [[nodiscard]] RootSignatureHandle root_signature_of(PipelineHandle h) const noexcept;
    [[nodiscard]] std::uint64_t root_signature_layout_hash(RootSignatureHandle h) const noexcept;

    [[nodiscard]] core::Status retire_pipeline(
        PipelineHandle h,
        std::span<const memory::FenceDependency> deps = {}) noexcept;

    [[nodiscard]] core::Status retire_root_signature(
        RootSignatureHandle h,
        std::span<const memory::FenceDependency> deps = {}) noexcept;

    // Persistent cache serialization wrapped in a strict envelope validating magic, runtime version,
    // adapter vendor/device/subsys/revision, driver version, arch_bits, and FNV-1a64 payload CRC.
    [[nodiscard]] core::Result<std::vector<std::byte>> save_cache_blob() const noexcept;
    [[nodiscard]] core::Status load_cache_blob(std::span<const std::byte> blob) noexcept;

    [[nodiscard]] PipelineCacheMetrics metrics() const noexcept;
    void shutdown() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit PipelineCache(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
