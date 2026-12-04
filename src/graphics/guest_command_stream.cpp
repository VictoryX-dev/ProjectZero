// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/guest_command_stream.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d12.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <utility>

#include "pz/core/checked_math.hpp"
#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/scope.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/format_compatibility.hpp"

namespace pz::graphics {

// ---------------------------------------------------------------------------
// Layer 1: GuestCommandStreamBuilder
// ---------------------------------------------------------------------------

void GuestCommandStreamBuilder::append_packet(
    GuestCommandOpcode op,
    const void* payload,
    std::uint32_t payload_bytes) {
    const std::uint32_t padded = (payload_bytes + 3u) & ~3u;
    const GuestCommandHeader hdr{
        .opcode = static_cast<std::uint16_t>(op),
        .flags = 0u,
        .payload_bytes = padded,
    };
    const std::size_t off = bytes_.size();
    bytes_.resize(off + sizeof(hdr) + padded, std::byte{0});
    std::memcpy(bytes_.data() + off, &hdr, sizeof(hdr));
    if (payload != nullptr && payload_bytes > 0) {
        std::memcpy(bytes_.data() + off + sizeof(hdr), payload, payload_bytes);
    }
}

void GuestCommandStreamBuilder::append_nop() {
    append_packet(GuestCommandOpcode::Nop, nullptr, 0);
}

void GuestCommandStreamBuilder::append_set_graphics_pipeline(
    PipelineHandle pso,
    std::uint32_t topology) {
    const GuestCmdSetPipeline p{pso.value(), topology, 0u};
    append_packet(GuestCommandOpcode::SetGraphicsPipeline, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_set_compute_pipeline(PipelineHandle pso) {
    const GuestCmdSetPipeline p{pso.value(), 0u, 0u};
    append_packet(GuestCommandOpcode::SetComputePipeline, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_set_viewport_scissor(const GuestCmdSetViewportScissor& vp) {
    append_packet(GuestCommandOpcode::SetViewportScissor, &vp, sizeof(vp));
}

void GuestCommandStreamBuilder::append_set_root_constants(
    bool is_compute,
    std::uint32_t root_index,
    std::span<const std::uint32_t> values,
    std::uint32_t dest_offset) {
    const GuestCmdSetRootConstantsHeader hdr{
        .is_compute = is_compute ? 1u : 0u,
        .root_index = root_index,
        .dest_offset = dest_offset,
        .num_32bit_values = static_cast<std::uint32_t>(values.size()),
    };
    const std::uint32_t total =
        static_cast<std::uint32_t>(sizeof(hdr) + values.size() * sizeof(std::uint32_t));
    std::vector<std::byte> buf(total);
    std::memcpy(buf.data(), &hdr, sizeof(hdr));
    if (!values.empty()) {
        std::memcpy(buf.data() + sizeof(hdr), values.data(), values.size() * sizeof(std::uint32_t));
    }
    append_packet(GuestCommandOpcode::SetRootConstants, buf.data(), total);
}

void GuestCommandStreamBuilder::append_set_root_cbv(
    bool is_compute,
    std::uint32_t root_index,
    GpuResourceId resource_id,
    std::uint64_t byte_offset) {
    const GuestCmdSetRootCbv p{is_compute ? 1u : 0u, root_index, resource_id.value(), byte_offset};
    append_packet(GuestCommandOpcode::SetRootCbv, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_set_root_table(
    bool is_compute,
    std::uint32_t root_index,
    std::uint64_t gpu_descriptor_ptr) {
    const GuestCmdSetRootTable p{is_compute ? 1u : 0u, root_index, gpu_descriptor_ptr};
    append_packet(GuestCommandOpcode::SetRootDescriptorTable, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_set_vertex_buffer(
    std::uint32_t slot,
    GpuResourceId resource_id,
    std::uint64_t byte_offset,
    std::uint32_t size_bytes,
    std::uint32_t stride_bytes) {
    const GuestCmdSetVertexBuffer p{
        slot, stride_bytes, resource_id.value(), byte_offset, size_bytes, 0u};
    append_packet(GuestCommandOpcode::SetVertexBuffer, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_set_index_buffer(
    GpuResourceId resource_id,
    std::uint64_t byte_offset,
    std::uint32_t size_bytes,
    bool is_uint32) {
    const GuestCmdSetIndexBuffer p{
        resource_id.value(), byte_offset, size_bytes, is_uint32 ? 1u : 0u};
    append_packet(GuestCommandOpcode::SetIndexBuffer, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_draw_instanced(
    std::uint32_t vertex_count,
    std::uint32_t instance_count,
    std::uint32_t start_vertex,
    std::uint32_t start_instance) {
    const GuestCmdDrawInstanced p{vertex_count, instance_count, start_vertex, start_instance};
    append_packet(GuestCommandOpcode::DrawInstanced, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_draw_indexed_instanced(
    std::uint32_t index_count,
    std::uint32_t instance_count,
    std::uint32_t start_index,
    std::int32_t base_vertex,
    std::uint32_t start_instance) {
    const GuestCmdDrawIndexedInstanced p{
        index_count, instance_count, start_index, base_vertex, start_instance, 0u};
    append_packet(GuestCommandOpcode::DrawIndexedInstanced, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    const GuestCmdDispatch p{x, y, z, 0u};
    append_packet(GuestCommandOpcode::Dispatch, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_execute_indirect(const GuestCmdExecuteIndirect& cmd) {
    append_packet(GuestCommandOpcode::ExecuteIndirect, &cmd, sizeof(cmd));
}

void GuestCommandStreamBuilder::append_resource_transition(
    GpuResourceId resource_id,
    GpuResourceState before_state,
    GpuResourceState after_state,
    std::uint32_t subresource) {
    const GuestCmdResourceTransition p{
        resource_id.value(),
        static_cast<std::uint32_t>(before_state),
        static_cast<std::uint32_t>(after_state),
        subresource,
        0u};
    append_packet(GuestCommandOpcode::ResourceTransition, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_uav_barrier(GpuResourceId resource_id) {
    const GuestCmdUavBarrier p{resource_id.value()};
    append_packet(GuestCommandOpcode::UavBarrier, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_begin_marker(std::string_view label) {
    const std::uint32_t len = static_cast<std::uint32_t>(label.size());
    append_packet(GuestCommandOpcode::BeginMarker, label.data(), len);
}

void GuestCommandStreamBuilder::append_end_marker() {
    append_packet(GuestCommandOpcode::EndMarker, nullptr, 0);
}

void GuestCommandStreamBuilder::append_set_render_targets(
    std::span<const CpuDescriptorHandle> rtvs,
    std::optional<CpuDescriptorHandle> dsv) {
    GuestCmdSetRenderTargets p{};
    p.num_rtvs = static_cast<std::uint32_t>((std::min<std::size_t>)(rtvs.size(), 8u));
    for (std::uint32_t i = 0; i < p.num_rtvs; ++i) {
        p.rtv_cpu_handles[i] = rtvs[i].value();
    }
    p.has_dsv = dsv.has_value() ? 1u : 0u;
    p.dsv_cpu_handle = dsv.has_value() ? dsv->value() : 0ULL;
    append_packet(GuestCommandOpcode::SetRenderTargets, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_clear_render_target(
    CpuDescriptorHandle rtv,
    const float rgba[4]) {
    GuestCmdClearRenderTarget p{};
    p.rtv_cpu_handle = rtv.value();
    if (rgba != nullptr) {
        std::memcpy(p.rgba, rgba, sizeof(p.rgba));
    }
    append_packet(GuestCommandOpcode::ClearRenderTarget, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_clear_depth_stencil(
    CpuDescriptorHandle dsv,
    bool clear_depth,
    bool clear_stencil,
    float depth,
    std::uint8_t stencil) {
    GuestCmdClearDepthStencil p{};
    p.dsv_cpu_handle = dsv.value();
    p.clear_depth = clear_depth ? 1u : 0u;
    p.clear_stencil = clear_stencil ? 1u : 0u;
    p.depth = depth;
    p.stencil = stencil;
    append_packet(GuestCommandOpcode::ClearDepthStencil, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_set_blend_factor(const float rgba[4]) {
    GuestCmdSetBlendFactor p{};
    if (rgba != nullptr) {
        std::memcpy(p.rgba, rgba, sizeof(p.rgba));
    }
    append_packet(GuestCommandOpcode::SetBlendFactor, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_set_stencil_ref(std::uint32_t stencil_ref) {
    GuestCmdSetStencilRef p{stencil_ref, 0u};
    append_packet(GuestCommandOpcode::SetStencilRef, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_copy_buffer_region(
    GpuResourceId dst_id,
    std::uint64_t dst_offset,
    GpuResourceId src_id,
    std::uint64_t src_offset,
    std::uint64_t num_bytes) {
    const GuestCmdCopyBufferRegion p{
        dst_id.value(), dst_offset, src_id.value(), src_offset, num_bytes};
    append_packet(GuestCommandOpcode::CopyBufferRegion, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_copy_texture_region(const GuestCmdCopyTextureRegion& cmd) {
    append_packet(GuestCommandOpcode::CopyTextureRegion, &cmd, sizeof(cmd));
}

void GuestCommandStreamBuilder::append_aliasing_barrier(
    GpuResourceId before_id,
    GpuResourceId after_id) {
    const GuestCmdAliasingBarrier p{before_id.value(), after_id.value()};
    append_packet(GuestCommandOpcode::AliasingBarrier, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_dispatch_mesh(
    std::uint32_t x,
    std::uint32_t y,
    std::uint32_t z) {
    const GuestCmdDispatchMesh p{x, y, z, 0u};
    append_packet(GuestCommandOpcode::DispatchMesh, &p, sizeof(p));
}

void GuestCommandStreamBuilder::append_set_shading_rate(
    std::uint32_t base_rate,
    std::uint32_t primitive_combiner,
    std::uint32_t image_combiner,
    bool has_combiners) {
    const GuestCmdSetShadingRate p{
        base_rate, primitive_combiner, image_combiner, has_combiners ? 1u : 0u};
    append_packet(GuestCommandOpcode::SetShadingRate, &p, sizeof(p));
}

// ---------------------------------------------------------------------------
// Layer 2 & 3: GuestCommandValidator
// ---------------------------------------------------------------------------

core::Result<ValidatedCommandStream> GuestCommandValidator::validate_stream(
    std::span<const std::byte> packet_bytes,
    GpuQueueType target_queue,
    const PipelineCache& pipelines,
    const GpuMemoryManager& gpu_mem,
    const IndirectExecutionManager* indirect_mgr,
    const DescriptorSystem* descriptors) const noexcept {
    if (target_queue >= GpuQueueType::Count) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid target_queue for command stream"));
    }

    ValidatedCommandStream out{};
    out.target_queue = target_queue;

    RootSignatureHandle bound_gfx_rs{};
    RootSignatureHandle bound_cmp_rs{};

    std::size_t cursor = 0;
    try {
        while (cursor < packet_bytes.size()) {
            if (packet_bytes.size() - cursor < sizeof(GuestCommandHeader)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "truncated GuestCommandHeader at end of packet stream"));
            }
            GuestCommandHeader hdr{};
            std::memcpy(&hdr, packet_bytes.data() + cursor, sizeof(hdr));
            cursor += sizeof(hdr);

            if ((hdr.payload_bytes % 4u) != 0u) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::AlignmentViolation,
                    "guest command packet payload_bytes must be 4-byte aligned"));
            }
            if (hdr.payload_bytes > packet_bytes.size() - cursor) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfBounds,
                    "guest command packet payload_bytes exceeds stream bounds"));
            }

            const std::byte* const payload = packet_bytes.data() + cursor;
            cursor += hdr.payload_bytes;
            ++out.source_packet_count;

            const auto op = static_cast<GuestCommandOpcode>(hdr.opcode);
            switch (op) {
                case GuestCommandOpcode::Nop:
                    break;

                case GuestCommandOpcode::DispatchRaysUnsupportedInM6:
                    core::CompatibilityDiagnostics::instance().record(
                        core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
                        core::ErrorCategory::UnsupportedFeature,
                        "pz_graphics::GuestCommandValidator",
                        "DispatchRays is deferred to Milestone 10 (ADR-027)",
                        static_cast<std::uint64_t>(hdr.opcode));
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::UnsupportedFeature,
                        "DispatchRays is deferred to Milestone 10 (ADR-027)"));

                case GuestCommandOpcode::SetGraphicsPipeline: {
                    if (target_queue != GpuQueueType::Direct) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetGraphicsPipeline is valid only on Direct queue"));
                    }
                    if (hdr.payload_bytes < sizeof(GuestCmdSetPipeline)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetGraphicsPipeline payload too small"));
                    }
                    GuestCmdSetPipeline p{};
                    std::memcpy(&p, payload, sizeof(p));
                    const PipelineHandle ph{p.pipeline_handle};
                    ID3D12PipelineState* const pso = pipelines.native_pipeline(ph);
                    const RootSignatureHandle rsh = pipelines.root_signature_of(ph);
                    ID3D12RootSignature* const rs = pipelines.native_root_signature(rsh);
                    if (pso == nullptr || rs == nullptr) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetGraphicsPipeline references unknown PipelineHandle"));
                    }
                    bound_gfx_rs = rsh;
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.pso = pso;
                    vc.root_sig = rs;
                    vc.bound_root_sig_handle = rsh;
                    vc.u32_a = p.primitive_topology;
                    out.commands.push_back(std::move(vc));
                    out.referenced_pipelines.push_back(ph);
                    break;
                }

                case GuestCommandOpcode::SetComputePipeline: {
                    if (target_queue == GpuQueueType::Copy) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetComputePipeline is illegal on Copy queue"));
                    }
                    if (hdr.payload_bytes < sizeof(GuestCmdSetPipeline)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetComputePipeline payload too small"));
                    }
                    GuestCmdSetPipeline p{};
                    std::memcpy(&p, payload, sizeof(p));
                    const PipelineHandle ph{p.pipeline_handle};
                    ID3D12PipelineState* const pso = pipelines.native_pipeline(ph);
                    const RootSignatureHandle rsh = pipelines.root_signature_of(ph);
                    ID3D12RootSignature* const rs = pipelines.native_root_signature(rsh);
                    if (pso == nullptr || rs == nullptr) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetComputePipeline references unknown PipelineHandle"));
                    }
                    bound_cmp_rs = rsh;
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.pso = pso;
                    vc.root_sig = rs;
                    vc.bound_root_sig_handle = rsh;
                    out.commands.push_back(std::move(vc));
                    out.referenced_pipelines.push_back(ph);
                    break;
                }

                case GuestCommandOpcode::SetViewportScissor: {
                    if (target_queue != GpuQueueType::Direct) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetViewportScissor is valid only on Direct queue"));
                    }
                    if (hdr.payload_bytes < sizeof(GuestCmdSetViewportScissor)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetViewportScissor payload too small"));
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    std::memcpy(&vc.viewport, payload, sizeof(vc.viewport));
                    if (vc.viewport.width <= 0.0f || vc.viewport.height <= 0.0f) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "viewport dimensions must be positive"));
                    }
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::SetRootConstants: {
                    if (target_queue == GpuQueueType::Copy) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetRootConstants is illegal on Copy queue"));
                    }
                    if (hdr.payload_bytes < sizeof(GuestCmdSetRootConstantsHeader)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetRootConstants header too small"));
                    }
                    GuestCmdSetRootConstantsHeader ch{};
                    std::memcpy(&ch, payload, sizeof(ch));
                    const std::uint64_t need =
                        sizeof(ch) + static_cast<std::uint64_t>(ch.num_32bit_values) * 4ULL;
                    if (ch.num_32bit_values == 0 || need > hdr.payload_bytes) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::OutOfBounds,
                            "SetRootConstants data exceeds packet bounds"));
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.u32_a = ch.is_compute;
                    vc.u32_b = ch.root_index;
                    vc.u32_c = ch.dest_offset;
                    vc.constants.resize(ch.num_32bit_values);
                    std::memcpy(
                        vc.constants.data(),
                        payload + sizeof(ch),
                        static_cast<std::size_t>(ch.num_32bit_values) * 4u);
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::SetRootCbv: {
                    if (target_queue == GpuQueueType::Copy ||
                        hdr.payload_bytes < sizeof(GuestCmdSetRootCbv)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetRootCbv invalid queue or payload size"));
                    }
                    GuestCmdSetRootCbv p{};
                    std::memcpy(&p, payload, sizeof(p));
                    if ((p.byte_offset % 256ULL) != 0ULL) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::AlignmentViolation,
                            "SetRootCbv byte_offset must be 256-byte aligned"));
                    }
                    const GpuResourceId rid{p.resource_id};
                    const auto info = gpu_mem.query_resource(rid);
                    if (!info.has_value() || info->is_texture || p.byte_offset >= info->size_bytes) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::OutOfBounds,
                            "SetRootCbv resource invalid or offset out of bounds"));
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.u32_a = p.is_compute;
                    vc.u32_b = p.root_index;
                    vc.gpu_va = info->gpu_va + p.byte_offset;
                    out.commands.push_back(std::move(vc));
                    out.referenced_resources.push_back(rid);
                    break;
                }

                case GuestCommandOpcode::SetRootDescriptorTable: {
                    if (target_queue == GpuQueueType::Copy ||
                        hdr.payload_bytes < sizeof(GuestCmdSetRootTable)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetRootDescriptorTable invalid queue or payload size"));
                    }
                    GuestCmdSetRootTable p{};
                    std::memcpy(&p, payload, sizeof(p));
                    if (p.gpu_descriptor_ptr == 0) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetRootDescriptorTable requires non-zero GPU descriptor pointer"));
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.u32_a = p.is_compute;
                    vc.u32_b = p.root_index;
                    vc.u64_a = p.gpu_descriptor_ptr;
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::SetVertexBuffer: {
                    if (target_queue != GpuQueueType::Direct ||
                        hdr.payload_bytes < sizeof(GuestCmdSetVertexBuffer)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetVertexBuffer invalid queue or payload size"));
                    }
                    GuestCmdSetVertexBuffer p{};
                    std::memcpy(&p, payload, sizeof(p));
                    if (p.slot >= 16u || p.stride_bytes == 0u || p.size_bytes == 0u) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetVertexBuffer invalid slot, stride, or size"));
                    }
                    const GpuResourceId rid{p.resource_id};
                    const auto info = gpu_mem.query_resource(rid);
                    if (!info.has_value() || info->is_texture) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetVertexBuffer resource must be a valid GPU buffer"));
                    }
                    if (const auto vr =
                            core::validate_subrange(info->size_bytes, p.byte_offset, p.size_bytes);
                        !vr.has_value()) {
                        return std::unexpected(vr.error());
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.gpu_va = info->gpu_va + p.byte_offset;
                    vc.u32_a = p.slot;
                    vc.u32_b = p.size_bytes;
                    vc.u32_c = p.stride_bytes;
                    out.commands.push_back(std::move(vc));
                    out.referenced_resources.push_back(rid);
                    break;
                }

                case GuestCommandOpcode::SetIndexBuffer: {
                    if (target_queue != GpuQueueType::Direct ||
                        hdr.payload_bytes < sizeof(GuestCmdSetIndexBuffer)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetIndexBuffer invalid queue or payload size"));
                    }
                    GuestCmdSetIndexBuffer p{};
                    std::memcpy(&p, payload, sizeof(p));
                    const std::uint64_t elem_align = (p.is_uint32 != 0u) ? 4ULL : 2ULL;
                    if (p.size_bytes == 0u || (p.byte_offset % elem_align) != 0ULL ||
                        (p.size_bytes % elem_align) != 0ULL) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::AlignmentViolation,
                            "SetIndexBuffer offset/size alignment violation"));
                    }
                    const GpuResourceId rid{p.resource_id};
                    const auto info = gpu_mem.query_resource(rid);
                    if (!info.has_value() || info->is_texture) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetIndexBuffer resource must be a valid GPU buffer"));
                    }
                    if (const auto vr =
                            core::validate_subrange(info->size_bytes, p.byte_offset, p.size_bytes);
                        !vr.has_value()) {
                        return std::unexpected(vr.error());
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.gpu_va = info->gpu_va + p.byte_offset;
                    vc.u32_a = p.size_bytes;
                    vc.u32_b = p.is_uint32;
                    out.commands.push_back(std::move(vc));
                    out.referenced_resources.push_back(rid);
                    break;
                }

                case GuestCommandOpcode::DrawInstanced: {
                    if (target_queue != GpuQueueType::Direct ||
                        hdr.payload_bytes < sizeof(GuestCmdDrawInstanced)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "DrawInstanced invalid queue or payload size"));
                    }
                    GuestCmdDrawInstanced p{};
                    std::memcpy(&p, payload, sizeof(p));
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.u32_a = p.vertex_count;
                    vc.u32_b = p.instance_count;
                    vc.u32_c = p.start_vertex;
                    vc.u32_d = p.start_instance;
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::DrawIndexedInstanced: {
                    if (target_queue != GpuQueueType::Direct ||
                        hdr.payload_bytes < sizeof(GuestCmdDrawIndexedInstanced)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "DrawIndexedInstanced invalid queue or payload size"));
                    }
                    GuestCmdDrawIndexedInstanced p{};
                    std::memcpy(&p, payload, sizeof(p));
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.u32_a = p.index_count;
                    vc.u32_b = p.instance_count;
                    vc.u32_c = p.start_index;
                    vc.u32_d = p.start_instance;
                    vc.i32_a = p.base_vertex;
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::Dispatch: {
                    if (target_queue == GpuQueueType::Copy ||
                        hdr.payload_bytes < sizeof(GuestCmdDispatch)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "Dispatch invalid queue or payload size"));
                    }
                    GuestCmdDispatch p{};
                    std::memcpy(&p, payload, sizeof(p));
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.u32_a = p.group_x;
                    vc.u32_b = p.group_y;
                    vc.u32_c = p.group_z;
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::ExecuteIndirect: {
                    if (indirect_mgr == nullptr) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidState,
                            "ExecuteIndirect packet requires an IndirectExecutionManager"));
                    }
                    if (hdr.payload_bytes < sizeof(GuestCmdExecuteIndirect)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "ExecuteIndirect payload too small"));
                    }
                    GuestCmdExecuteIndirect p{};
                    std::memcpy(&p, payload, sizeof(p));

                    IndirectExecutionDesc desc{};
                    desc.signature = IndirectSignatureHandle{p.indirect_signature_handle};
                    desc.bound_root_signature =
                        indirect_mgr->is_dispatch_signature(desc.signature)
                            ? bound_cmp_rs
                            : bound_gfx_rs;
                    desc.max_command_count = p.max_command_count;
                    desc.argument_buffer = GpuResourceId{p.argument_buffer_id};
                    desc.argument_buffer_offset = p.argument_buffer_offset;
                    desc.count_buffer = GpuResourceId{p.count_buffer_id};
                    desc.count_buffer_offset = p.count_buffer_offset;
                    desc.queue = target_queue;

                    if (const auto iv = indirect_mgr->validate_execution(desc); !iv.has_value()) {
                        return std::unexpected(iv.error());
                    }

                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.indirect_exec = desc;
                    out.commands.push_back(std::move(vc));
                    out.referenced_resources.push_back(desc.argument_buffer);
                    if (desc.count_buffer.is_valid()) {
                        out.referenced_resources.push_back(desc.count_buffer);
                    }
                    break;
                }

                case GuestCommandOpcode::ResourceTransition: {
                    if (hdr.payload_bytes < sizeof(GuestCmdResourceTransition)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "ResourceTransition payload too small"));
                    }
                    GuestCmdResourceTransition p{};
                    std::memcpy(&p, payload, sizeof(p));
                    auto check_queue_legal = [&](std::uint32_t state_bits) noexcept -> bool {
                        if (target_queue == GpuQueueType::Copy) {
                            constexpr std::uint32_t kCopyLegal =
                                static_cast<std::uint32_t>(GpuResourceState::CopyDest) |
                                static_cast<std::uint32_t>(GpuResourceState::CopySource);
                            return (state_bits & ~kCopyLegal) == 0u;
                        }
                        if (target_queue == GpuQueueType::Compute) {
                            constexpr std::uint32_t kComputeIllegal =
                                static_cast<std::uint32_t>(GpuResourceState::RenderTarget) |
                                static_cast<std::uint32_t>(GpuResourceState::DepthWrite) |
                                static_cast<std::uint32_t>(GpuResourceState::DepthRead) |
                                static_cast<std::uint32_t>(GpuResourceState::PixelShaderResource);
                            return (state_bits & kComputeIllegal) == 0u;
                        }
                        return true;
                    };
                    if (!check_queue_legal(p.before_state) || !check_queue_legal(p.after_state)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "ResourceTransition state is illegal for target_queue"));
                    }
                    const GpuResourceId rid{p.resource_id};
                    ID3D12Resource* const res = gpu_mem.native_resource(rid);
                    if (res == nullptr) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "ResourceTransition references unknown GpuResourceId"));
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.resource = res;
                    vc.u32_a = p.before_state;
                    vc.u32_b = p.after_state;
                    vc.u32_c = p.subresource;
                    out.commands.push_back(std::move(vc));
                    out.referenced_resources.push_back(rid);
                    break;
                }

                case GuestCommandOpcode::UavBarrier: {
                    if (hdr.payload_bytes < sizeof(GuestCmdUavBarrier)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument, "UavBarrier payload too small"));
                    }
                    GuestCmdUavBarrier p{};
                    std::memcpy(&p, payload, sizeof(p));
                    const GpuResourceId rid{p.resource_id};
                    ID3D12Resource* const res = gpu_mem.native_resource(rid);
                    if (res == nullptr) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "UavBarrier references unknown GpuResourceId"));
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.resource = res;
                    out.commands.push_back(std::move(vc));
                    out.referenced_resources.push_back(rid);
                    break;
                }

                case GuestCommandOpcode::BeginMarker: {
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    if (hdr.payload_bytes > 0) {
                        const char* c = reinterpret_cast<const char*>(payload);
                        std::size_t n = 0;
                        while (n < hdr.payload_bytes && c[n] != '\0') {
                            ++n;
                        }
                        vc.marker.assign(c, n);
                    }
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::EndMarker: {
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::SetRenderTargets: {
                    if (target_queue != GpuQueueType::Direct) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetRenderTargets requires Direct queue"));
                    }
                    if (descriptors == nullptr) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "DescriptorSystem required to validate SetRenderTargets"));
                    }
                    if (hdr.payload_bytes < sizeof(GuestCmdSetRenderTargets)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetRenderTargets payload too small"));
                    }
                    GuestCmdSetRenderTargets p{};
                    std::memcpy(&p, payload, sizeof(p));
                    if (p.num_rtvs > 8u) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::OutOfBounds,
                            "SetRenderTargets num_rtvs exceeds 8"));
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.u32_a = p.num_rtvs;
                    vc.u32_b = p.has_dsv != 0u ? 1u : 0u;
                    for (std::uint32_t i = 0; i < p.num_rtvs; ++i) {
                        const CpuDescriptorHandle h{p.rtv_cpu_handles[i]};
                        if (unpack_cpu_descriptor_heap_type(h) !=
                            static_cast<std::uint8_t>(DescriptorHeapKind::Rtv)) {
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::InvalidArgument,
                                "SetRenderTargets RTV handle is not from Rtv descriptor heap"));
                        }
                        auto resolved = descriptors->resolve_cpu_handle(h);
                        if (!resolved.has_value()) {
                            return std::unexpected(resolved.error());
                        }
                        vc.cpu_desc_ptrs[i] = static_cast<std::uint64_t>(resolved->ptr);
                    }
                    if (p.has_dsv != 0u) {
                        const CpuDescriptorHandle dh{p.dsv_cpu_handle};
                        if (unpack_cpu_descriptor_heap_type(dh) !=
                            static_cast<std::uint8_t>(DescriptorHeapKind::Dsv)) {
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::InvalidArgument,
                                "SetRenderTargets DSV handle is not from Dsv descriptor heap"));
                        }
                        auto resolved = descriptors->resolve_cpu_handle(dh);
                        if (!resolved.has_value()) {
                            return std::unexpected(resolved.error());
                        }
                        vc.dsv_desc_ptr = static_cast<std::uint64_t>(resolved->ptr);
                    }
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::ClearRenderTarget: {
                    if (target_queue != GpuQueueType::Direct) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "ClearRenderTarget requires Direct queue"));
                    }
                    if (descriptors == nullptr) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "DescriptorSystem required to validate ClearRenderTarget"));
                    }
                    if (hdr.payload_bytes < sizeof(GuestCmdClearRenderTarget)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "ClearRenderTarget payload too small"));
                    }
                    GuestCmdClearRenderTarget p{};
                    std::memcpy(&p, payload, sizeof(p));
                    const CpuDescriptorHandle h{p.rtv_cpu_handle};
                    if (unpack_cpu_descriptor_heap_type(h) !=
                        static_cast<std::uint8_t>(DescriptorHeapKind::Rtv)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "ClearRenderTarget handle is not from Rtv descriptor heap"));
                    }
                    auto resolved = descriptors->resolve_cpu_handle(h);
                    if (!resolved.has_value()) {
                        return std::unexpected(resolved.error());
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.cpu_desc_ptrs[0] = static_cast<std::uint64_t>(resolved->ptr);
                    vc.f32_vec = {p.rgba[0], p.rgba[1], p.rgba[2], p.rgba[3]};
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::ClearDepthStencil: {
                    if (target_queue != GpuQueueType::Direct) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "ClearDepthStencil requires Direct queue"));
                    }
                    if (descriptors == nullptr) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "DescriptorSystem required to validate ClearDepthStencil"));
                    }
                    if (hdr.payload_bytes < sizeof(GuestCmdClearDepthStencil)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "ClearDepthStencil payload too small"));
                    }
                    GuestCmdClearDepthStencil p{};
                    std::memcpy(&p, payload, sizeof(p));
                    if (p.clear_depth == 0u && p.clear_stencil == 0u) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "ClearDepthStencil must clear depth, stencil, or both"));
                    }
                    const CpuDescriptorHandle dh{p.dsv_cpu_handle};
                    if (unpack_cpu_descriptor_heap_type(dh) !=
                        static_cast<std::uint8_t>(DescriptorHeapKind::Dsv)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "ClearDepthStencil handle is not from Dsv descriptor heap"));
                    }
                    auto resolved = descriptors->resolve_cpu_handle(dh);
                    if (!resolved.has_value()) {
                        return std::unexpected(resolved.error());
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.dsv_desc_ptr = static_cast<std::uint64_t>(resolved->ptr);
                    vc.u32_a = (p.clear_depth != 0u ? static_cast<std::uint32_t>(D3D12_CLEAR_FLAG_DEPTH) : 0u) |
                               (p.clear_stencil != 0u ? static_cast<std::uint32_t>(D3D12_CLEAR_FLAG_STENCIL) : 0u);
                    vc.u32_b = static_cast<std::uint32_t>(p.stencil);
                    vc.f32_vec[0] = p.depth;
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::SetBlendFactor: {
                    if (target_queue != GpuQueueType::Direct) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetBlendFactor requires Direct queue"));
                    }
                    if (hdr.payload_bytes < sizeof(GuestCmdSetBlendFactor)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetBlendFactor payload too small"));
                    }
                    GuestCmdSetBlendFactor p{};
                    std::memcpy(&p, payload, sizeof(p));
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.f32_vec = {p.rgba[0], p.rgba[1], p.rgba[2], p.rgba[3]};
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::SetStencilRef: {
                    if (target_queue != GpuQueueType::Direct) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetStencilRef requires Direct queue"));
                    }
                    if (hdr.payload_bytes < sizeof(GuestCmdSetStencilRef)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetStencilRef payload too small"));
                    }
                    GuestCmdSetStencilRef p{};
                    std::memcpy(&p, payload, sizeof(p));
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.u32_a = p.stencil_ref;
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::CopyBufferRegion: {
                    if (hdr.payload_bytes < sizeof(GuestCmdCopyBufferRegion)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "CopyBufferRegion payload too small"));
                    }
                    GuestCmdCopyBufferRegion p{};
                    std::memcpy(&p, payload, sizeof(p));
                    if (p.num_bytes == 0u) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "CopyBufferRegion num_bytes must be > 0"));
                    }
                    const GpuResourceId dst_id{p.dst_resource_id};
                    const GpuResourceId src_id{p.src_resource_id};
                    auto dst_info = gpu_mem.query_resource(dst_id);
                    auto src_info = gpu_mem.query_resource(src_id);
                    if (!dst_info.has_value() || !src_info.has_value() ||
                        dst_info->resource == nullptr || src_info->resource == nullptr ||
                        dst_info->is_texture || src_info->is_texture) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "CopyBufferRegion requires valid buffer GpuResourceIds"));
                    }
                    auto dst_end = core::checked_add(p.dst_offset, p.num_bytes);
                    auto src_end = core::checked_add(p.src_offset, p.num_bytes);
                    if (!dst_end.has_value() || !src_end.has_value() ||
                        *dst_end > dst_info->size_bytes || *src_end > src_info->size_bytes) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::OutOfBounds,
                            "CopyBufferRegion offset + num_bytes exceeds buffer size"));
                    }
                    // Reject overlapping copy within the same resource (undefined in D3D12)
                    if (dst_info->resource == src_info->resource &&
                        p.dst_offset < *src_end && p.src_offset < *dst_end) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "CopyBufferRegion overlapping self-copy range is invalid"));
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.resource = dst_info->resource;
                    vc.resource_b = src_info->resource;
                    vc.u64_a = p.dst_offset;
                    vc.u64_b = p.src_offset;
                    vc.u64_c = p.num_bytes;
                    out.commands.push_back(std::move(vc));
                    out.referenced_resources.push_back(dst_id);
                    out.referenced_resources.push_back(src_id);
                    break;
                }

                case GuestCommandOpcode::CopyTextureRegion: {
                    if (hdr.payload_bytes < sizeof(GuestCmdCopyTextureRegion)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "CopyTextureRegion payload too small"));
                    }
                    GuestCmdCopyTextureRegion p{};
                    std::memcpy(&p, payload, sizeof(p));
                    const GpuResourceId dst_id{p.dst_resource_id};
                    const GpuResourceId src_id{p.src_resource_id};
                    auto dst_info = gpu_mem.query_resource(dst_id);
                    auto src_info = gpu_mem.query_resource(src_id);
                    if (!dst_info.has_value() || !src_info.has_value() ||
                        dst_info->resource == nullptr || src_info->resource == nullptr ||
                        !dst_info->is_texture) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "CopyTextureRegion requires valid destination texture and source resource"));
                    }
                    if (p.src_is_placed_footprint != 0u) {
                        if (src_info->is_texture || p.src_footprint_width == 0u ||
                            p.src_footprint_height == 0u || p.src_footprint_row_pitch == 0u ||
                            (p.src_footprint_row_pitch % 256u) != 0u) {
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::AlignmentViolation,
                                "CopyTextureRegion placed footprint requires buffer source and 256B-aligned row pitch"));
                        }
                        const auto fmt_info = query_format_compatibility_by_dxgi(p.src_footprint_format);
                        if (!fmt_info.supported || fmt_info.bytes_per_block_or_pixel == 0u) {
                            core::CompatibilityDiagnostics::instance().record(
                                core::DiagnosticCategory::UnsupportedResourceFormatOrLayout,
                                core::ErrorCategory::UnsupportedFeature,
                                "pz_graphics::GuestCommandValidator",
                                "CopyTextureRegion placed footprint specifies unsupported DXGI format",
                                static_cast<std::uint64_t>(p.src_footprint_format));
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::UnsupportedFeature,
                                "CopyTextureRegion placed footprint specifies unsupported DXGI format"));
                        }
                        if (fmt_info.is_block_compressed &&
                            ((p.src_footprint_width >= 4u && (p.src_footprint_width % 4u) != 0u) ||
                             (p.src_footprint_height >= 4u && (p.src_footprint_height % 4u) != 0u))) {
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::InvalidArgument,
                                "CopyTextureRegion BC placed footprint dimensions >= 4 must be multiples of 4"));
                        }
                        const std::uint64_t blocks_x =
                            (static_cast<std::uint64_t>(p.src_footprint_width) + fmt_info.block_width - 1ULL) /
                            fmt_info.block_width;
                        const std::uint64_t blocks_y =
                            (static_cast<std::uint64_t>(p.src_footprint_height) + fmt_info.block_height - 1ULL) /
                            fmt_info.block_height;
                        const std::uint64_t depth = static_cast<std::uint64_t>((std::max)(1u, p.src_footprint_depth));
                        const auto row_bytes_r = core::checked_mul(
                            blocks_x, static_cast<std::uint64_t>(fmt_info.bytes_per_block_or_pixel));
                        if (!row_bytes_r.has_value() ||
                            static_cast<std::uint64_t>(p.src_footprint_row_pitch) < *row_bytes_r) {
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::InvalidArgument,
                                "CopyTextureRegion placed footprint row_pitch smaller than row bytes"));
                        }
                        const auto total_rows_r = core::checked_mul(blocks_y, depth);
                        if (!total_rows_r.has_value() || *total_rows_r == 0ULL) {
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::OutOfBounds,
                                "CopyTextureRegion placed footprint row count overflow"));
                        }
                        const auto lead_bytes_r = core::checked_mul(
                            static_cast<std::uint64_t>(p.src_footprint_row_pitch),
                            *total_rows_r - 1ULL);
                        if (!lead_bytes_r.has_value()) {
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::OutOfBounds,
                                "CopyTextureRegion placed footprint byte size overflow"));
                        }
                        const auto req_bytes_r = core::checked_add(*lead_bytes_r, *row_bytes_r);
                        if (!req_bytes_r.has_value()) {
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::OutOfBounds,
                                "CopyTextureRegion placed footprint byte size overflow"));
                        }
                        const auto end_off_r = core::checked_add(p.src_footprint_offset, *req_bytes_r);
                        if (!end_off_r.has_value() || *end_off_r > src_info->size_bytes) {
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::OutOfBounds,
                                "CopyTextureRegion placed footprint exceeds source buffer size"));
                        }
                    } else if (!src_info->is_texture) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "CopyTextureRegion subresource copy requires texture source"));
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.resource = dst_info->resource;
                    vc.resource_b = src_info->resource;
                    vc.copy_tex = p;
                    out.commands.push_back(std::move(vc));
                    out.referenced_resources.push_back(dst_id);
                    out.referenced_resources.push_back(src_id);
                    break;
                }

                case GuestCommandOpcode::AliasingBarrier: {
                    if (hdr.payload_bytes < sizeof(GuestCmdAliasingBarrier)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "AliasingBarrier payload too small"));
                    }
                    GuestCmdAliasingBarrier p{};
                    std::memcpy(&p, payload, sizeof(p));
                    ID3D12Resource* before_res = nullptr;
                    ID3D12Resource* after_res = nullptr;
                    if (p.before_resource_id != 0ULL) {
                        const GpuResourceId bid{p.before_resource_id};
                        before_res = gpu_mem.native_resource(bid);
                        if (before_res == nullptr) {
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::InvalidArgument,
                                "AliasingBarrier references unknown before_resource_id"));
                        }
                        out.referenced_resources.push_back(bid);
                    }
                    if (p.after_resource_id != 0ULL) {
                        const GpuResourceId aid{p.after_resource_id};
                        after_res = gpu_mem.native_resource(aid);
                        if (after_res == nullptr) {
                            return std::unexpected(core::Error::make(
                                core::ErrorCategory::InvalidArgument,
                                "AliasingBarrier references unknown after_resource_id"));
                        }
                        out.referenced_resources.push_back(aid);
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.resource = before_res;
                    vc.resource_b = after_res;
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::DispatchMesh: {
                    if (target_queue != GpuQueueType::Direct ||
                        hdr.payload_bytes < sizeof(GuestCmdDispatchMesh)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "DispatchMesh requires Direct queue and valid payload"));
                    }
                    GuestCmdDispatchMesh p{};
                    std::memcpy(&p, payload, sizeof(p));
                    if (p.group_x == 0u || p.group_y == 0u || p.group_z == 0u ||
                        p.group_x > 65535u || p.group_y > 65535u || p.group_z > 65535u ||
                        (static_cast<std::uint64_t>(p.group_x) * p.group_y * p.group_z) > 4'194'304ULL) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::OutOfBounds,
                            "DispatchMesh group dimensions exceed D3D12 bounds"));
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.u32_a = p.group_x;
                    vc.u32_b = p.group_y;
                    vc.u32_c = p.group_z;
                    out.commands.push_back(std::move(vc));
                    break;
                }

                case GuestCommandOpcode::SetShadingRate: {
                    if (target_queue != GpuQueueType::Direct ||
                        hdr.payload_bytes < sizeof(GuestCmdSetShadingRate)) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetShadingRate requires Direct queue and valid payload"));
                    }
                    GuestCmdSetShadingRate p{};
                    std::memcpy(&p, payload, sizeof(p));
                    const bool valid_rate =
                        p.base_rate == 0x0u || p.base_rate == 0x1u || p.base_rate == 0x4u ||
                        p.base_rate == 0x5u || p.base_rate == 0x6u || p.base_rate == 0x9u ||
                        p.base_rate == 0xAu;
                    if (!valid_rate || p.primitive_combiner > 4u || p.image_combiner > 4u) {
                        return std::unexpected(core::Error::make(
                            core::ErrorCategory::InvalidArgument,
                            "SetShadingRate invalid shading rate or combiner enum"));
                    }
                    ValidatedCommand vc{};
                    vc.opcode = op;
                    vc.u32_a = p.base_rate;
                    vc.u32_b = p.primitive_combiner;
                    vc.u32_c = p.image_combiner;
                    vc.u32_d = p.has_combiners;
                    out.commands.push_back(std::move(vc));
                    break;
                }

                default:
                    core::CompatibilityDiagnostics::instance().record(
                        core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
                        core::ErrorCategory::UnsupportedFeature,
                        "pz_graphics::GuestCommandValidator",
                        "unknown or unsupported GuestCommandOpcode in guest command stream",
                        static_cast<std::uint64_t>(hdr.opcode));
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::UnsupportedFeature,
                        "unknown or unsupported GuestCommandOpcode in synthetic guest command stream"));
            }
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate ValidatedCommandStream"));
    }

    return out;
}

