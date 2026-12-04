// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/memory/memory_budget.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::graphics {

struct BlasTag {};
using BlasHandle = core::StrongId<BlasTag, std::uint64_t>;

struct TlasTag {};
using TlasHandle = core::StrongId<TlasTag, std::uint64_t>;

struct RtPipelineTag {};
using RtPipelineHandle = core::StrongId<RtPipelineTag, std::uint64_t>;

struct CompactionQueryTag {};
using CompactionQueryHandle = core::StrongId<CompactionQueryTag, std::uint64_t>;

struct SbtTag {};
using SbtHandle = core::StrongId<SbtTag, std::uint64_t>;

// D3D12 hardware raytracing alignment invariants (ADR-049, Prevention Matrix #14).
inline constexpr std::uint32_t kAsByteAlignment = 256u;
inline constexpr std::uint32_t kShaderIdentifierSizeBytes = 32u;
inline constexpr std::uint32_t kSbtTableAlignment = 64u;
inline constexpr std::uint32_t kSbtRecordAlignment = 32u;
inline constexpr std::uint32_t kInstanceDescAlignment = 16u;
inline constexpr std::uint32_t kMaxRtPayloadBytes = 128u;
inline constexpr std::uint32_t kMaxRtAttributeBytes = 32u;
inline constexpr std::uint32_t kMaxRtRecursionDepth = 31u;

struct RaytracingConfig {
    // 64 MiB default upper cap on simultaneously live scratch allocations (0 = unlimited).
    std::uint64_t max_in_flight_scratch_bytes{128ULL * 1024ULL * 1024ULL};
    bool enable_rtpso_cache{true};
};

struct BlasTriangleGeometryDesc {
    std::uint64_t vertex_buffer_gpu_va{0};
    std::uint32_t vertex_count{0};
    std::uint32_t vertex_stride_bytes{12};
    // DXGI_FORMAT_R32G32B32_FLOAT = 6, DXGI_FORMAT_R32G32B32A32_FLOAT = 2, etc.
    std::uint32_t vertex_dxgi_format{6};
    // Optional index buffer (0 = non-indexed).
    std::uint64_t index_buffer_gpu_va{0};
    std::uint32_t index_count{0};
    // DXGI_FORMAT_R32_UINT = 42, DXGI_FORMAT_R16_UINT = 57.
    std::uint32_t index_dxgi_format{42};
    // Optional 3x4 row-major float transform GPU VA (0 = identity).
    std::uint64_t transform3x4_gpu_va{0};
    bool opaque{true};
};

struct BlasBuildDesc {
    std::vector<BlasTriangleGeometryDesc> geometries{};
    bool allow_update{false};
    bool allow_compaction{false};
    bool prefer_fast_trace{true};
    bool prefer_fast_build{false};
    std::string debug_name{};
};

struct BlasInfo {
    BlasHandle handle{};
    GpuResourceId buffer_id{};
    std::uint64_t gpu_va{0};
    std::uint64_t size_bytes{0};
    std::uint64_t update_scratch_bytes{0};
    std::uint32_t geometry_count{0};
    bool allow_update{false};
    bool allow_compaction{false};
    bool is_compacted{false};
};

struct BlasBuildResult {
    BlasHandle handle{};
    std::uint64_t scratch_token{0};
    std::uint64_t result_bytes{0};
    std::uint64_t scratch_bytes{0};
};

struct TlasInstanceDesc {
    float transform[3][4]{
        {1.0f, 0.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 1.0f, 0.0f},
    };
    std::uint32_t instance_id{0};
    std::uint8_t instance_mask{0xFFu};
    std::uint32_t contribution_to_hit_group_index{0};
    std::uint8_t flags{0};
    BlasHandle blas{};
    // Optional raw BLAS GPU VA override when `blas` is invalid.
    std::uint64_t explicit_blas_gpu_va{0};
};

struct TlasBuildDesc {
    std::vector<TlasInstanceDesc> instances{};
    // Maximum instance count reserved for subsequent update_tlas() calls (0 -> instances.size()).
    std::uint32_t max_instance_capacity{0};
    bool allow_update{true};
    bool prefer_fast_trace{true};
    bool prefer_fast_build{false};
    std::string debug_name{};
};

struct TlasInfo {
    TlasHandle handle{};
    GpuResourceId buffer_id{};
    std::uint64_t gpu_va{0};
    std::uint64_t size_bytes{0};
    std::uint32_t instance_count{0};
    std::uint32_t max_instance_capacity{0};
    bool allow_update{false};
};

struct TlasBuildResult {
    TlasHandle handle{};
    std::uint64_t scratch_token{0};
    std::uint64_t result_bytes{0};
    std::uint64_t scratch_bytes{0};
};

