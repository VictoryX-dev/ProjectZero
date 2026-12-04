// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <pz/graphics/command_submission.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;

[[nodiscard]] D3D12_COMMAND_LIST_TYPE to_d3d12_type(GpuQueueType q) noexcept {
    switch (q) {
        case GpuQueueType::Direct: return D3D12_COMMAND_LIST_TYPE_DIRECT;
        case GpuQueueType::Compute: return D3D12_COMMAND_LIST_TYPE_COMPUTE;
        case GpuQueueType::Copy: return D3D12_COMMAND_LIST_TYPE_COPY;
        case GpuQueueType::Count: break;
    }
    return D3D12_COMMAND_LIST_TYPE_DIRECT;
}

[[nodiscard]] bool all_deps_completed(
    const memory::ITimelineProvider& timelines,
    std::span<const memory::FenceDependency> deps) noexcept {
    for (const auto& dep : deps) {
        if (!dep.domain.is_valid() || dep.required_epoch == 0) {
            continue;
        }
        auto cur = timelines.completed_epoch(dep.domain);
        if (!cur.has_value() || *cur < dep.required_epoch) {
            return false;
        }
    }
    return true;
}

// =============================================================================
// DirectD3d12CommandRecorder (Default zero-IR fast path, ADR-026)
// =============================================================================
class DirectD3d12CommandRecorder final : public ICommandRecorder {
public:
    void reset_for_list(ID3D12GraphicsCommandList* cmd, GpuQueueType qtype) noexcept {
        cmd_ = cmd;
        cmd5_.Reset();
        cmd6_.Reset();
        cmd7_.Reset();
        if (cmd != nullptr) {
            (void)cmd->QueryInterface(IID_PPV_ARGS(&cmd5_));
            (void)cmd->QueryInterface(IID_PPV_ARGS(&cmd6_));
            (void)cmd->QueryInterface(IID_PPV_ARGS(&cmd7_));
        }
        queue_type_ = qtype;
        pending_barriers_.clear();
        command_count_ = 0;
        barrier_count_ = 0;
        closed_ = false;
    }

    [[nodiscard]] bool is_closed() const noexcept { return closed_; }

    [[nodiscard]] GpuQueueType queue_type() const noexcept override { return queue_type_; }
    [[nodiscard]] bool is_command_ir_mode() const noexcept override { return false; }
    [[nodiscard]] ID3D12GraphicsCommandList* native_command_list() const noexcept override { return cmd_; }