core::Status GuestCommandValidator::execute_validated_stream(
    const ValidatedCommandStream& stream,
    ICommandRecorder& recorder,
    SubresourceStateTracker* state_tracker,
    const IndirectExecutionManager* indirect_mgr) const noexcept {
    return lower_validated_stream_slice(
        stream, 0u, stream.commands.size(), recorder, state_tracker, indirect_mgr);
}

core::Status GuestCommandValidator::lower_validated_stream_slice(
    const ValidatedCommandStream& stream,
    std::size_t begin_index,
    std::size_t end_index,
    ICommandRecorder& recorder,
    SubresourceStateTracker* state_tracker,
    const IndirectExecutionManager* indirect_mgr) const noexcept {
    if (recorder.queue_type() != stream.target_queue) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "ValidatedCommandStream queue_type does not match ICommandRecorder queue_type"));
    }
    if (begin_index > end_index || end_index > stream.commands.size()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "lower_validated_stream_slice range out of bounds"));
    }

    for (std::size_t idx = begin_index; idx < end_index; ++idx) {
        const ValidatedCommand& cmd = stream.commands[idx];
        switch (cmd.opcode) {
            case GuestCommandOpcode::Nop:
                break;

            case GuestCommandOpcode::SetGraphicsPipeline:
                recorder.set_graphics_pipeline(
                    cmd.root_sig,
                    cmd.pso,
                    static_cast<D3D12_PRIMITIVE_TOPOLOGY>(cmd.u32_a));
                break;

            case GuestCommandOpcode::SetComputePipeline:
                recorder.set_compute_pipeline(cmd.root_sig, cmd.pso);
                break;

            case GuestCommandOpcode::SetViewportScissor: {
                const D3D12_VIEWPORT vp{
                    cmd.viewport.top_left_x,
                    cmd.viewport.top_left_y,
                    cmd.viewport.width,
                    cmd.viewport.height,
                    cmd.viewport.min_depth,
                    cmd.viewport.max_depth,
                };
                const D3D12_RECT sc{
                    cmd.viewport.scissor_left,
                    cmd.viewport.scissor_top,
                    cmd.viewport.scissor_right,
                    cmd.viewport.scissor_bottom,
                };
                recorder.set_viewport_and_scissor(vp, sc);
                break;
            }

            case GuestCommandOpcode::SetRootConstants:
                if (cmd.u32_a != 0u) {
                    recorder.set_compute_root_32bit_constants(
                        cmd.u32_b,
                        static_cast<std::uint32_t>(cmd.constants.size()),
                        cmd.constants.data(),
                        cmd.u32_c);
                } else {
                    recorder.set_graphics_root_32bit_constants(
                        cmd.u32_b,
                        static_cast<std::uint32_t>(cmd.constants.size()),
                        cmd.constants.data(),
                        cmd.u32_c);
                }
                break;

            case GuestCommandOpcode::SetRootCbv:
                if (cmd.u32_a != 0u) {
                    recorder.set_compute_root_cbv(cmd.u32_b, cmd.gpu_va);
                } else {
                    recorder.set_graphics_root_cbv(cmd.u32_b, cmd.gpu_va);
                }
                break;

            case GuestCommandOpcode::SetRootDescriptorTable: {
                const D3D12_GPU_DESCRIPTOR_HANDLE h{cmd.u64_a};
                if (cmd.u32_a != 0u) {
                    recorder.set_compute_root_descriptor_table(cmd.u32_b, h);
                } else {
                    recorder.set_graphics_root_descriptor_table(cmd.u32_b, h);
                }
                break;
            }

            case GuestCommandOpcode::SetVertexBuffer: {
                const D3D12_VERTEX_BUFFER_VIEW vbv{cmd.gpu_va, cmd.u32_b, cmd.u32_c};
                recorder.set_vertex_buffers(
                    cmd.u32_a, std::span<const D3D12_VERTEX_BUFFER_VIEW>{&vbv, 1});
                break;
            }

            case GuestCommandOpcode::SetIndexBuffer: {
                const D3D12_INDEX_BUFFER_VIEW ibv{
                    cmd.gpu_va,
                    cmd.u32_a,
                    (cmd.u32_b != 0u) ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT,
                };
                recorder.set_index_buffer(&ibv);
                break;
            }

            case GuestCommandOpcode::DrawInstanced:
                recorder.draw_instanced(cmd.u32_a, cmd.u32_b, cmd.u32_c, cmd.u32_d);
                break;

            case GuestCommandOpcode::DrawIndexedInstanced:
                recorder.draw_indexed_instanced(
                    cmd.u32_a, cmd.u32_b, cmd.u32_c, cmd.i32_a, cmd.u32_d);
                break;

            case GuestCommandOpcode::Dispatch:
                recorder.dispatch(cmd.u32_a, cmd.u32_b, cmd.u32_c);
                break;

            case GuestCommandOpcode::ExecuteIndirect: {
                if (indirect_mgr == nullptr) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidState,
                        "IndirectExecutionManager required to lower ExecuteIndirect"));
                }
                if (const auto st = indirect_mgr->validate_and_record_indirect(
                        cmd.indirect_exec, recorder, state_tracker);
                    !st.has_value()) {
                    return st;
                }
                break;
            }

            case GuestCommandOpcode::ResourceTransition:
                if (state_tracker != nullptr &&
                    state_tracker->query_state(cmd.resource, 0).has_value()) {
                    if (const auto st = state_tracker->require_state(
                            cmd.resource,
                            static_cast<GpuResourceState>(cmd.u32_b),
                            stream.target_queue,
                            cmd.u32_c);
                        !st.has_value()) {
                        return st;
                    }
                    (void)state_tracker->emit_barriers(recorder);
                } else {
                    recorder.transition_resource(
                        cmd.resource,
                        static_cast<D3D12_RESOURCE_STATES>(cmd.u32_a),
                        static_cast<D3D12_RESOURCE_STATES>(cmd.u32_b),
                        cmd.u32_c);
                    recorder.flush_barriers();
                }
                break;

            case GuestCommandOpcode::UavBarrier:
                if (state_tracker != nullptr) {
                    (void)state_tracker->record_uav_write(cmd.resource);
                    (void)state_tracker->emit_barriers(recorder);
                } else {
                    recorder.uav_barrier(cmd.resource);
                    recorder.flush_barriers();
                }
                break;

            case GuestCommandOpcode::BeginMarker:
                recorder.begin_event_marker(cmd.marker);
                break;

            case GuestCommandOpcode::EndMarker:
                recorder.end_event_marker();
                break;

            case GuestCommandOpcode::SetRenderTargets: {
                std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 8> rtvs{};
                for (std::uint32_t i = 0; i < cmd.u32_a && i < 8u; ++i) {
                    rtvs[i].ptr = static_cast<SIZE_T>(cmd.cpu_desc_ptrs[i]);
                }
                D3D12_CPU_DESCRIPTOR_HANDLE dsv{static_cast<SIZE_T>(cmd.dsv_desc_ptr)};
                recorder.set_render_targets(
                    std::span<const D3D12_CPU_DESCRIPTOR_HANDLE>{rtvs.data(), cmd.u32_a},
                    cmd.u32_b != 0u ? &dsv : nullptr);
                break;
            }

            case GuestCommandOpcode::ClearRenderTarget: {
                const D3D12_CPU_DESCRIPTOR_HANDLE rtv{static_cast<SIZE_T>(cmd.cpu_desc_ptrs[0])};
                recorder.clear_render_target(rtv, cmd.f32_vec.data());
                break;
            }

            case GuestCommandOpcode::ClearDepthStencil: {
                const D3D12_CPU_DESCRIPTOR_HANDLE dsv{static_cast<SIZE_T>(cmd.dsv_desc_ptr)};
                recorder.clear_depth_stencil(
                    dsv,
                    static_cast<D3D12_CLEAR_FLAGS>(cmd.u32_a),
                    cmd.f32_vec[0],
                    static_cast<std::uint8_t>(cmd.u32_b & 0xFFu));
                break;
            }

            case GuestCommandOpcode::SetBlendFactor:
                recorder.set_blend_factor(cmd.f32_vec.data());
                break;

            case GuestCommandOpcode::SetStencilRef:
                recorder.set_stencil_ref(cmd.u32_a);
                break;

            case GuestCommandOpcode::CopyBufferRegion:
                recorder.copy_buffer_region(
                    cmd.resource, cmd.u64_a, cmd.resource_b, cmd.u64_b, cmd.u64_c);
                break;

            case GuestCommandOpcode::CopyTextureRegion: {
                D3D12_TEXTURE_COPY_LOCATION dst{};
                dst.pResource = cmd.resource;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dst.SubresourceIndex = cmd.copy_tex.dst_subresource;

                D3D12_TEXTURE_COPY_LOCATION src{};
                src.pResource = cmd.resource_b;
                if (cmd.copy_tex.src_is_placed_footprint != 0u) {
                    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    src.PlacedFootprint.Offset = cmd.copy_tex.src_footprint_offset;
                    src.PlacedFootprint.Footprint.Format =
                        static_cast<DXGI_FORMAT>(cmd.copy_tex.src_footprint_format);
                    src.PlacedFootprint.Footprint.Width = cmd.copy_tex.src_footprint_width;
                    src.PlacedFootprint.Footprint.Height = cmd.copy_tex.src_footprint_height;
                    src.PlacedFootprint.Footprint.Depth = (std::max)(1u, cmd.copy_tex.src_footprint_depth);
                    src.PlacedFootprint.Footprint.RowPitch = cmd.copy_tex.src_footprint_row_pitch;
                } else {
                    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    src.SubresourceIndex = cmd.copy_tex.src_subresource;
                }
                recorder.copy_texture_region(
                    dst, cmd.copy_tex.dst_x, cmd.copy_tex.dst_y, cmd.copy_tex.dst_z, src, nullptr);
                break;
            }

            case GuestCommandOpcode::AliasingBarrier:
                recorder.aliasing_barrier(cmd.resource, cmd.resource_b);
                recorder.flush_barriers();
                break;

            case GuestCommandOpcode::DispatchMesh:
                recorder.dispatch_mesh(cmd.u32_a, cmd.u32_b, cmd.u32_c);
                break;

            case GuestCommandOpcode::SetShadingRate: {
                const D3D12_SHADING_RATE_COMBINER combs[2] = {
                    static_cast<D3D12_SHADING_RATE_COMBINER>(cmd.u32_b),
                    static_cast<D3D12_SHADING_RATE_COMBINER>(cmd.u32_c),
                };
                recorder.set_shading_rate(
                    static_cast<D3D12_SHADING_RATE>(cmd.u32_a),
                    cmd.u32_d != 0u ? combs : nullptr);
                break;
            }

            case GuestCommandOpcode::DispatchRaysUnsupportedInM6:
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::UnsupportedFeature,
                    "DispatchRays is deferred to Milestone 10 (ADR-027)"));
        }
    }

    return core::Status{};
}