struct CompactionResult {
    BlasHandle compacted_blas{};
    std::uint64_t original_bytes{0};
    std::uint64_t compacted_bytes{0};
    std::uint64_t bytes_saved{0};
    // Optional token for pending source-BLAS retirement when compact_copy_deps was empty.
    std::uint64_t pending_retire_token{0};
};

struct RtHitGroupDesc {
    std::wstring name{};
    std::wstring closest_hit_export{};
    std::wstring any_hit_export{};
    std::wstring intersection_export{};
    bool procedural{false};
};

struct RtStateObjectDesc {
    std::vector<std::byte> dxil_library_bytes{};
    // Optional explicit export list; empty exports all symbols from the DXIL library.
    std::vector<std::wstring> export_names{};
    std::vector<RtHitGroupDesc> hit_groups{};
    ID3D12RootSignature* global_root_signature{nullptr};
    std::uint32_t max_payload_bytes{32};
    std::uint32_t max_attribute_bytes{8};
    std::uint32_t max_recursion_depth{1};
    std::string debug_name{};
};

struct SbtRecordDesc {
    std::wstring export_name{};
    std::vector<std::byte> local_root_args{};
};

struct SbtBuildDesc {
    RtPipelineHandle pipeline{};
    SbtRecordDesc raygen_record{};
    std::vector<SbtRecordDesc> miss_records{};
    std::vector<SbtRecordDesc> hit_group_records{};
    // Must be non-zero multiples of kSbtTableAlignment (64 B), else AlignmentViolation.
    std::uint32_t raygen_table_alignment{kSbtTableAlignment};
    std::uint32_t miss_table_alignment{kSbtTableAlignment};
    std::uint32_t hit_group_table_alignment{kSbtTableAlignment};
    // Must be >= 32 B + max local args and multiples of kSbtRecordAlignment (32 B).
    std::uint32_t miss_record_stride{kSbtRecordAlignment};
    std::uint32_t hit_group_record_stride{kSbtRecordAlignment};
    std::string debug_name{};
};

struct SbtAllocation {
    SbtHandle handle{};
    GpuResourceId buffer_id{};
    std::uint64_t raygen_gpu_va{0};
    std::uint64_t raygen_size_bytes{0};
    std::uint64_t miss_gpu_va{0};
    std::uint64_t miss_size_bytes{0};
    std::uint64_t miss_stride_bytes{0};
    std::uint64_t hit_group_gpu_va{0};
    std::uint64_t hit_group_size_bytes{0};
    std::uint64_t hit_group_stride_bytes{0};
    std::uint64_t total_bytes{0};
};

struct RaytracingMetrics {
    std::uint64_t active_blas_count{0};
    std::uint64_t active_tlas_count{0};
    std::uint64_t active_rtpso_count{0};
    std::uint64_t active_sbt_count{0};
    std::uint64_t blas_bytes{0};
    std::uint64_t tlas_bytes{0};
    std::uint64_t sbt_bytes{0};
    std::uint64_t scratch_bytes_allocated{0};
    std::uint64_t scratch_bytes_in_flight{0};
    std::uint64_t uncompacted_bytes_total{0};
    std::uint64_t compacted_bytes_total{0};
    std::uint64_t compaction_bytes_saved{0};
    std::uint64_t blas_builds{0};
    std::uint64_t blas_updates{0};
    std::uint64_t blas_compactions{0};
    std::uint64_t blas_copies{0};
    std::uint64_t tlas_builds{0};
    std::uint64_t tlas_updates{0};
    std::uint64_t dispatch_rays_calls{0};
    std::uint64_t total_as_build_cpu_ns{0};
    std::uint64_t total_dispatch_rays_cpu_ns{0};
    std::uint64_t rtpso_cache_hits{0};
    std::uint64_t rtpso_cache_misses{0};
    memory::LockContentionSnapshot contention{};
};

// Production DXR 1.0 & 1.1 manager (ADR-049, Lock Level 0.69).
// Never holds its internal mutex during ID3D12Device5::CreateStateObject or CPU fence waits.
class RaytracingManager {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<RaytracingManager>> create(
        D3d12DeviceContext& device,
        GpuMemoryManager& gpu_memory,
        memory::RetirementManager& retirement,
        memory::ITimelineProvider& timelines,
        const RaytracingConfig& config = {}) noexcept;

    ~RaytracingManager() noexcept;

    RaytracingManager(const RaytracingManager&) = delete;
    RaytracingManager& operator=(const RaytracingManager&) = delete;

    [[nodiscard]] bool is_raytracing_supported() const noexcept;
    [[nodiscard]] bool is_inline_rayquery_supported() const noexcept;
    [[nodiscard]] std::uint32_t raytracing_tier() const noexcept;

    // --- BLAS / TLAS Lifecycle (always emits mandatory post-build/update/copy UAV barrier) ---

    [[nodiscard]] core::Result<BlasBuildResult> build_blas(
        ID3D12GraphicsCommandList* cmd_list,
        const BlasBuildDesc& desc) noexcept;