    void transition_resource(
        ID3D12Resource* resource,
        D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after,
        std::uint32_t subresource) noexcept override {
        if (resource == nullptr || before == after) {
            return;
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.Transition.pResource = resource;
        b.Transition.Subresource = subresource;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        try {
            pending_barriers_.push_back(b);
            ++barrier_count_;
        } catch (...) {
            flush_barriers();
            cmd_->ResourceBarrier(1, &b);
            ++barrier_count_;
        }
    }

    void uav_barrier(ID3D12Resource* resource) noexcept override {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.UAV.pResource = resource;
        try {
            pending_barriers_.push_back(b);
            ++barrier_count_;
        } catch (...) {
            flush_barriers();
            cmd_->ResourceBarrier(1, &b);
            ++barrier_count_;
        }
    }

    void aliasing_barrier(ID3D12Resource* before, ID3D12Resource* after) noexcept override {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.Aliasing.pResourceBefore = before;
        b.Aliasing.pResourceAfter = after;
        try {
            pending_barriers_.push_back(b);
            ++barrier_count_;
        } catch (...) {
            flush_barriers();
            cmd_->ResourceBarrier(1, &b);
            ++barrier_count_;
        }
    }

    void flush_barriers() noexcept override {
        if (cmd_ != nullptr && !pending_barriers_.empty()) {
            cmd_->ResourceBarrier(
                static_cast<UINT>(pending_barriers_.size()),
                pending_barriers_.data());
            pending_barriers_.clear();
        }
    }

    void copy_buffer_region(
        ID3D12Resource* dst,
        std::uint64_t dst_offset,
        ID3D12Resource* src,
        std::uint64_t src_offset,
        std::uint64_t num_bytes) noexcept override {
        flush_barriers();
        cmd_->CopyBufferRegion(dst, dst_offset, src, src_offset, num_bytes);
        ++command_count_;
    }

    void copy_texture_region(
        const D3D12_TEXTURE_COPY_LOCATION& dst,
        std::uint32_t dst_x,
        std::uint32_t dst_y,
        std::uint32_t dst_z,
        const D3D12_TEXTURE_COPY_LOCATION& src,
        const D3D12_BOX* src_box) noexcept override {
        flush_barriers();
        cmd_->CopyTextureRegion(&dst, dst_x, dst_y, dst_z, &src, src_box);
        ++command_count_;
    }

    void clear_render_target(
        D3D12_CPU_DESCRIPTOR_HANDLE rtv,
        const float rgba[4]) noexcept override {
        flush_barriers();
        cmd_->ClearRenderTargetView(rtv, rgba, 0, nullptr);
        ++command_count_;
    }

    void clear_depth_stencil(
        D3D12_CPU_DESCRIPTOR_HANDLE dsv,
        D3D12_CLEAR_FLAGS flags,
        float depth,
        std::uint8_t stencil) noexcept override {
        flush_barriers();
        cmd_->ClearDepthStencilView(dsv, flags, depth, stencil, 0, nullptr);
        ++command_count_;
    }

    void set_descriptor_heaps(std::span<ID3D12DescriptorHeap* const> heaps) noexcept override {
        if (!heaps.empty()) {
            cmd_->SetDescriptorHeaps(static_cast<UINT>(heaps.size()), heaps.data());
            ++command_count_;
        }
    }

    void set_compute_pipeline(
        ID3D12RootSignature* root_sig,
        ID3D12PipelineState* pso) noexcept override {
        if (root_sig != nullptr) {
            cmd_->SetComputeRootSignature(root_sig);
        }
        if (pso != nullptr) {
            cmd_->SetPipelineState(pso);
        }
        ++command_count_;
    }

    void set_graphics_pipeline(
        ID3D12RootSignature* root_sig,
        ID3D12PipelineState* pso,
        D3D12_PRIMITIVE_TOPOLOGY topology) noexcept override {
        if (root_sig != nullptr) {
            cmd_->SetGraphicsRootSignature(root_sig);
        }
        if (pso != nullptr) {
            cmd_->SetPipelineState(pso);
        }
        cmd_->IASetPrimitiveTopology(topology);
        ++command_count_;
    }

    void set_compute_root_descriptor_table(
        std::uint32_t root_index,
        D3D12_GPU_DESCRIPTOR_HANDLE base_handle) noexcept override {
        cmd_->SetComputeRootDescriptorTable(root_index, base_handle);
        ++command_count_;
    }

    void set_graphics_root_descriptor_table(
        std::uint32_t root_index,
        D3D12_GPU_DESCRIPTOR_HANDLE base_handle) noexcept override {
        cmd_->SetGraphicsRootDescriptorTable(root_index, base_handle);
        ++command_count_;
    }

    void set_compute_root_32bit_constants(
        std::uint32_t root_index,
        std::uint32_t num_32bit_values,
        const void* src_data,
        std::uint32_t dest_offset) noexcept override {
        cmd_->SetComputeRoot32BitConstants(root_index, num_32bit_values, src_data, dest_offset);
        ++command_count_;
    }

    void set_graphics_root_32bit_constants(
        std::uint32_t root_index,
        std::uint32_t num_32bit_values,
        const void* src_data,
        std::uint32_t dest_offset) noexcept override {
        cmd_->SetGraphicsRoot32BitConstants(root_index, num_32bit_values, src_data, dest_offset);
        ++command_count_;
    }

    void set_compute_root_cbv(
        std::uint32_t root_index,
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va) noexcept override {
        cmd_->SetComputeRootConstantBufferView(root_index, gpu_va);
        ++command_count_;
    }

    void set_graphics_root_cbv(
        std::uint32_t root_index,
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va) noexcept override {
        cmd_->SetGraphicsRootConstantBufferView(root_index, gpu_va);
        ++command_count_;
    }

    void set_compute_root_srv(
        std::uint32_t root_index,
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va) noexcept override {
        cmd_->SetComputeRootShaderResourceView(root_index, gpu_va);
        ++command_count_;
    }

    void set_graphics_root_srv(
        std::uint32_t root_index,
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va) noexcept override {
        cmd_->SetGraphicsRootShaderResourceView(root_index, gpu_va);
        ++command_count_;
    }

    void dispatch_mesh(
        std::uint32_t group_count_x,
        std::uint32_t group_count_y,
        std::uint32_t group_count_z) noexcept override {
        flush_barriers();
        if (cmd6_) {
            cmd6_->DispatchMesh(group_count_x, group_count_y, group_count_z);
            ++command_count_;
        }
    }

    void set_shading_rate(
        D3D12_SHADING_RATE base_rate,
        const D3D12_SHADING_RATE_COMBINER* combiners) noexcept override {
        if (cmd5_) {
            cmd5_->RSSetShadingRate(base_rate, combiners);
            ++command_count_;
        }
    }

    void set_shading_rate_image(ID3D12Resource* vrs_image) noexcept override {
        if (cmd5_) {
            cmd5_->RSSetShadingRateImage(vrs_image);
            ++command_count_;
        }
    }

    void enhanced_global_barrier(const D3D12_GLOBAL_BARRIER& barrier) noexcept override {
        flush_barriers();
        if (cmd7_) {
            D3D12_BARRIER_GROUP grp{};
            grp.Type = D3D12_BARRIER_TYPE_GLOBAL;
            grp.NumBarriers = 1;
            grp.pGlobalBarriers = &barrier;
            cmd7_->Barrier(1, &grp);
            ++barrier_count_;
        }
    }

    void enhanced_buffer_barrier(const D3D12_BUFFER_BARRIER& barrier) noexcept override {
        flush_barriers();
        if (cmd7_) {
            D3D12_BARRIER_GROUP grp{};
            grp.Type = D3D12_BARRIER_TYPE_BUFFER;
            grp.NumBarriers = 1;
            grp.pBufferBarriers = &barrier;
            cmd7_->Barrier(1, &grp);
            ++barrier_count_;
        }
    }

    void enhanced_texture_barrier(const D3D12_TEXTURE_BARRIER& barrier) noexcept override {
        flush_barriers();
        if (cmd7_) {
            D3D12_BARRIER_GROUP grp{};
            grp.Type = D3D12_BARRIER_TYPE_TEXTURE;
            grp.NumBarriers = 1;
            grp.pTextureBarriers = &barrier;
            cmd7_->Barrier(1, &grp);
            ++barrier_count_;
        }
    }

    void set_render_targets(
        std::span<const D3D12_CPU_DESCRIPTOR_HANDLE> rtvs,
        const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) noexcept override {
        cmd_->OMSetRenderTargets(
            static_cast<UINT>(rtvs.size()),
            rtvs.empty() ? nullptr : rtvs.data(),
            FALSE,
            dsv);
        ++command_count_;
    }

    void set_blend_factor(const float rgba[4]) noexcept override {
        if (rgba != nullptr) {
            cmd_->OMSetBlendFactor(rgba);
            ++command_count_;
        }
    }

    void set_stencil_ref(std::uint32_t stencil_ref) noexcept override {
        cmd_->OMSetStencilRef(stencil_ref);
        ++command_count_;
    }

    void set_viewport_and_scissor(
        const D3D12_VIEWPORT& viewport,
        const D3D12_RECT& scissor) noexcept override {
        cmd_->RSSetViewports(1, &viewport);
        cmd_->RSSetScissorRects(1, &scissor);
        ++command_count_;
    }

    void set_vertex_buffers(
        std::uint32_t start_slot,
        std::span<const D3D12_VERTEX_BUFFER_VIEW> views) noexcept override {
        if (!views.empty()) {
            cmd_->IASetVertexBuffers(start_slot, static_cast<UINT>(views.size()), views.data());
            ++command_count_;
        }
    }

    void set_index_buffer(const D3D12_INDEX_BUFFER_VIEW* view) noexcept override {
        cmd_->IASetIndexBuffer(view);
        ++command_count_;
    }

    void dispatch(
        std::uint32_t group_count_x,
        std::uint32_t group_count_y,
        std::uint32_t group_count_z) noexcept override {
        flush_barriers();
        cmd_->Dispatch(group_count_x, group_count_y, group_count_z);
        ++command_count_;
    }

    void draw_instanced(
        std::uint32_t vertex_count,
        std::uint32_t instance_count,
        std::uint32_t start_vertex,
        std::uint32_t start_instance) noexcept override {
        flush_barriers();
        cmd_->DrawInstanced(vertex_count, instance_count, start_vertex, start_instance);
        ++command_count_;
    }

    void draw_indexed_instanced(
        std::uint32_t index_count,
        std::uint32_t instance_count,
        std::uint32_t start_index,
        std::int32_t base_vertex,
        std::uint32_t start_instance) noexcept override {
        flush_barriers();
        cmd_->DrawIndexedInstanced(
            index_count, instance_count, start_index, base_vertex, start_instance);
        ++command_count_;
    }

    void execute_indirect(
        ID3D12CommandSignature* cmd_sig,
        std::uint32_t max_cmd_count,
        ID3D12Resource* arg_buffer,
        std::uint64_t arg_offset,
        ID3D12Resource* count_buffer,
        std::uint64_t count_offset) noexcept override {
        flush_barriers();
        cmd_->ExecuteIndirect(
            cmd_sig, max_cmd_count, arg_buffer, arg_offset, count_buffer, count_offset);
        ++command_count_;
    }

    void begin_event_marker(std::string_view label) noexcept override {
        if (cmd_ == nullptr || label.empty()) {
            return;
        }
        char buf[128]{};
        const std::size_t n = (std::min)(label.size(), sizeof(buf) - 1u);
        std::memcpy(buf, label.data(), n);
        buf[n] = '\0';
        cmd_->BeginEvent(1u, buf, static_cast<UINT>(n + 1u));
    }

    void end_event_marker() noexcept override {
        if (cmd_ != nullptr) {
            cmd_->EndEvent();
        }
    }

    [[nodiscard]] std::uint64_t recorded_command_count() const noexcept override { return command_count_; }
    [[nodiscard]] std::uint64_t recorded_barrier_count() const noexcept override { return barrier_count_; }
    [[nodiscard]] std::uint64_t coalesced_barrier_count() const noexcept override { return 0; }

    [[nodiscard]] core::Status close() noexcept override {
        if (closed_) {
            return {};
        }
        flush_barriers();
        const HRESULT hr = cmd_->Close();
        cmd5_.Reset();
        cmd6_.Reset();
        cmd7_.Reset();
        closed_ = true;
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "ID3D12GraphicsCommandList::Close failed",
                static_cast<std::uint32_t>(hr)));
        }
        return {};
    }

private:
    ID3D12GraphicsCommandList* cmd_{nullptr};
    ComPtr<ID3D12GraphicsCommandList5> cmd5_{};
    ComPtr<ID3D12GraphicsCommandList6> cmd6_{};
    ComPtr<ID3D12GraphicsCommandList7> cmd7_{};
    GpuQueueType queue_type_{GpuQueueType::Direct};
    std::vector<D3D12_RESOURCE_BARRIER> pending_barriers_{};
    std::uint64_t command_count_{0};
    std::uint64_t barrier_count_{0};
    bool closed_{false};
};

// =============================================================================
// LinearCommandIrRecorder (Optional flat arena IR lowering to D3D12, ADR-026)
// =============================================================================
class LinearCommandIrRecorder final : public ICommandRecorder {
public:
    enum class Op : std::uint8_t {
        Transition = 1,
        UavBarrier,
        AliasingBarrier,
        FlushBarriers,
        CopyBuffer,
        CopyTexture,
        ClearRtv,
        ClearDsv,
        SetHeaps,
        SetComputePipeline,
        SetGraphicsPipeline,
        SetComputeTable,
        SetGraphicsTable,
        SetComputeConstants,
        SetGraphicsConstants,
        SetComputeCbv,
        SetGraphicsCbv,
        SetRenderTargets,
        SetBlendFactor,
        SetStencilRef,
        SetViewportScissor,
        SetVertexBuffers,
        SetIndexBuffer,
        Dispatch,
        DrawInstanced,
        DrawIndexedInstanced,
        ExecuteIndirect,
        BeginMarker,
        EndMarker,
        SetComputeSrv,
        SetGraphicsSrv,
        DispatchMesh,
        SetShadingRate,
        SetShadingRateImage,
        EnhancedGlobalBarrier,
        EnhancedBufferBarrier,
        EnhancedTextureBarrier,
    };

