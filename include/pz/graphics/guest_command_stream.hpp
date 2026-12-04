// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/execute_indirect.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/subresource_state.hpp"

namespace pz::graphics {

class ICommandRecorder;

// =============================================================================
// Layer 1: Original Project Zero Synthetic Guest Command Packet Vocabulary
// (Explicitly an original Project Zero synthetic format — NOT Xbox GPU PM4
//  or undocumented console hardware packets! ADR-027.)
// =============================================================================

enum class GuestCommandOpcode : std::uint16_t {
    Nop = 0,
    SetGraphicsPipeline = 1,
    SetComputePipeline = 2,
    SetViewportScissor = 3,
    SetRootConstants = 4,
    SetRootCbv = 5,
    SetRootDescriptorTable = 6,
    SetVertexBuffer = 7,
    SetIndexBuffer = 8,
    DrawInstanced = 9,
    DrawIndexedInstanced = 10,
    Dispatch = 11,
    ExecuteIndirect = 12,
    ResourceTransition = 13,
    UavBarrier = 14,
    BeginMarker = 15,
    EndMarker = 16,
    // Milestone 8 guest-driven multi-pass render/copy/barrier opcodes (ADR-038)
    SetRenderTargets = 17,
    ClearRenderTarget = 18,
    ClearDepthStencil = 19,
    SetBlendFactor = 20,
    SetStencilRef = 21,
    CopyBufferRegion = 22,
    CopyTextureRegion = 23,
    AliasingBarrier = 24,
    // Milestone 10 advanced GPU execution opcodes (ADR-050)
    DispatchMesh = 25,
    SetShadingRate = 26,
    // Explicitly unsupported in Milestone 6-8 (DXR deferred to Milestone 10, ADR-027).
    DispatchRaysUnsupportedInM6 = 0xFF00u,
};

struct GuestCommandHeader {
    std::uint16_t opcode{0};
    std::uint16_t flags{0};
    std::uint32_t payload_bytes{0};
};
static_assert(sizeof(GuestCommandHeader) == 8);

struct GuestCmdSetPipeline {
    std::uint64_t pipeline_handle{0};
    std::uint32_t primitive_topology{4};  // D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST = 4
    std::uint32_t reserved{0};
};

struct GuestCmdSetViewportScissor {
    float top_left_x{0.0f};
    float top_left_y{0.0f};
    float width{0.0f};
    float height{0.0f};
    float min_depth{0.0f};
    float max_depth{1.0f};
    std::int32_t scissor_left{0};
    std::int32_t scissor_top{0};
    std::int32_t scissor_right{0};
    std::int32_t scissor_bottom{0};
};

struct GuestCmdSetRootConstantsHeader {
    std::uint32_t is_compute{0};
    std::uint32_t root_index{0};
    std::uint32_t dest_offset{0};
    std::uint32_t num_32bit_values{0};
    // Followed immediately by `num_32bit_values * 4` bytes of constant data.
};

struct GuestCmdSetRootCbv {
    std::uint32_t is_compute{0};
    std::uint32_t root_index{0};
    std::uint64_t resource_id{0};
    std::uint64_t byte_offset{0};
};

struct GuestCmdSetRootTable {
    std::uint32_t is_compute{0};
    std::uint32_t root_index{0};
    std::uint64_t gpu_descriptor_ptr{0};
};

struct GuestCmdSetVertexBuffer {
    std::uint32_t slot{0};
    std::uint32_t stride_bytes{0};
    std::uint64_t resource_id{0};
    std::uint64_t byte_offset{0};
    std::uint32_t size_bytes{0};
    std::uint32_t reserved{0};
};

struct GuestCmdSetIndexBuffer {
    std::uint64_t resource_id{0};
    std::uint64_t byte_offset{0};
    std::uint32_t size_bytes{0};
    std::uint32_t is_uint32{1};  // 1 = DXGI_FORMAT_R32_UINT, 0 = DXGI_FORMAT_R16_UINT
};

struct GuestCmdDrawInstanced {
    std::uint32_t vertex_count{0};
    std::uint32_t instance_count{0};
    std::uint32_t start_vertex{0};
    std::uint32_t start_instance{0};
};

struct GuestCmdDrawIndexedInstanced {
    std::uint32_t index_count{0};
    std::uint32_t instance_count{0};
    std::uint32_t start_index{0};
    std::int32_t base_vertex{0};
    std::uint32_t start_instance{0};
    std::uint32_t reserved{0};
};

struct GuestCmdDispatch {
    std::uint32_t group_x{0};
    std::uint32_t group_y{0};
    std::uint32_t group_z{0};
    std::uint32_t reserved{0};
};

struct GuestCmdExecuteIndirect {
    std::uint64_t indirect_signature_handle{0};
    std::uint64_t argument_buffer_id{0};
    std::uint64_t argument_buffer_offset{0};
    std::uint64_t count_buffer_id{0};
    std::uint64_t count_buffer_offset{0};
    std::uint32_t max_command_count{0};
    std::uint32_t reserved{0};
};

struct GuestCmdResourceTransition {
    std::uint64_t resource_id{0};
    std::uint32_t before_state{0};
    std::uint32_t after_state{0};
    std::uint32_t subresource{kAllSubresources};
    std::uint32_t reserved{0};
};

struct GuestCmdUavBarrier {
    std::uint64_t resource_id{0};
};

// Milestone 8 packet payloads (ADR-038)
struct GuestCmdSetRenderTargets {
    std::uint32_t num_rtvs{0};  // 0..8
    std::uint32_t has_dsv{0};
    std::array<std::uint64_t, 8> rtv_cpu_handles{};
    std::uint64_t dsv_cpu_handle{0};
};

struct GuestCmdClearRenderTarget {
    std::uint64_t rtv_cpu_handle{0};
    float rgba[4]{0.0f, 0.0f, 0.0f, 1.0f};
};

struct GuestCmdClearDepthStencil {
    std::uint64_t dsv_cpu_handle{0};
    std::uint32_t clear_depth{1};
    std::uint32_t clear_stencil{0};
    float depth{1.0f};
    std::uint8_t stencil{0};
    std::uint8_t reserved[3]{0, 0, 0};
};

struct GuestCmdSetBlendFactor {
    float rgba[4]{1.0f, 1.0f, 1.0f, 1.0f};
};

struct GuestCmdSetStencilRef {
    std::uint32_t stencil_ref{0};
    std::uint32_t reserved{0};
};

struct GuestCmdCopyBufferRegion {
    std::uint64_t dst_resource_id{0};
    std::uint64_t dst_offset{0};
    std::uint64_t src_resource_id{0};
    std::uint64_t src_offset{0};
    std::uint64_t num_bytes{0};
};

struct GuestCmdCopyTextureRegion {
    std::uint64_t dst_resource_id{0};
    std::uint32_t dst_subresource{0};
    std::uint32_t dst_x{0};
    std::uint32_t dst_y{0};
    std::uint32_t dst_z{0};
    std::uint64_t src_resource_id{0};
    std::uint32_t src_subresource{0};
    std::uint32_t src_is_placed_footprint{0};  // 0 = subresource-to-subresource, 1 = buffer footprint -> texture
    std::uint64_t src_footprint_offset{0};
    std::uint32_t src_footprint_format{0};
    std::uint32_t src_footprint_width{0};
    std::uint32_t src_footprint_height{0};
    std::uint32_t src_footprint_depth{1};
    std::uint32_t src_footprint_row_pitch{0};
    std::uint32_t reserved{0};
};

struct GuestCmdAliasingBarrier {
    std::uint64_t before_resource_id{0};
    std::uint64_t after_resource_id{0};
};

// Milestone 10 packet payloads (ADR-050)
struct GuestCmdDispatchMesh {
    std::uint32_t group_x{0};
    std::uint32_t group_y{0};
    std::uint32_t group_z{0};
    std::uint32_t reserved{0};
};

struct GuestCmdSetShadingRate {
    std::uint32_t base_rate{0};           // D3D12_SHADING_RATE (0=1x1, 1=1x2, 4=2x1, 5=2x2)
    std::uint32_t primitive_combiner{0};  // D3D12_SHADING_RATE_COMBINER
    std::uint32_t image_combiner{0};      // D3D12_SHADING_RATE_COMBINER
    std::uint32_t has_combiners{0};
};

// Helper builder for constructing valid synthetic guest command packet byte streams.
class GuestCommandStreamBuilder {
public:
    void clear() noexcept { bytes_.clear(); }
    [[nodiscard]] std::span<const std::byte> data() const noexcept { return bytes_; }
    [[nodiscard]] std::size_t size_bytes() const noexcept { return bytes_.size(); }