struct GuestCommandValidator::ParallelPool {
    static constexpr std::size_t kMaxWorkers = 7u;

    struct Job {
        const GuestCommandValidator* self{nullptr};
        const ValidatedCommandStream* stream{nullptr};
        std::span<CommandContextLease> leases{};
        std::span<const ParallelStreamSlice> slices{};
        const std::function<void(ICommandRecorder&, std::size_t)>* prelude{nullptr};
        const IndirectExecutionManager* indirect_mgr{nullptr};
        std::vector<core::Status>* statuses{nullptr};
        std::size_t worker_slice_limit{0};
    };

    std::mutex dispatch_mutex{};
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> epoch{0};
    std::atomic<std::uint32_t> remaining{0};
    Job current_job{};
    std::vector<std::thread> workers{};

    static void execute_slice(const Job& job, std::size_t s_idx) noexcept {
        auto& rec = job.leases[s_idx].recorder();
        if (job.prelude != nullptr && *job.prelude) {
            try {
                (*job.prelude)(rec, s_idx);
            } catch (...) {
                (*job.statuses)[s_idx] = std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState,
                    "per_slice_prelude threw an exception in lower_stream_parallel"));
                return;
            }
        }
        (*job.statuses)[s_idx] = job.self->lower_validated_stream_slice(
            *job.stream,
            job.slices[s_idx].begin_index,
            job.slices[s_idx].end_index,
            rec,
            nullptr,
            job.indirect_mgr);
    }

    ~ParallelPool() noexcept {
        stop.store(true, std::memory_order_release);
        epoch.fetch_add(1u, std::memory_order_release);
        epoch.notify_all();
        for (auto& w : workers) {
            if (w.joinable()) {
                w.join();
            }
        }
    }

    bool ensure_workers(std::size_t needed) noexcept {
        const std::size_t target = (std::min)(needed, kMaxWorkers);
        if (workers.size() >= target) {
            return true;
        }
        try {
            workers.reserve(target);
            const std::uint64_t init_epoch = epoch.load(std::memory_order_acquire);
            while (workers.size() < target) {
                const std::size_t w_idx = workers.size();
                workers.emplace_back([this, w_idx, init_epoch]() noexcept {
                    std::uint64_t seen = init_epoch;
                    while (true) {
                        std::uint64_t cur = epoch.load(std::memory_order_acquire);
                        for (int spin = 0; cur == seen && spin < 64; ++spin) {
                            _mm_pause();
                            cur = epoch.load(std::memory_order_acquire);
                        }
                        while (cur == seen) {
                            epoch.wait(seen, std::memory_order_acquire);
                            cur = epoch.load(std::memory_order_acquire);
                        }
                        seen = cur;
                        if (stop.load(std::memory_order_acquire)) {
                            return;
                        }
                        if ((w_idx + 1u) < current_job.worker_slice_limit) {
                            execute_slice(current_job, w_idx + 1u);
                        }
                        if (remaining.fetch_sub(1u, std::memory_order_acq_rel) == 1u) {
                            remaining.notify_one();
                        }
                    }
                });
            }
            return true;
        } catch (...) {
            return !workers.empty();
        }
    }
};