    struct PacketHeader {
        Op op{Op::FlushBarriers};
        std::uint32_t payload_bytes{0};
    };

    void reset_for_list(
        ID3D12GraphicsCommandList* cmd,
        GpuQueueType qtype,
        bool enable_coalescing = false) noexcept {
        sink_.reset_for_list(cmd, qtype);
        queue_type_ = qtype;
        enable_coalescing_ = enable_coalescing;
        ir_stream_.clear();
        command_count_ = 0;
        barrier_count_ = 0;
        coalesced_barrier_count_ = 0;
        oom_ = false;
        closed_ = false;
    }

    [[nodiscard]] bool is_closed() const noexcept { return closed_; }

    [[nodiscard]] GpuQueueType queue_type() const noexcept override { return queue_type_; }
    [[nodiscard]] bool is_command_ir_mode() const noexcept override { return true; }
    [[nodiscard]] ID3D12GraphicsCommandList* native_command_list() const noexcept override {
        return sink_.native_command_list();
    }

    void transition_resource(
        ID3D12Resource* resource,
        D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after,
        std::uint32_t subresource) noexcept override {
        if (resource == nullptr || before == after) {
            return;
        }
        struct Payload {
            ID3D12Resource* res;
            D3D12_RESOURCE_STATES before;
            D3D12_RESOURCE_STATES after;
            std::uint32_t sub;
        };
        append_pod(Op::Transition, Payload{resource, before, after, subresource});
        ++barrier_count_;
    }

    void uav_barrier(ID3D12Resource* resource) noexcept override {
        append_pod(Op::UavBarrier, resource);
        ++barrier_count_;
    }

    void aliasing_barrier(ID3D12Resource* before, ID3D12Resource* after) noexcept override {
        struct Payload {
            ID3D12Resource* b;
            ID3D12Resource* a;
        };
        append_pod(Op::AliasingBarrier, Payload{before, after});
        ++barrier_count_;
    }

    void flush_barriers() noexcept override {
        append_header_only(Op::FlushBarriers);
    }

    void copy_buffer_region(
        ID3D12Resource* dst,
        std::uint64_t dst_offset,
        ID3D12Resource* src,
        std::uint64_t src_offset,
        std::uint64_t num_bytes) noexcept override {
        struct Payload {
            ID3D12Resource* dst;
            std::uint64_t dst_off;
            ID3D12Resource* src;
            std::uint64_t src_off;
            std::uint64_t bytes;
        };
        append_pod(Op::CopyBuffer, Payload{dst, dst_offset, src, src_offset, num_bytes});
        ++command_count_;
    }

    void copy_texture_region(
        const D3D12_TEXTURE_COPY_LOCATION& dst,
        std::uint32_t dst_x,
        std::uint32_t dst_y,
        std::uint32_t dst_z,
        const D3D12_TEXTURE_COPY_LOCATION& src,
        const D3D12_BOX* src_box) noexcept override {
        struct Payload {
            D3D12_TEXTURE_COPY_LOCATION dst;
            std::uint32_t x, y, z;
            D3D12_TEXTURE_COPY_LOCATION src;
            bool has_box;
            D3D12_BOX box;
        };
        Payload p{dst, dst_x, dst_y, dst_z, src, src_box != nullptr, src_box ? *src_box : D3D12_BOX{}};
        append_pod(Op::CopyTexture, p);
        ++command_count_;
    }

    void clear_render_target(
        D3D12_CPU_DESCRIPTOR_HANDLE rtv,
        const float rgba[4]) noexcept override {
        struct Payload {
            D3D12_CPU_DESCRIPTOR_HANDLE rtv;
            float rgba[4];
        };
        Payload p{rtv, {rgba[0], rgba[1], rgba[2], rgba[3]}};
        append_pod(Op::ClearRtv, p);
        ++command_count_;
    }

    void clear_depth_stencil(
        D3D12_CPU_DESCRIPTOR_HANDLE dsv,
        D3D12_CLEAR_FLAGS flags,
        float depth,
        std::uint8_t stencil) noexcept override {
        struct Payload {
            D3D12_CPU_DESCRIPTOR_HANDLE dsv;
            D3D12_CLEAR_FLAGS flags;
            float depth;
            std::uint8_t stencil;
        };
        append_pod(Op::ClearDsv, Payload{dsv, flags, depth, stencil});
        ++command_count_;
    }

    void set_descriptor_heaps(std::span<ID3D12DescriptorHeap* const> heaps) noexcept override {
        struct Payload {
            std::uint32_t count;
            ID3D12DescriptorHeap* heaps[2];
        };
        Payload p{};
        p.count = static_cast<std::uint32_t>((std::min<std::size_t>)(heaps.size(), 2u));
        for (std::uint32_t i = 0; i < p.count; ++i) {
            p.heaps[i] = heaps[i];
        }
        append_pod(Op::SetHeaps, p);
        ++command_count_;
    }

    void set_compute_pipeline(
        ID3D12RootSignature* root_sig,
        ID3D12PipelineState* pso) noexcept override {
        struct Payload {
            ID3D12RootSignature* rs;
            ID3D12PipelineState* pso;
        };
        append_pod(Op::SetComputePipeline, Payload{root_sig, pso});
        ++command_count_;
    }

    void set_graphics_pipeline(
        ID3D12RootSignature* root_sig,
        ID3D12PipelineState* pso,
        D3D12_PRIMITIVE_TOPOLOGY topology) noexcept override {
        struct Payload {
            ID3D12RootSignature* rs;
            ID3D12PipelineState* pso;
            D3D12_PRIMITIVE_TOPOLOGY topo;
        };
        append_pod(Op::SetGraphicsPipeline, Payload{root_sig, pso, topology});
        ++command_count_;
    }

    void set_compute_root_descriptor_table(
        std::uint32_t root_index,
        D3D12_GPU_DESCRIPTOR_HANDLE base_handle) noexcept override {
        struct Payload {
            std::uint32_t idx;
            D3D12_GPU_DESCRIPTOR_HANDLE h;
        };
        append_pod(Op::SetComputeTable, Payload{root_index, base_handle});
        ++command_count_;
    }

    void set_graphics_root_descriptor_table(
        std::uint32_t root_index,
        D3D12_GPU_DESCRIPTOR_HANDLE base_handle) noexcept override {
        struct Payload {
            std::uint32_t idx;
            D3D12_GPU_DESCRIPTOR_HANDLE h;
        };
        append_pod(Op::SetGraphicsTable, Payload{root_index, base_handle});
        ++command_count_;
    }

    void set_compute_root_32bit_constants(
        std::uint32_t root_index,
        std::uint32_t num_32bit_values,
        const void* src_data,
        std::uint32_t dest_offset) noexcept override {
        append_constants(Op::SetComputeConstants, root_index, num_32bit_values, src_data, dest_offset);
        ++command_count_;
    }

    void set_graphics_root_32bit_constants(
        std::uint32_t root_index,
        std::uint32_t num_32bit_values,
        const void* src_data,
        std::uint32_t dest_offset) noexcept override {
        append_constants(Op::SetGraphicsConstants, root_index, num_32bit_values, src_data, dest_offset);
        ++command_count_;
    }

    void set_compute_root_cbv(
        std::uint32_t root_index,
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va) noexcept override {
        struct Payload {
            std::uint32_t idx;
            D3D12_GPU_VIRTUAL_ADDRESS va;
        };
        append_pod(Op::SetComputeCbv, Payload{root_index, gpu_va});
        ++command_count_;
    }

    void set_graphics_root_cbv(
        std::uint32_t root_index,
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va) noexcept override {
        struct Payload {
            std::uint32_t idx;
            D3D12_GPU_VIRTUAL_ADDRESS va;
        };
        append_pod(Op::SetGraphicsCbv, Payload{root_index, gpu_va});
        ++command_count_;
    }

    void set_render_targets(
        std::span<const D3D12_CPU_DESCRIPTOR_HANDLE> rtvs,
        const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) noexcept override {
        struct Payload {
            std::uint32_t count;
            D3D12_CPU_DESCRIPTOR_HANDLE rtvs[8];
            bool has_dsv;
            D3D12_CPU_DESCRIPTOR_HANDLE dsv;
        };
        Payload p{};
        p.count = static_cast<std::uint32_t>((std::min<std::size_t>)(rtvs.size(), 8u));
        for (std::uint32_t i = 0; i < p.count; ++i) {
            p.rtvs[i] = rtvs[i];
        }
        p.has_dsv = (dsv != nullptr);
        if (dsv != nullptr) {
            p.dsv = *dsv;
        }
        append_pod(Op::SetRenderTargets, p);
        ++command_count_;
    }