    void append_nop();
    void append_set_graphics_pipeline(PipelineHandle pso, std::uint32_t topology = 4u);
    void append_set_compute_pipeline(PipelineHandle pso);
    void append_set_viewport_scissor(const GuestCmdSetViewportScissor& vp);
    void append_set_root_constants(
        bool is_compute,
        std::uint32_t root_index,
        std::span<const std::uint32_t> values,
        std::uint32_t dest_offset = 0);
    void append_set_root_cbv(
        bool is_compute,
        std::uint32_t root_index,
        GpuResourceId resource_id,
        std::uint64_t byte_offset = 0);
    void append_set_root_table(
        bool is_compute,
        std::uint32_t root_index,
        std::uint64_t gpu_descriptor_ptr);
    void append_set_vertex_buffer(
        std::uint32_t slot,
        GpuResourceId resource_id,
        std::uint64_t byte_offset,
        std::uint32_t size_bytes,
        std::uint32_t stride_bytes);
    void append_set_index_buffer(
        GpuResourceId resource_id,
        std::uint64_t byte_offset,
        std::uint32_t size_bytes,
        bool is_uint32 = true);
    void append_draw_instanced(
        std::uint32_t vertex_count,
        std::uint32_t instance_count,
        std::uint32_t start_vertex = 0,
        std::uint32_t start_instance = 0);
    void append_draw_indexed_instanced(
        std::uint32_t index_count,
        std::uint32_t instance_count,
        std::uint32_t start_index = 0,
        std::int32_t base_vertex = 0,
        std::uint32_t start_instance = 0);
    void append_dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z);
    void append_execute_indirect(const GuestCmdExecuteIndirect& cmd);
    void append_resource_transition(
        GpuResourceId resource_id,
        GpuResourceState before_state,
        GpuResourceState after_state,
        std::uint32_t subresource = kAllSubresources);
    void append_uav_barrier(GpuResourceId resource_id);
    void append_begin_marker(std::string_view label);
    void append_end_marker();

