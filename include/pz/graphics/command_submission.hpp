// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <d3d12.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

#include "pz/core/error.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/gpu_queues.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::graphics {

class ICommandRecorder {
public:
    virtual ~ICommandRecorder() = default;

    [[nodiscard]] virtual GpuQueueType queue_type() const noexcept = 0;
    [[nodiscard]] virtual bool is_command_ir_mode() const noexcept = 0;
    [[nodiscard]] virtual ID3D12GraphicsCommandList* native_command_list() const noexcept = 0;

    // Explicit barrier recording — zero speculative barrier elision (ADR-026).
    virtual void transition_resource(
        ID3D12Resource* resource,
        D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after,
        std::uint32_t subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) noexcept = 0;

    void transition_resource(
        ID3D12Resource* resource,
        GpuResourceState before,
        GpuResourceState after,
        std::uint32_t subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES) noexcept {
        transition_resource(
            resource,
            static_cast<D3D12_RESOURCE_STATES>(before),
            static_cast<D3D12_RESOURCE_STATES>(after),
            subresource);
    }

    virtual void uav_barrier(ID3D12Resource* resource) noexcept = 0;
    virtual void aliasing_barrier(ID3D12Resource* before, ID3D12Resource* after) noexcept = 0;
    virtual void flush_barriers() noexcept = 0;

    virtual void copy_buffer_region(
        ID3D12Resource* dst,
        std::uint64_t dst_offset,
        ID3D12Resource* src,
        std::uint64_t src_offset,
        std::uint64_t num_bytes) noexcept = 0;

    virtual void copy_texture_region(
        const D3D12_TEXTURE_COPY_LOCATION& dst,
        std::uint32_t dst_x,
        std::uint32_t dst_y,
        std::uint32_t dst_z,
        const D3D12_TEXTURE_COPY_LOCATION& src,
        const D3D12_BOX* src_box = nullptr) noexcept = 0;

    virtual void clear_render_target(
        D3D12_CPU_DESCRIPTOR_HANDLE rtv,
        const float rgba[4]) noexcept = 0;

    virtual void clear_depth_stencil(
        D3D12_CPU_DESCRIPTOR_HANDLE dsv,
        D3D12_CLEAR_FLAGS flags,
        float depth,
        std::uint8_t stencil) noexcept = 0;

    virtual void set_descriptor_heaps(
        std::span<ID3D12DescriptorHeap* const> heaps) noexcept = 0;

    virtual void set_compute_pipeline(
        ID3D12RootSignature* root_sig,
        ID3D12PipelineState* pso) noexcept = 0;

    virtual void set_graphics_pipeline(
        ID3D12RootSignature* root_sig,
        ID3D12PipelineState* pso,
        D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) noexcept = 0;

    virtual void set_compute_root_descriptor_table(
        std::uint32_t root_index,
        D3D12_GPU_DESCRIPTOR_HANDLE base_handle) noexcept = 0;

    virtual void set_graphics_root_descriptor_table(
        std::uint32_t root_index,
        D3D12_GPU_DESCRIPTOR_HANDLE base_handle) noexcept = 0;

    virtual void set_compute_root_32bit_constants(
        std::uint32_t root_index,
        std::uint32_t num_32bit_values,
        const void* src_data,
        std::uint32_t dest_offset = 0) noexcept = 0;

    virtual void set_graphics_root_32bit_constants(
        std::uint32_t root_index,
        std::uint32_t num_32bit_values,
        const void* src_data,
        std::uint32_t dest_offset = 0) noexcept = 0;

    virtual void set_compute_root_cbv(
        std::uint32_t root_index,
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va) noexcept = 0;

    virtual void set_graphics_root_cbv(
        std::uint32_t root_index,
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va) noexcept = 0;

    // Milestone 10 (ADR-049/050): Root SRV (TLAS GPU VA for RayQuery/DXR), Mesh Shaders,
    // Variable Rate Shading (ID3D12GraphicsCommandList5), and Native Enhanced Barriers (CL7).
    virtual void set_compute_root_srv(
        std::uint32_t root_index,
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va) noexcept = 0;

    virtual void set_graphics_root_srv(
        std::uint32_t root_index,
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va) noexcept = 0;

    virtual void dispatch_mesh(
        std::uint32_t group_count_x,
        std::uint32_t group_count_y,
        std::uint32_t group_count_z) noexcept = 0;

    virtual void set_shading_rate(
        D3D12_SHADING_RATE base_rate,
        const D3D12_SHADING_RATE_COMBINER* combiners = nullptr) noexcept = 0;

    virtual void set_shading_rate_image(ID3D12Resource* vrs_image) noexcept = 0;

    virtual void enhanced_global_barrier(const D3D12_GLOBAL_BARRIER& barrier) noexcept = 0;
    virtual void enhanced_buffer_barrier(const D3D12_BUFFER_BARRIER& barrier) noexcept = 0;
    virtual void enhanced_texture_barrier(const D3D12_TEXTURE_BARRIER& barrier) noexcept = 0;

    virtual void set_render_targets(
        std::span<const D3D12_CPU_DESCRIPTOR_HANDLE> rtvs,
        const D3D12_CPU_DESCRIPTOR_HANDLE* dsv = nullptr) noexcept = 0;

    virtual void set_blend_factor(const float rgba[4]) noexcept = 0;
    virtual void set_stencil_ref(std::uint32_t stencil_ref) noexcept = 0;

    virtual void set_viewport_and_scissor(
        const D3D12_VIEWPORT& viewport,
        const D3D12_RECT& scissor) noexcept = 0;