    void set_blend_factor(const float rgba[4]) noexcept override {
        if (rgba == nullptr) {
            return;
        }
        struct Payload {
            float rgba[4];
        };
        Payload p{{rgba[0], rgba[1], rgba[2], rgba[3]}};
        append_pod(Op::SetBlendFactor, p);
        ++command_count_;
    }

    void set_stencil_ref(std::uint32_t stencil_ref) noexcept override {
        append_pod(Op::SetStencilRef, stencil_ref);
        ++command_count_;
    }

    void set_viewport_and_scissor(
        const D3D12_VIEWPORT& viewport,
        const D3D12_RECT& scissor) noexcept override {
        struct Payload {
            D3D12_VIEWPORT vp;
            D3D12_RECT sc;
        };
        append_pod(Op::SetViewportScissor, Payload{viewport, scissor});
        ++command_count_;
    }

    void set_vertex_buffers(
        std::uint32_t start_slot,
        std::span<const D3D12_VERTEX_BUFFER_VIEW> views) noexcept override {
        struct Payload {
            std::uint32_t start_slot;
            std::uint32_t count;
            D3D12_VERTEX_BUFFER_VIEW views[8];
        };
        Payload p{};
        p.start_slot = start_slot;
        p.count = static_cast<std::uint32_t>((std::min<std::size_t>)(views.size(), 8u));
        for (std::uint32_t i = 0; i < p.count; ++i) {
            p.views[i] = views[i];
        }
        append_pod(Op::SetVertexBuffers, p);
        ++command_count_;
    }

    void set_index_buffer(const D3D12_INDEX_BUFFER_VIEW* view) noexcept override {
        struct Payload {
            bool has_view;
            D3D12_INDEX_BUFFER_VIEW view;
        };
        Payload p{view != nullptr, view != nullptr ? *view : D3D12_INDEX_BUFFER_VIEW{}};
        append_pod(Op::SetIndexBuffer, p);
        ++command_count_;
    }

    void dispatch(
        std::uint32_t x,
        std::uint32_t y,
        std::uint32_t z) noexcept override {
        struct Payload {
            std::uint32_t x, y, z;
        };
        append_pod(Op::Dispatch, Payload{x, y, z});
        ++command_count_;
    }

    void draw_instanced(
        std::uint32_t vertex_count,
        std::uint32_t instance_count,
        std::uint32_t start_vertex,
        std::uint32_t start_instance) noexcept override {
        struct Payload {
            std::uint32_t vc, ic, sv, si;
        };
        append_pod(Op::DrawInstanced, Payload{vertex_count, instance_count, start_vertex, start_instance});
        ++command_count_;
    }

    void draw_indexed_instanced(
        std::uint32_t index_count,
        std::uint32_t instance_count,
        std::uint32_t start_index,
        std::int32_t base_vertex,
        std::uint32_t start_instance) noexcept override {
        struct Payload {
            std::uint32_t ic, inst, si, sinst;
            std::int32_t bv;
        };
        append_pod(
            Op::DrawIndexedInstanced,
            Payload{index_count, instance_count, start_index, start_instance, base_vertex});
        ++command_count_;
    }

    void execute_indirect(
        ID3D12CommandSignature* cmd_sig,
        std::uint32_t max_cmd_count,
        ID3D12Resource* arg_buffer,
        std::uint64_t arg_offset,
        ID3D12Resource* count_buffer,
        std::uint64_t count_offset) noexcept override {
        struct Payload {
            ID3D12CommandSignature* sig;
            std::uint32_t max_count;
            ID3D12Resource* arg_buf;
            std::uint64_t arg_off;
            ID3D12Resource* cnt_buf;
            std::uint64_t cnt_off;
        };
        append_pod(
            Op::ExecuteIndirect,
            Payload{cmd_sig, max_cmd_count, arg_buffer, arg_offset, count_buffer, count_offset});
        ++command_count_;
    }

    void begin_event_marker(std::string_view label) noexcept override {
        struct Payload {
            std::uint32_t len;
            char text[64];
        };
        Payload p{};
        p.len = static_cast<std::uint32_t>((std::min<std::size_t>)(label.size(), sizeof(p.text) - 1u));
        if (p.len > 0) {
            std::memcpy(p.text, label.data(), p.len);
        }
        p.text[p.len] = '\0';
        append_pod(Op::BeginMarker, p);
    }

    void end_event_marker() noexcept override {
        append_header_only(Op::EndMarker);
    }

    void set_compute_root_srv(
        std::uint32_t root_index,
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va) noexcept override {
        struct Payload { std::uint32_t idx; D3D12_GPU_VIRTUAL_ADDRESS va; };
        append_pod(Op::SetComputeSrv, Payload{root_index, gpu_va});
        ++command_count_;
    }

    void set_graphics_root_srv(
        std::uint32_t root_index,
        D3D12_GPU_VIRTUAL_ADDRESS gpu_va) noexcept override {
        struct Payload { std::uint32_t idx; D3D12_GPU_VIRTUAL_ADDRESS va; };
        append_pod(Op::SetGraphicsSrv, Payload{root_index, gpu_va});
        ++command_count_;
    }

    void dispatch_mesh(
        std::uint32_t group_count_x,
        std::uint32_t group_count_y,
        std::uint32_t group_count_z) noexcept override {
        struct Payload { std::uint32_t x, y, z; };
        append_pod(Op::DispatchMesh, Payload{group_count_x, group_count_y, group_count_z});
        ++command_count_;
    }

    void set_shading_rate(
        D3D12_SHADING_RATE base_rate,
        const D3D12_SHADING_RATE_COMBINER* combiners) noexcept override {
        struct Payload {
            D3D12_SHADING_RATE base;
            bool has_comb;
            D3D12_SHADING_RATE_COMBINER comb[2];
        };
        Payload p{base_rate, combiners != nullptr, {D3D12_SHADING_RATE_COMBINER_PASSTHROUGH, D3D12_SHADING_RATE_COMBINER_PASSTHROUGH}};
        if (combiners != nullptr) {
            p.comb[0] = combiners[0];
            p.comb[1] = combiners[1];
        }
        append_pod(Op::SetShadingRate, p);
        ++command_count_;
    }

    void set_shading_rate_image(ID3D12Resource* vrs_image) noexcept override {
        append_pod(Op::SetShadingRateImage, vrs_image);
        ++command_count_;
    }

    void enhanced_global_barrier(const D3D12_GLOBAL_BARRIER& barrier) noexcept override {
        append_pod(Op::EnhancedGlobalBarrier, barrier);
        ++barrier_count_;
    }

    void enhanced_buffer_barrier(const D3D12_BUFFER_BARRIER& barrier) noexcept override {
        append_pod(Op::EnhancedBufferBarrier, barrier);
        ++barrier_count_;
    }

    void enhanced_texture_barrier(const D3D12_TEXTURE_BARRIER& barrier) noexcept override {
        append_pod(Op::EnhancedTextureBarrier, barrier);
        ++barrier_count_;
    }

    [[nodiscard]] std::uint64_t recorded_command_count() const noexcept override { return command_count_; }
    [[nodiscard]] std::uint64_t recorded_barrier_count() const noexcept override { return barrier_count_; }
    [[nodiscard]] std::uint64_t coalesced_barrier_count() const noexcept override {
        return coalesced_barrier_count_;
    }

