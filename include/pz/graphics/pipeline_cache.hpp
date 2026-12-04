// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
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

struct GraphicsPipelineDesc {
    PipelineKind kind{PipelineKind::Graphics};
    RootSignatureHandle root_signature{};
    std::span<const std::byte> vs_dxil{};
    std::span<const std::byte> ps_dxil{};
    std::vector<InputElementDesc> input_layout{};
    std::array<std::uint32_t, 8> rtv_formats{28u, 0, 0, 0, 0, 0, 0, 0};  // R8G8B8A8_UNORM = 28
    std::uint32_t num_render_targets{1};
    std::uint32_t dsv_format{0};  // 0 = none, 40 = D32_FLOAT
    bool depth_enable{false};
    bool depth_write{true};
    bool blend_enable{false};
    std::uint32_t cull_mode{3};  // 1=NONE, 2=FRONT, 3=BACK
    bool wireframe{false};
    std::uint32_t primitive_topology_type{3};  // 1=POINT, 2=LINE, 3=TRIANGLE
    std::string debug_name{};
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