    virtual void set_vertex_buffers(
        std::uint32_t start_slot,
        std::span<const D3D12_VERTEX_BUFFER_VIEW> views) noexcept = 0;

    virtual void set_index_buffer(const D3D12_INDEX_BUFFER_VIEW* view) noexcept = 0;

    virtual void dispatch(
        std::uint32_t group_count_x,
        std::uint32_t group_count_y,
        std::uint32_t group_count_z) noexcept = 0;

    virtual void draw_instanced(
        std::uint32_t vertex_count,
        std::uint32_t instance_count,
        std::uint32_t start_vertex = 0,
        std::uint32_t start_instance = 0) noexcept = 0;

    virtual void draw_indexed_instanced(
        std::uint32_t index_count,
        std::uint32_t instance_count,
        std::uint32_t start_index = 0,
        std::int32_t base_vertex = 0,
        std::uint32_t start_instance = 0) noexcept = 0;

    virtual void execute_indirect(
        ID3D12CommandSignature* cmd_sig,
        std::uint32_t max_cmd_count,
        ID3D12Resource* arg_buffer,
        std::uint64_t arg_offset,
        ID3D12Resource* count_buffer = nullptr,
        std::uint64_t count_offset = 0) noexcept = 0;

    virtual void begin_event_marker(std::string_view label) noexcept = 0;
    virtual void end_event_marker() noexcept = 0;

    [[nodiscard]] virtual std::uint64_t recorded_command_count() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t recorded_barrier_count() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t coalesced_barrier_count() const noexcept = 0;
    [[nodiscard]] virtual core::Status close() noexcept = 0;
};

struct CommandPoolMetrics {
    std::uint64_t total_allocators_created{0};
    std::uint64_t total_allocators_reused{0};
    std::uint64_t total_allocator_resets{0};
    std::uint32_t in_flight_contexts{0};
    std::uint32_t ready_contexts{0};
    memory::LockContentionSnapshot contention{};
};

class CommandContextPool;

class CommandContextLease {
public:
    CommandContextLease() noexcept = default;
    ~CommandContextLease() noexcept;

    CommandContextLease(CommandContextLease&& other) noexcept;
    CommandContextLease& operator=(CommandContextLease&& other) noexcept;

    CommandContextLease(const CommandContextLease&) = delete;
    CommandContextLease& operator=(const CommandContextLease&) = delete;

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] GpuQueueType queue_type() const noexcept;
    [[nodiscard]] ICommandRecorder& recorder() noexcept;
    [[nodiscard]] const ICommandRecorder& recorder() const noexcept;
    [[nodiscard]] ID3D12GraphicsCommandList* native_command_list() const noexcept;

private:
    friend class CommandContextPool;
    struct Entry;

    CommandContextLease(CommandContextPool* pool, Entry* entry) noexcept;

    CommandContextPool* pool_{nullptr};
    Entry* entry_{nullptr};
};

class CommandContextPool {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<CommandContextPool>> create(
        D3d12DeviceContext& device,
        memory::ITimelineProvider& timelines,
        bool default_enable_command_ir = false,
        bool default_enable_ir_barrier_coalescing = false) noexcept;

    ~CommandContextPool() noexcept;

    CommandContextPool(const CommandContextPool&) = delete;
    CommandContextPool& operator=(const CommandContextPool&) = delete;

    // Pre-allocates `count` ready (ID3D12CommandAllocator, ID3D12GraphicsCommandList) pairs
    // up front so multi-threaded workers never suffer cold allocator creation spikes (ADR-034).
    [[nodiscard]] core::Status prewarm_contexts(
        GpuQueueType queue_type,
        std::uint32_t count) noexcept;

    // Leases a reset (ID3D12CommandAllocator, ID3D12GraphicsCommandList) pair.
    // Prefers thread-affine ready contexts to minimize cross-core cache traffic;
    // allocators are NEVER reset until all dependent GPU fence epochs have completed!
    [[nodiscard]] core::Result<CommandContextLease> acquire_context(
        GpuQueueType queue_type,
        std::optional<bool> override_command_ir = std::nullopt,
        std::optional<bool> override_ir_barrier_coalescing = std::nullopt) noexcept;

    // Closes recorder, submits command list to queue, and schedules allocator reuse
    // strictly after the signaled epoch (plus any extra cross-queue dependencies) completes.
    [[nodiscard]] core::Result<CommandSubmissionTicket> submit_and_recycle(
        CommandContextLease lease,
        GpuQueueContext& queue,
        std::span<const memory::FenceDependency> extra_deps = {}) noexcept;

    // Closes all `leases` in deterministic array order, submits them in a SINGLE
    // ID3D12CommandQueue::ExecuteCommandLists(N) + single fence Signal, and recycles all
    // allocators strictly after the batch epoch (plus extra_deps) completes (ADR-034).
    [[nodiscard]] core::Result<CommandSubmissionTicket> submit_batch_and_recycle(
        std::span<CommandContextLease> leases,
        GpuQueueContext& queue,
        std::span<const memory::FenceDependency> extra_deps = {}) noexcept;

    // Recycles a manually submitted context strictly after fence_deps complete.
    void recycle_after_submission(
        CommandContextLease lease,
        std::span<const memory::FenceDependency> fence_deps) noexcept;

    void reclaim_completed() noexcept;

    [[nodiscard]] CommandPoolMetrics metrics(GpuQueueType queue_type) const noexcept;

    void shutdown() noexcept;

private:
    friend class CommandContextLease;
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit CommandContextPool(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    void return_unsubmitted(CommandContextLease::Entry* entry) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