    [[nodiscard]] core::Status close() noexcept override {
        if (closed_) {
            return {};
        }
        closed_ = true;
        if (oom_) {
            (void)sink_.close();
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "LinearCommandIrRecorder arena exhausted during recording"));
        }

        struct PendingTransition {
            ID3D12Resource* res;
            D3D12_RESOURCE_STATES before;
            D3D12_RESOURCE_STATES after;
            std::uint32_t sub;
        };
        std::vector<PendingTransition> coalesced_batch{};
        auto flush_coalesced = [&]() noexcept {
            for (const auto& t : coalesced_batch) {
                if (t.before != t.after) {
                    sink_.transition_resource(t.res, t.before, t.after, t.sub);
                }
            }
            if (!coalesced_batch.empty()) {
                sink_.flush_barriers();
                coalesced_batch.clear();
            }
        };

        // Lower linear IR packet stream into DirectD3d12CommandRecorder.
        // When enable_coalescing_ == true, conservatively fold adjacent transitions on the
        // identical (resource, subresource) with zero intervening commands or UAV/Aliasing barriers.
        std::size_t cursor = 0;
        while (cursor + sizeof(PacketHeader) <= ir_stream_.size()) {
            PacketHeader hdr{};
            std::memcpy(&hdr, ir_stream_.data() + cursor, sizeof(hdr));
            cursor += sizeof(hdr);
            if (cursor + hdr.payload_bytes > ir_stream_.size()) {
                break;
            }
            const std::byte* payload = ir_stream_.data() + cursor;
            cursor += hdr.payload_bytes;

            if (enable_coalescing_) {
                if (hdr.op == Op::Transition && hdr.payload_bytes >= sizeof(PendingTransition)) {
                    PendingTransition next{};
                    std::memcpy(&next, payload, sizeof(next));

                    // Never fold across mismatched ALL_SUBRESOURCES vs per-subresource scopes.
                    bool scope_conflict = false;
                    for (const auto& existing : coalesced_batch) {
                        if (existing.res == next.res && existing.sub != next.sub &&
                            (existing.sub == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
                             next.sub == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)) {
                            scope_conflict = true;
                            break;
                        }
                    }
                    if (scope_conflict) {
                        flush_coalesced();
                    }

                    bool merged = false;
                    for (auto it = coalesced_batch.begin(); it != coalesced_batch.end(); ++it) {
                        if (it->res == next.res && it->sub == next.sub) {
                            if (it->after == next.before) {
                                // Adjacent chain A -> B -> C folds into A -> C.
                                // Never drop a UAV -> B -> UAV round-trip without preserving the
                                // UAV synchronization barrier!
                                if (it->before == next.after) {
                                    const bool is_uav_roundtrip =
                                        (it->before == D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                                    coalesced_batch.erase(it);
                                    if (is_uav_roundtrip) {
                                        flush_coalesced();
                                        sink_.uav_barrier(next.res);
                                        sink_.flush_barriers();
                                        coalesced_barrier_count_ += 1;
                                    } else {
                                        coalesced_barrier_count_ += 2;
                                    }
                                } else {
                                    it->after = next.after;
                                    coalesced_barrier_count_ += 1;
                                }
                                merged = true;
                                break;
                            }
                            if (it->before == next.before && it->after == next.after) {
                                coalesced_barrier_count_ += 1;
                                merged = true;
                                break;
                            }
                        }
                    }
                    if (!merged) {
                        try {
                            coalesced_batch.push_back(next);
                        } catch (...) {
                            flush_coalesced();
                            sink_.transition_resource(next.res, next.before, next.after, next.sub);
                        }
                    }
                    continue;
                }
                if (hdr.op == Op::FlushBarriers) {
                    // Defer flush across adjacent Transition packets; flush before any real command.
                    continue;
                }
                flush_coalesced();
            }

            replay_packet(hdr.op, payload, hdr.payload_bytes);
        }

        if (enable_coalescing_) {
            flush_coalesced();
        }

        return sink_.close();
    }