    // Milestone 8 builders (ADR-038)
    void append_set_render_targets(
        std::span<const CpuDescriptorHandle> rtvs,
        std::optional<CpuDescriptorHandle> dsv = std::nullopt);
    void append_clear_render_target(CpuDescriptorHandle rtv, const float rgba[4]);
    void append_clear_depth_stencil(
        CpuDescriptorHandle dsv,
        bool clear_depth,
        bool clear_stencil,
        float depth,
        std::uint8_t stencil);
    void append_set_blend_factor(const float rgba[4]);
    void append_set_stencil_ref(std::uint32_t stencil_ref);
    void append_copy_buffer_region(
        GpuResourceId dst_id,
        std::uint64_t dst_offset,
        GpuResourceId src_id,
        std::uint64_t src_offset,
        std::uint64_t num_bytes);
    void append_copy_texture_region(const GuestCmdCopyTextureRegion& cmd);
    void append_aliasing_barrier(GpuResourceId before_id, GpuResourceId after_id);
    // Milestone 10 builders (ADR-050)
    void append_dispatch_mesh(std::uint32_t x, std::uint32_t y, std::uint32_t z);
    void append_set_shading_rate(
        std::uint32_t base_rate,
        std::uint32_t primitive_combiner = 0u,
        std::uint32_t image_combiner = 0u,
        bool has_combiners = false);

private:
    void append_packet(GuestCommandOpcode op, const void* payload, std::uint32_t payload_bytes);
    std::vector<std::byte> bytes_{};
};

// =============================================================================
// Layer 2: Validated Runtime Command Stream (handles/bounds/state verified)
// =============================================================================