    [[nodiscard]] core::Result<std::uint64_t> update_blas(
        ID3D12GraphicsCommandList* cmd_list,
        BlasHandle blas,
        std::span<const BlasTriangleGeometryDesc> updated_geometries) noexcept;

    [[nodiscard]] core::Result<BlasHandle> copy_blas(
        ID3D12GraphicsCommandList* cmd_list,
        BlasHandle source_blas,
        std::string_view debug_name = {}) noexcept;

    [[nodiscard]] core::Result<TlasBuildResult> build_tlas(
        ID3D12GraphicsCommandList* cmd_list,
        const TlasBuildDesc& desc) noexcept;

    [[nodiscard]] core::Result<std::uint64_t> update_tlas(
        ID3D12GraphicsCommandList* cmd_list,
        TlasHandle tlas,
        std::span<const TlasInstanceDesc> updated_instances) noexcept;

    // --- Two-Phase Fence-Gated BLAS Compaction (ADR-049) ---

    [[nodiscard]] core::Result<CompactionQueryHandle> record_blas_compaction_query(
        ID3D12GraphicsCommandList* cmd_list,
        BlasHandle blas) noexcept;

    [[nodiscard]] core::Status seal_compaction_query(
        CompactionQueryHandle query,
        memory::FenceDependency query_fence) noexcept;

    // Verifies timelines.completed_epoch(query_fence.domain) >= query_fence.required_epoch
    // before reading back compacted size; allocates compacted AS, records COPY_MODE_COMPACT
    // + UAV barrier, and retires the uncompacted source BLAS through RetirementManager.
    [[nodiscard]] core::Result<CompactionResult> compact_blas_after_fence(
        ID3D12GraphicsCommandList* cmd_list,
        CompactionQueryHandle query,
        std::span<const memory::FenceDependency> compact_copy_deps = {}) noexcept;

    // --- Fence-Safe Scratch & Pending Compaction Source Retirement ---

    [[nodiscard]] core::Status seal_scratch_allocation(
        std::uint64_t scratch_token,
        std::span<const memory::FenceDependency> deps) noexcept;

    // Seals all currently unsealed scratch buffers, instance-upload buffers, and pending
    // compacted-source BLAS retirements against the just-submitted queue fence epoch.
    [[nodiscard]] core::Status seal_pending_submissions(
        std::span<const memory::FenceDependency> deps) noexcept;

    // --- RTPSO & Validated Shader Binding Table (64 B base / 32 B stride) ---

    [[nodiscard]] core::Result<RtPipelineHandle> create_state_object(
        const RtStateObjectDesc& desc) noexcept;

    [[nodiscard]] core::Result<SbtAllocation> build_shader_binding_table(
        const SbtBuildDesc& desc) noexcept;

    [[nodiscard]] core::Status record_dispatch_rays(
        ID3D12GraphicsCommandList* cmd_list,
        RtPipelineHandle pipeline,
        SbtHandle sbt,
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t depth = 1u) noexcept;

    // --- Queries, SRV Helpers & Deferred Retirement ---

    [[nodiscard]] core::Result<BlasInfo> query_blas(BlasHandle handle) const noexcept;
    [[nodiscard]] core::Result<TlasInfo> query_tlas(TlasHandle handle) const noexcept;
    [[nodiscard]] core::Result<SbtAllocation> query_sbt(SbtHandle handle) const noexcept;
    [[nodiscard]] std::uint64_t get_blas_gpu_va(BlasHandle handle) const noexcept;
    [[nodiscard]] std::uint64_t get_tlas_gpu_va(TlasHandle handle) const noexcept;
    [[nodiscard]] ID3D12StateObject* native_state_object(RtPipelineHandle handle) const noexcept;

    // Writes a D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE SRV into the given
    // CPU descriptor handle (supports both DispatchRays & SM 6.5+ inline RayQuery).
    [[nodiscard]] core::Status create_tlas_srv(
        TlasHandle tlas,
        std::uint64_t cpu_descriptor_ptr) const noexcept;

    [[nodiscard]] core::Status retire_blas(
        BlasHandle handle,
        std::span<const memory::FenceDependency> deps = {}) noexcept;

    [[nodiscard]] core::Status retire_tlas(
        TlasHandle handle,
        std::span<const memory::FenceDependency> deps = {}) noexcept;

    [[nodiscard]] core::Status retire_sbt(
        SbtHandle handle,
        std::span<const memory::FenceDependency> deps = {}) noexcept;

    [[nodiscard]] core::Status retire_state_object(
        RtPipelineHandle handle,
        std::span<const memory::FenceDependency> deps = {}) noexcept;

    [[nodiscard]] RaytracingMetrics metrics() const noexcept;

    void shutdown() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit RaytracingManager(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