private:
    void append_header_only(Op op) noexcept {
        if (oom_) {
            return;
        }
        try {
            const PacketHeader hdr{op, 0u};
            const std::size_t off = ir_stream_.size();
            ir_stream_.resize(off + sizeof(hdr));
            std::memcpy(ir_stream_.data() + off, &hdr, sizeof(hdr));
        } catch (...) {
            oom_ = true;
        }
    }

    template <typename T>
    void append_pod(Op op, const T& val) noexcept {
        if (oom_) {
            return;
        }
        try {
            const PacketHeader hdr{op, static_cast<std::uint32_t>(sizeof(T))};
            const std::size_t off = ir_stream_.size();
            ir_stream_.resize(off + sizeof(hdr) + sizeof(T));
            std::memcpy(ir_stream_.data() + off, &hdr, sizeof(hdr));
            std::memcpy(ir_stream_.data() + off + sizeof(hdr), &val, sizeof(T));
        } catch (...) {
            oom_ = true;
        }
    }

    void append_constants(
        Op op,
        std::uint32_t root_index,
        std::uint32_t num_32bit_values,
        const void* src_data,
        std::uint32_t dest_offset) noexcept {
        if (oom_ || src_data == nullptr || num_32bit_values == 0) {
            return;
        }
        struct ConstHdr {
            std::uint32_t root_index;
            std::uint32_t num_values;
            std::uint32_t dest_offset;
        };
        constexpr std::uint32_t kMaxValues =
            ((std::numeric_limits<std::uint32_t>::max)() - static_cast<std::uint32_t>(sizeof(ConstHdr))) / 4u;
        if (num_32bit_values > kMaxValues) {
            oom_ = true;
            return;
        }
        const std::uint32_t data_bytes = num_32bit_values * 4u;
        const std::uint32_t total_payload = static_cast<std::uint32_t>(sizeof(ConstHdr)) + data_bytes;
        try {
            const PacketHeader hdr{op, total_payload};
            const ConstHdr ch{root_index, num_32bit_values, dest_offset};
            const std::size_t off = ir_stream_.size();
            ir_stream_.resize(off + sizeof(hdr) + total_payload);
            std::memcpy(ir_stream_.data() + off, &hdr, sizeof(hdr));
            std::memcpy(ir_stream_.data() + off + sizeof(hdr), &ch, sizeof(ch));
            std::memcpy(ir_stream_.data() + off + sizeof(hdr) + sizeof(ch), src_data, data_bytes);
        } catch (...) {
            oom_ = true;
        }
    }

    void replay_packet(Op op, const std::byte* data, std::uint32_t size) noexcept {
        switch (op) {
            case Op::Transition: {
                struct Payload { ID3D12Resource* res; D3D12_RESOURCE_STATES before; D3D12_RESOURCE_STATES after; std::uint32_t sub; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.transition_resource(p.res, p.before, p.after, p.sub);
                break;
            }
            case Op::UavBarrier: {
                ID3D12Resource* res = nullptr;
                std::memcpy(&res, data, sizeof(res));
                sink_.uav_barrier(res);
                break;
            }
            case Op::AliasingBarrier: {
                struct Payload { ID3D12Resource* b; ID3D12Resource* a; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.aliasing_barrier(p.b, p.a);
                break;
            }
            case Op::FlushBarriers:
                sink_.flush_barriers();
                break;
            case Op::CopyBuffer: {
                struct Payload { ID3D12Resource* dst; std::uint64_t dst_off; ID3D12Resource* src; std::uint64_t src_off; std::uint64_t bytes; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.copy_buffer_region(p.dst, p.dst_off, p.src, p.src_off, p.bytes);
                break;
            }
            case Op::CopyTexture: {
                struct Payload { D3D12_TEXTURE_COPY_LOCATION dst; std::uint32_t x, y, z; D3D12_TEXTURE_COPY_LOCATION src; bool has_box; D3D12_BOX box; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.copy_texture_region(p.dst, p.x, p.y, p.z, p.src, p.has_box ? &p.box : nullptr);
                break;
            }
            case Op::ClearRtv: {
                struct Payload { D3D12_CPU_DESCRIPTOR_HANDLE rtv; float rgba[4]; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.clear_render_target(p.rtv, p.rgba);
                break;
            }
            case Op::ClearDsv: {
                struct Payload { D3D12_CPU_DESCRIPTOR_HANDLE dsv; D3D12_CLEAR_FLAGS flags; float depth; std::uint8_t stencil; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.clear_depth_stencil(p.dsv, p.flags, p.depth, p.stencil);
                break;
            }
            case Op::SetHeaps: {
                struct Payload { std::uint32_t count; ID3D12DescriptorHeap* heaps[2]; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_descriptor_heaps(std::span<ID3D12DescriptorHeap* const>{p.heaps, p.count});
                break;
            }
            case Op::SetComputePipeline: {
                struct Payload { ID3D12RootSignature* rs; ID3D12PipelineState* pso; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_compute_pipeline(p.rs, p.pso);
                break;
            }
            case Op::SetGraphicsPipeline: {
                struct Payload { ID3D12RootSignature* rs; ID3D12PipelineState* pso; D3D12_PRIMITIVE_TOPOLOGY topo; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_graphics_pipeline(p.rs, p.pso, p.topo);
                break;
            }
            case Op::SetComputeTable: {
                struct Payload { std::uint32_t idx; D3D12_GPU_DESCRIPTOR_HANDLE h; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_compute_root_descriptor_table(p.idx, p.h);
                break;
            }
            case Op::SetGraphicsTable: {
                struct Payload { std::uint32_t idx; D3D12_GPU_DESCRIPTOR_HANDLE h; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_graphics_root_descriptor_table(p.idx, p.h);
                break;
            }
            case Op::SetComputeConstants:
            case Op::SetGraphicsConstants: {
                struct ConstHdr { std::uint32_t root_index; std::uint32_t num_values; std::uint32_t dest_offset; };
                if (size >= sizeof(ConstHdr)) {
                    ConstHdr ch{};
                    std::memcpy(&ch, data, sizeof(ch));
                    const std::size_t required =
                        sizeof(ConstHdr) + static_cast<std::size_t>(ch.num_values) * 4u;
                    if (static_cast<std::size_t>(size) >= required) {
                        const void* vals = data + sizeof(ConstHdr);
                        if (op == Op::SetComputeConstants) {
                            sink_.set_compute_root_32bit_constants(ch.root_index, ch.num_values, vals, ch.dest_offset);
                        } else {
                            sink_.set_graphics_root_32bit_constants(ch.root_index, ch.num_values, vals, ch.dest_offset);
                        }
                    }
                }
                break;
            }
            case Op::SetComputeCbv: {
                struct Payload { std::uint32_t idx; D3D12_GPU_VIRTUAL_ADDRESS va; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_compute_root_cbv(p.idx, p.va);
                break;
            }
            case Op::SetGraphicsCbv: {
                struct Payload { std::uint32_t idx; D3D12_GPU_VIRTUAL_ADDRESS va; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_graphics_root_cbv(p.idx, p.va);
                break;
            }
            case Op::SetRenderTargets: {
                struct Payload { std::uint32_t count; D3D12_CPU_DESCRIPTOR_HANDLE rtvs[8]; bool has_dsv; D3D12_CPU_DESCRIPTOR_HANDLE dsv; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_render_targets(
                    std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{p.rtvs, p.count},
                    p.has_dsv ? &p.dsv : nullptr);
                break;
            }
            case Op::SetBlendFactor: {
                struct Payload { float rgba[4]; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_blend_factor(p.rgba);
                break;
            }
            case Op::SetStencilRef: {
                std::uint32_t ref = 0;
                std::memcpy(&ref, data, sizeof(ref));
                sink_.set_stencil_ref(ref);
                break;
            }
            case Op::SetViewportScissor: {
                struct Payload { D3D12_VIEWPORT vp; D3D12_RECT sc; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_viewport_and_scissor(p.vp, p.sc);
                break;
            }
            case Op::SetVertexBuffers: {
                struct Payload { std::uint32_t start_slot; std::uint32_t count; D3D12_VERTEX_BUFFER_VIEW views[8]; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_vertex_buffers(p.start_slot, std::span<const D3D12_VERTEX_BUFFER_VIEW>{p.views, p.count});
                break;
            }
            case Op::SetIndexBuffer: {
                struct Payload { bool has_view; D3D12_INDEX_BUFFER_VIEW view; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_index_buffer(p.has_view ? &p.view : nullptr);
                break;
            }
            case Op::Dispatch: {
                struct Payload { std::uint32_t x, y, z; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.dispatch(p.x, p.y, p.z);
                break;
            }
            case Op::DrawInstanced: {
                struct Payload { std::uint32_t vc, ic, sv, si; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.draw_instanced(p.vc, p.ic, p.sv, p.si);
                break;
            }
            case Op::DrawIndexedInstanced: {
                struct Payload { std::uint32_t ic, inst, si, sinst; std::int32_t bv; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.draw_indexed_instanced(p.ic, p.inst, p.si, p.bv, p.sinst);
                break;
            }
            case Op::ExecuteIndirect: {
                struct Payload {
                    ID3D12CommandSignature* sig;
                    std::uint32_t max_count;
                    ID3D12Resource* arg_buf;
                    std::uint64_t arg_off;
                    ID3D12Resource* cnt_buf;
                    std::uint64_t cnt_off;
                };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.execute_indirect(
                    p.sig, p.max_count, p.arg_buf, p.arg_off, p.cnt_buf, p.cnt_off);
                break;
            }
            case Op::BeginMarker: {
                struct Payload { std::uint32_t len; char text[64]; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.begin_event_marker(std::string_view{p.text, p.len});
                break;
            }
            case Op::EndMarker:
                sink_.end_event_marker();
                break;
            case Op::SetComputeSrv: {
                struct Payload { std::uint32_t idx; D3D12_GPU_VIRTUAL_ADDRESS va; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_compute_root_srv(p.idx, p.va);
                break;
            }
            case Op::SetGraphicsSrv: {
                struct Payload { std::uint32_t idx; D3D12_GPU_VIRTUAL_ADDRESS va; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_graphics_root_srv(p.idx, p.va);
                break;
            }
            case Op::DispatchMesh: {
                struct Payload { std::uint32_t x, y, z; };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.dispatch_mesh(p.x, p.y, p.z);
                break;
            }
            case Op::SetShadingRate: {
                struct Payload {
                    D3D12_SHADING_RATE base;
                    bool has_comb;
                    D3D12_SHADING_RATE_COMBINER comb[2];
                };
                Payload p{};
                std::memcpy(&p, data, sizeof(p));
                sink_.set_shading_rate(p.base, p.has_comb ? p.comb : nullptr);
                break;
            }
            case Op::SetShadingRateImage: {
                ID3D12Resource* img = nullptr;
                std::memcpy(&img, data, sizeof(img));
                sink_.set_shading_rate_image(img);
                break;
            }
            case Op::EnhancedGlobalBarrier: {
                D3D12_GLOBAL_BARRIER b{};
                std::memcpy(&b, data, sizeof(b));
                sink_.enhanced_global_barrier(b);
                break;
            }
            case Op::EnhancedBufferBarrier: {
                D3D12_BUFFER_BARRIER b{};
                std::memcpy(&b, data, sizeof(b));
                sink_.enhanced_buffer_barrier(b);
                break;
            }
            case Op::EnhancedTextureBarrier: {
                D3D12_TEXTURE_BARRIER b{};
                std::memcpy(&b, data, sizeof(b));
                sink_.enhanced_texture_barrier(b);
                break;
            }
        }
    }

    DirectD3d12CommandRecorder sink_{};
    GpuQueueType queue_type_{GpuQueueType::Direct};
    bool enable_coalescing_{false};
    std::vector<std::byte> ir_stream_{};
    std::uint64_t command_count_{0};
    std::uint64_t barrier_count_{0};
    std::uint64_t coalesced_barrier_count_{0};
    bool oom_{false};
    bool closed_{false};
};

}  // namespace

struct CommandContextLease::Entry {
    GpuQueueType queue_type{GpuQueueType::Direct};
    ComPtr<ID3D12CommandAllocator> allocator{};
    ComPtr<ID3D12GraphicsCommandList> cmd_list{};
    DirectD3d12CommandRecorder direct_recorder{};
    LinearCommandIrRecorder ir_recorder{};
    std::uint32_t last_owner_tid{0};
    bool active_ir{false};
    bool is_closed{false};
    bool is_open_and_clean{false};
};

CommandContextLease::CommandContextLease(CommandContextPool* pool, Entry* entry) noexcept
    : pool_(pool), entry_(entry) {}

CommandContextLease::~CommandContextLease() noexcept {
    if (pool_ != nullptr && entry_ != nullptr) {
        pool_->return_unsubmitted(entry_);
        pool_ = nullptr;
        entry_ = nullptr;
    }
}

CommandContextLease::CommandContextLease(CommandContextLease&& other) noexcept
    : pool_(std::exchange(other.pool_, nullptr)),
      entry_(std::exchange(other.entry_, nullptr)) {}

CommandContextLease& CommandContextLease::operator=(CommandContextLease&& other) noexcept {
    if (this != &other) {
        if (pool_ != nullptr && entry_ != nullptr) {
            pool_->return_unsubmitted(entry_);
        }
        pool_ = std::exchange(other.pool_, nullptr);
        entry_ = std::exchange(other.entry_, nullptr);
    }
    return *this;
}

bool CommandContextLease::valid() const noexcept {
    return pool_ != nullptr && entry_ != nullptr;
}

GpuQueueType CommandContextLease::queue_type() const noexcept {
    return entry_ ? entry_->queue_type : GpuQueueType::Direct;
}

ICommandRecorder& CommandContextLease::recorder() noexcept {
    return entry_->active_ir
               ? static_cast<ICommandRecorder&>(entry_->ir_recorder)
               : static_cast<ICommandRecorder&>(entry_->direct_recorder);
}

const ICommandRecorder& CommandContextLease::recorder() const noexcept {
    return entry_->active_ir
               ? static_cast<const ICommandRecorder&>(entry_->ir_recorder)
               : static_cast<const ICommandRecorder&>(entry_->direct_recorder);
}

ID3D12GraphicsCommandList* CommandContextLease::native_command_list() const noexcept {
    return entry_ ? entry_->cmd_list.Get() : nullptr;
}

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct CommandContextPool::Impl {
    struct InFlightEntry {
        CommandContextLease::Entry* entry{nullptr};
        std::vector<memory::FenceDependency> deps{};
    };

    struct PerQueuePool {
        mutable memory::ContentionMutex mutex{};  // Level 0.68
        std::vector<std::unique_ptr<CommandContextLease::Entry>> owned{};
        std::vector<CommandContextLease::Entry*> ready{};
        std::deque<InFlightEntry> in_flight{};
        std::uint64_t total_created{0};
        std::uint64_t total_reused{0};
        std::uint64_t total_resets{0};
    };

    Impl(
        D3d12DeviceContext& dev,
        memory::ITimelineProvider& tl,
        bool default_ir,
        bool default_coalesce) noexcept
        : device(dev),
          timelines(tl),
          default_enable_ir(default_ir),
          default_enable_coalescing(default_coalesce) {}

    void reset_entry_clean_unlocked(CommandContextLease::Entry* entry, PerQueuePool& qp) noexcept {
        if (entry == nullptr || entry->is_open_and_clean || !entry->allocator || !entry->cmd_list) {
            return;
        }
        // Resetting both allocator and command list strictly after fence completion immediately
        // releases D3D12's internal COM references to recorded resources (including swapchain
        // back buffers before ResizeBuffers() or SwapchainPresenter::shutdown()).
        if (SUCCEEDED(entry->allocator->Reset()) &&
            SUCCEEDED(entry->cmd_list->Reset(entry->allocator.Get(), nullptr))) {
            entry->is_open_and_clean = true;
            entry->is_closed = false;
            ++qp.total_resets;
        }
    }

    void reclaim_queue_unlocked(PerQueuePool& qp) noexcept {
        auto it = qp.in_flight.begin();
        while (it != qp.in_flight.end()) {
            if (all_deps_completed(timelines, it->deps)) {
                CommandContextLease::Entry* entry = it->entry;
                reset_entry_clean_unlocked(entry, qp);
                try {
                    qp.ready.push_back(entry);
                } catch (...) {
                    break;
                }
                it = qp.in_flight.erase(it);
            } else {
                ++it;
            }
        }
    }

    D3d12DeviceContext& device;
    memory::ITimelineProvider& timelines;
    bool default_enable_ir{false};
    bool default_enable_coalescing{false};
    std::array<PerQueuePool, static_cast<std::size_t>(GpuQueueType::Count)> pools{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void CommandContextPool::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

CommandContextPool::CommandContextPool(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

CommandContextPool::~CommandContextPool() noexcept {
    shutdown();
}

core::Result<std::unique_ptr<CommandContextPool>> CommandContextPool::create(
    D3d12DeviceContext& device,
    memory::ITimelineProvider& timelines,
    bool default_enable_command_ir,
    bool default_enable_ir_barrier_coalescing) noexcept {
    if (device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "CommandContextPool requires valid D3d12DeviceContext"));
    }
    try {
        std::unique_ptr<Impl, ImplDeleter> impl(
            new Impl(device, timelines, default_enable_command_ir, default_enable_ir_barrier_coalescing));
        return std::unique_ptr<CommandContextPool>(new CommandContextPool(std::move(impl)));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate CommandContextPool"));
    }
}

core::Status CommandContextPool::prewarm_contexts(
    GpuQueueType queue_type,
    std::uint32_t count) noexcept {
    if (!impl_ || queue_type >= GpuQueueType::Count || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid queue_type or shut-down CommandContextPool"));
    }
    if (count == 0) {
        return {};
    }

    auto& qp = impl_->pools[static_cast<std::size_t>(queue_type)];
    std::uint32_t existing = 0;
    {
        std::lock_guard lock(qp.mutex);
        existing = static_cast<std::uint32_t>(qp.owned.size());
    }
    if (existing >= count) {
        return {};
    }

    const std::uint32_t to_create = count - existing;
    const D3D12_COMMAND_LIST_TYPE d3d_type = to_d3d12_type(queue_type);

    // Create allocators & command lists strictly outside qp.mutex!
    std::vector<std::unique_ptr<CommandContextLease::Entry>> batch;
    try {
        batch.reserve(to_create);
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory reserving prewarm batch"));
    }

    for (std::uint32_t i = 0; i < to_create; ++i) {
        ComPtr<ID3D12CommandAllocator> alloc;
        HRESULT hr = impl_->device.native_device()->CreateCommandAllocator(d3d_type, IID_PPV_ARGS(&alloc));
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "ID3D12Device::CreateCommandAllocator failed in prewarm_contexts",
                static_cast<std::uint32_t>(hr)));
        }
        ComPtr<ID3D12GraphicsCommandList> cmd;
        hr = impl_->device.native_device()->CreateCommandList(
            0, d3d_type, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd));
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "ID3D12Device::CreateCommandList failed in prewarm_contexts",
                static_cast<std::uint32_t>(hr)));
        }
        try {
            auto created = std::make_unique<CommandContextLease::Entry>();
            created->queue_type = queue_type;
            created->allocator = std::move(alloc);
            created->cmd_list = std::move(cmd);
            created->is_open_and_clean = true;
            created->is_closed = false;
            batch.push_back(std::move(created));
        } catch (...) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "out of memory creating prewarm CommandContextLease::Entry"));
        }
    }

    std::lock_guard lock(qp.mutex);
    for (auto& created : batch) {
        CommandContextLease::Entry* raw = created.get();
        try {
            qp.owned.push_back(std::move(created));
            qp.ready.push_back(raw);
            ++qp.total_created;
        } catch (...) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "out of memory registering prewarmed contexts"));
        }
    }
    return {};
}

core::Result<CommandContextLease> CommandContextPool::acquire_context(
    GpuQueueType queue_type,
    std::optional<bool> override_command_ir,
    std::optional<bool> override_ir_barrier_coalescing) noexcept {
    if (!impl_ || queue_type >= GpuQueueType::Count || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid queue_type or shut-down CommandContextPool"));
    }

    const bool use_ir = override_command_ir.value_or(impl_->default_enable_ir);
    const bool use_coalesce =
        override_ir_barrier_coalescing.value_or(impl_->default_enable_coalescing);
    const std::uint32_t tid = static_cast<std::uint32_t>(GetCurrentThreadId());
    auto& qp = impl_->pools[static_cast<std::size_t>(queue_type)];

    CommandContextLease::Entry* entry = nullptr;
    bool was_reused = false;
    {
        std::lock_guard lock(qp.mutex);  // Level 0.68
        impl_->reclaim_queue_unlocked(qp);
        if (!qp.ready.empty()) {
            // Prefer thread-affine ready context (last_owner_tid == tid) to minimize cross-core
            // cache-line bouncing on parallel multi-thread recording (ADR-034).
            std::size_t pick_idx = qp.ready.size() - 1u;
            for (std::size_t i = qp.ready.size(); i > 0; --i) {
                if (qp.ready[i - 1u]->last_owner_tid == tid) {
                    pick_idx = i - 1u;
                    break;
                }
            }
            entry = qp.ready[pick_idx];
            if (pick_idx + 1u < qp.ready.size()) {
                qp.ready[pick_idx] = qp.ready.back();
            }
            qp.ready.pop_back();
            was_reused = true;
            ++qp.total_reused;
        }
    }

    if (was_reused && entry != nullptr) {
        if (entry->is_open_and_clean) {
            // Already cleanly reset after fence completion in reclaim_queue_unlocked().
            entry->is_open_and_clean = false;
        } else {
            // Strictly after fence completion: safe to Reset allocator and command list!
            HRESULT hr = entry->allocator->Reset();
            if (FAILED(hr)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PlatformWin32,
                    "ID3D12CommandAllocator::Reset failed",
                    static_cast<std::uint32_t>(hr)));
            }
            hr = entry->cmd_list->Reset(entry->allocator.Get(), nullptr);
            if (FAILED(hr)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PlatformWin32,
                    "ID3D12GraphicsCommandList::Reset failed",
                    static_cast<std::uint32_t>(hr)));
            }
            {
                std::lock_guard lock(qp.mutex);
                ++qp.total_resets;
            }
        }
    } else {
        const D3D12_COMMAND_LIST_TYPE d3d_type = to_d3d12_type(queue_type);
        ComPtr<ID3D12CommandAllocator> alloc;
        HRESULT hr = impl_->device.native_device()->CreateCommandAllocator(d3d_type, IID_PPV_ARGS(&alloc));
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "ID3D12Device::CreateCommandAllocator failed",
                static_cast<std::uint32_t>(hr)));
        }

        ComPtr<ID3D12GraphicsCommandList> cmd;
        hr = impl_->device.native_device()->CreateCommandList(
            0, d3d_type, alloc.Get(), nullptr, IID_PPV_ARGS(&cmd));
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "ID3D12Device::CreateCommandList failed",
                static_cast<std::uint32_t>(hr)));
        }

        try {
            auto created = std::make_unique<CommandContextLease::Entry>();
            created->queue_type = queue_type;
            created->allocator = std::move(alloc);
            created->cmd_list = std::move(cmd);
            entry = created.get();
            std::lock_guard lock(qp.mutex);
            qp.owned.push_back(std::move(created));
            ++qp.total_created;
        } catch (...) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "failed to allocate CommandContextLease::Entry"));
        }
    }

    entry->last_owner_tid = tid;
    entry->active_ir = use_ir;
    entry->is_closed = false;
    if (use_ir) {
        entry->ir_recorder.reset_for_list(entry->cmd_list.Get(), queue_type, use_coalesce);
    } else {
        entry->direct_recorder.reset_for_list(entry->cmd_list.Get(), queue_type);
    }
    return CommandContextLease{this, entry};
}