struct ValidatedCommand {
    GuestCommandOpcode opcode{GuestCommandOpcode::Nop};
    ID3D12PipelineState* pso{nullptr};
    ID3D12RootSignature* root_sig{nullptr};
    RootSignatureHandle bound_root_sig_handle{};
    ID3D12Resource* resource{nullptr};
    ID3D12Resource* resource_b{nullptr};  // src resource for Copy*, after resource for AliasingBarrier
    std::uint64_t gpu_va{0};
    std::uint64_t u64_a{0};
    std::uint64_t u64_b{0};
    std::uint64_t u64_c{0};
    std::uint32_t u32_a{0};
    std::uint32_t u32_b{0};
    std::uint32_t u32_c{0};
    std::uint32_t u32_d{0};
    std::int32_t i32_a{0};
    std::array<float, 4> f32_vec{0.0f, 0.0f, 0.0f, 0.0f};
    std::array<std::uint64_t, 8> cpu_desc_ptrs{};
    std::uint64_t dsv_desc_ptr{0};
    GuestCmdCopyTextureRegion copy_tex{};
    GuestCmdSetViewportScissor viewport{};
    IndirectExecutionDesc indirect_exec{};
    std::vector<std::uint32_t> constants{};
    std::string marker{};
};

struct ValidatedCommandStream {
    GpuQueueType target_queue{GpuQueueType::Direct};
    std::vector<ValidatedCommand> commands{};
    std::vector<GpuResourceId> referenced_resources{};
    std::vector<PipelineHandle> referenced_pipelines{};
    std::uint64_t source_packet_count{0};
};

// =============================================================================
// Layer 3: Validator + Lowering onto ICommandRecorder (Direct or Command IR)
// =============================================================================

struct ParallelStreamSlice {
    std::size_t begin_index{0};
    std::size_t end_index{0};
};

class GuestCommandValidator {
public:
    GuestCommandValidator() noexcept = default;
    ~GuestCommandValidator() noexcept;

    GuestCommandValidator(const GuestCommandValidator&) = delete;
    GuestCommandValidator& operator=(const GuestCommandValidator&) = delete;
    GuestCommandValidator(GuestCommandValidator&&) noexcept;
    GuestCommandValidator& operator=(GuestCommandValidator&&) noexcept;

    [[nodiscard]] core::Result<ValidatedCommandStream> validate_stream(
        std::span<const std::byte> packet_bytes,
        GpuQueueType target_queue,
        const PipelineCache& pipelines,
        const GpuMemoryManager& gpu_mem,
        const IndirectExecutionManager* indirect_mgr = nullptr,
        const DescriptorSystem* descriptors = nullptr) const noexcept;

    [[nodiscard]] core::Status execute_validated_stream(
        const ValidatedCommandStream& stream,
        ICommandRecorder& recorder,
        SubresourceStateTracker* state_tracker = nullptr,
        const IndirectExecutionManager* indirect_mgr = nullptr) const noexcept;

    // Lowers a deterministic subrange [begin_index, end_index) of a ValidatedCommandStream
    // onto a thread-owned ICommandRecorder (ADR-034).
    [[nodiscard]] core::Status lower_validated_stream_slice(
        const ValidatedCommandStream& stream,
        std::size_t begin_index,
        std::size_t end_index,
        ICommandRecorder& recorder,
        SubresourceStateTracker* state_tracker = nullptr,
        const IndirectExecutionManager* indirect_mgr = nullptr) const noexcept;

    // Partitions & lowers slices across `target_leases` in parallel (1..8 threads) using a
    // lazily-initialized RAII worker pool while preserving deterministic command-list order
    // for CommandContextPool::submit_batch_and_recycle.
    [[nodiscard]] core::Status lower_stream_parallel(
        const ValidatedCommandStream& stream,
        std::span<CommandContextLease> target_leases,
        std::span<const ParallelStreamSlice> slices,
        const std::function<void(ICommandRecorder&, std::size_t)>& per_slice_prelude = {},
        const IndirectExecutionManager* indirect_mgr = nullptr) const noexcept;

private:
    struct ParallelPool;
    mutable std::atomic<ParallelPool*> parallel_pool_{nullptr};
};

}  // namespace pz::graphics