GuestCommandValidator::~GuestCommandValidator() noexcept {
    delete parallel_pool_.exchange(nullptr, std::memory_order_acq_rel);
}

GuestCommandValidator::GuestCommandValidator(GuestCommandValidator&& other) noexcept
    : parallel_pool_(other.parallel_pool_.exchange(nullptr, std::memory_order_acq_rel)) {}

GuestCommandValidator& GuestCommandValidator::operator=(GuestCommandValidator&& other) noexcept {
    if (this != &other) {
        delete parallel_pool_.exchange(
            other.parallel_pool_.exchange(nullptr, std::memory_order_acq_rel),
            std::memory_order_acq_rel);
    }
    return *this;
}

core::Status GuestCommandValidator::lower_stream_parallel(
    const ValidatedCommandStream& stream,
    std::span<CommandContextLease> target_leases,
    std::span<const ParallelStreamSlice> slices,
    const std::function<void(ICommandRecorder&, std::size_t)>& per_slice_prelude,
    const IndirectExecutionManager* indirect_mgr) const noexcept {
    if (target_leases.empty() || target_leases.size() != slices.size()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "lower_stream_parallel requires non-empty matching target_leases and slices"));
    }
    for (std::size_t i = 0; i < slices.size(); ++i) {
        if (!target_leases[i].valid() || target_leases[i].queue_type() != stream.target_queue) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "invalid or queue-mismatched CommandContextLease in lower_stream_parallel"));
        }
        if (slices[i].begin_index > slices[i].end_index ||
            slices[i].end_index > stream.commands.size()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds,
                "ParallelStreamSlice out of bounds"));
        }
    }

    if (target_leases.size() == 1u) {
        auto& rec = target_leases[0].recorder();
        if (per_slice_prelude) {
            try {
                per_slice_prelude(rec, 0u);
            } catch (...) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidState,
                    "per_slice_prelude threw an exception in lower_stream_parallel"));
            }
        }
        return lower_validated_stream_slice(
            stream, slices[0].begin_index, slices[0].end_index, rec, nullptr, indirect_mgr);
    }

    try {
        ParallelPool* pool = parallel_pool_.load(std::memory_order_acquire);
        if (pool == nullptr) {
            auto candidate = std::make_unique<ParallelPool>();
            ParallelPool* expected = nullptr;
            if (parallel_pool_.compare_exchange_strong(
                    expected, candidate.get(), std::memory_order_acq_rel, std::memory_order_acquire)) {
                pool = candidate.release();
            } else {
                pool = expected;
            }
        }

        std::lock_guard dispatch_lock(pool->dispatch_mutex);
        std::vector<core::Status> statuses(target_leases.size());
        const bool have_workers = pool->ensure_workers(target_leases.size() - 1u);
        const std::size_t active_pool_workers = have_workers ? pool->workers.size() : 0u;
        const std::size_t worker_slice_limit = (std::min)(target_leases.size(), active_pool_workers + 1u);

        pool->current_job = ParallelPool::Job{
            .self = this,
            .stream = &stream,
            .leases = target_leases,
            .slices = slices,
            .prelude = &per_slice_prelude,
            .indirect_mgr = indirect_mgr,
            .statuses = &statuses,
            .worker_slice_limit = worker_slice_limit,
        };

        if (active_pool_workers > 0u) {
            pool->remaining.store(static_cast<std::uint32_t>(active_pool_workers), std::memory_order_release);
            pool->epoch.fetch_add(1u, std::memory_order_release);
            pool->epoch.notify_all();
        }

        // Calling thread executes slice 0 (and any excess slices beyond worker_slice_limit).
        ParallelPool::execute_slice(pool->current_job, 0u);
        for (std::size_t extra = worker_slice_limit; extra < target_leases.size(); ++extra) {
            ParallelPool::execute_slice(pool->current_job, extra);
        }

        if (active_pool_workers > 0u) {
            std::uint32_t rem = pool->remaining.load(std::memory_order_acquire);
            for (int spin = 0; rem != 0u && spin < 64; ++spin) {
                _mm_pause();
                rem = pool->remaining.load(std::memory_order_acquire);
            }
            while (rem != 0u) {
                pool->remaining.wait(rem, std::memory_order_acquire);
                rem = pool->remaining.load(std::memory_order_acquire);
            }
        }

        for (const auto& st : statuses) {
            if (!st.has_value()) {
                return st;
            }
        }
        return {};
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to dispatch parallel command lowering"));
    }
}

}  // namespace pz::graphics