core::Result<CommandSubmissionTicket> CommandContextPool::submit_and_recycle(
    CommandContextLease lease,
    GpuQueueContext& queue,
    std::span<const memory::FenceDependency> extra_deps) noexcept {
    return submit_batch_and_recycle(
        std::span<CommandContextLease>{&lease, 1}, queue, extra_deps);
}

core::Result<CommandSubmissionTicket> CommandContextPool::submit_batch_and_recycle(
    std::span<CommandContextLease> leases,
    GpuQueueContext& queue,
    std::span<const memory::FenceDependency> extra_deps) noexcept {
    if (!impl_ || leases.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "submit_batch_and_recycle requires at least one valid CommandContextLease"));
    }

    for (const auto& lease : leases) {
        if (!lease.valid()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "invalid CommandContextLease in batch"));
        }
        if (lease.queue_type() != queue.queue_type()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "CommandContextLease queue_type does not match target GpuQueueContext"));
        }
    }

    std::vector<ID3D12CommandList*> raw_lists;
    try {
        raw_lists.reserve(leases.size());
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory reserving command list batch array"));
    }

    for (auto& lease : leases) {
        const bool rec_closed = lease.entry_->is_closed ||
            (lease.entry_->active_ir ? lease.entry_->ir_recorder.is_closed()
                                     : lease.entry_->direct_recorder.is_closed());
        if (!rec_closed) {
            if (auto close_st = lease.recorder().close(); !close_st.has_value()) {
                return std::unexpected(close_st.error());
            }
        }
        lease.entry_->is_closed = true;
        raw_lists.push_back(lease.native_command_list());
    }

    // Single ExecuteCommandLists(N) + single fence Signal in deterministic array order!
    auto ticket_res = queue.submit_ticket(raw_lists);
    if (!ticket_res.has_value()) {
        return std::unexpected(ticket_res.error());
    }

    std::vector<memory::FenceDependency> deps;
    bool deps_built = false;
    try {
        deps.reserve(1 + extra_deps.size());
        deps.push_back(memory::FenceDependency{queue.domain_id(), ticket_res->epoch});
        deps.insert(deps.end(), extra_deps.begin(), extra_deps.end());
        deps_built = true;
    } catch (...) {
        // Fallback: wait synchronously on CPU. Only recycle with empty deps if there are
        // no extra_deps AND the synchronous wait actually succeeded; otherwise keep entries
        // parked safely in qp.owned until pool shutdown so we NEVER prematurely Reset() them.
        const auto wait_st = queue.wait_for_epoch_cpu(ticket_res->epoch);
        if (!wait_st.has_value() || !extra_deps.empty()) {
            for (auto& lease : leases) {
                lease.entry_ = nullptr;
                lease.pool_ = nullptr;
            }
            return *ticket_res;
        }
        deps.clear();
        deps_built = true;
    }

    if (deps_built) {
        for (auto& lease : leases) {
            recycle_after_submission(std::move(lease), deps);
        }
    }
    return *ticket_res;
}

void CommandContextPool::recycle_after_submission(
    CommandContextLease lease,
    std::span<const memory::FenceDependency> fence_deps) noexcept {
    if (!impl_ || !lease.valid()) {
        return;
    }
    auto* entry = std::exchange(lease.entry_, nullptr);
    lease.pool_ = nullptr;

    auto& qp = impl_->pools[static_cast<std::size_t>(entry->queue_type)];
    std::vector<memory::FenceDependency> deps_copy;
    if (!fence_deps.empty()) {
        try {
            deps_copy.assign(fence_deps.begin(), fence_deps.end());
        } catch (...) {
            // Never push an entry with empty deps when fence_deps was non-empty —
            // otherwise acquire_context() would prematurely Reset() an in-flight allocator.
            // Entry remains safely owned in qp.owned until pool shutdown.
            return;
        }
    }

    std::lock_guard lock(qp.mutex);
    try {
        qp.in_flight.push_back(Impl::InFlightEntry{entry, std::move(deps_copy)});
    } catch (...) {
        // Entry stays owned by qp.owned so COM lifetime remains safe until shutdown.
    }
}

void CommandContextPool::return_unsubmitted(CommandContextLease::Entry* entry) noexcept {
    if (!impl_ || entry == nullptr) {
        return;
    }
    // Never submitted to GPU -> close if open and immediately Reset() allocator + command list
    // so unsubmitted commands cannot retain internal D3D12 references to back buffers/resources.
    const bool closed = entry->active_ir ? entry->ir_recorder.is_closed() : entry->direct_recorder.is_closed();
    if (!closed && !entry->is_closed && entry->cmd_list) {
        (void)entry->cmd_list->Close();
        entry->is_closed = true;
    }
    auto& qp = impl_->pools[static_cast<std::size_t>(entry->queue_type)];
    std::lock_guard lock(qp.mutex);
    impl_->reset_entry_clean_unlocked(entry, qp);
    try {
        qp.ready.push_back(entry);
    } catch (...) {
    }
}

void CommandContextPool::reclaim_completed() noexcept {
    if (!impl_) {
        return;
    }
    for (auto& qp : impl_->pools) {
        std::lock_guard lock(qp.mutex);
        impl_->reclaim_queue_unlocked(qp);
        for (CommandContextLease::Entry* ready_entry : qp.ready) {
            impl_->reset_entry_clean_unlocked(ready_entry, qp);
        }
    }
}

CommandPoolMetrics CommandContextPool::metrics(GpuQueueType queue_type) const noexcept {
    CommandPoolMetrics m{};
    if (!impl_ || queue_type >= GpuQueueType::Count) {
        return m;
    }
    const auto& qp = impl_->pools[static_cast<std::size_t>(queue_type)];
    std::lock_guard lock(qp.mutex);
    m.total_allocators_created = qp.total_created;
    m.total_allocators_reused = qp.total_reused;
    m.total_allocator_resets = qp.total_resets;
    m.in_flight_contexts = static_cast<std::uint32_t>(qp.in_flight.size());
    m.ready_contexts = static_cast<std::uint32_t>(qp.ready.size());
    m.contention = qp.mutex.snapshot();
    return m;
}

void CommandContextPool::shutdown() noexcept {
    if (!impl_) {
        return;
    }
    for (auto& qp : impl_->pools) {
        std::lock_guard lock(qp.mutex);
        for (auto& owned_entry : qp.owned) {
            if (owned_entry && owned_entry->is_open_and_clean && owned_entry->cmd_list) {
                (void)owned_entry->cmd_list->Close();
                owned_entry->is_open_and_clean = false;
                owned_entry->is_closed = true;
            }
        }
        qp.in_flight.clear();
        qp.ready.clear();
        qp.owned.clear();
    }
}

}  // namespace pz::graphics
