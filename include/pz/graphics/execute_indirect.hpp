// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/graphics/pipeline_cache.hpp"
#include "pz/graphics/subresource_state.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::graphics {

class ICommandRecorder;

enum class IndirectArgKind : std::uint8_t {
    Draw = 0,
    DrawIndexed = 1,
    Dispatch = 2,
    Constant = 3,
    VertexBufferView = 4,
    IndexBufferView = 5,
    ConstantBufferView = 6,
    ShaderResourceView = 7,
    UnorderedAccessView = 8,
};

struct IndirectArgDesc {
    IndirectArgKind kind{IndirectArgKind::Draw};
    std::uint32_t root_parameter_index{0};
    std::uint32_t dest_offset_32bit{0};
    std::uint32_t num_32bit_values{0};
    std::uint32_t vb_slot{0};
};

struct IndirectSignatureDesc {
    std::vector<IndirectArgDesc> args{};
    std::uint32_t byte_stride{0};
    // Required whenever args contains any root-signature-dependent entry (Constant/CBV/SRV/UAV).
    RootSignatureHandle root_signature{};
    std::string debug_name{};
};

struct IndirectExecutionDesc {
    IndirectSignatureHandle signature{};
    // Must match signature's root_signature when signature requires a root signature.
    RootSignatureHandle bound_root_signature{};
    std::uint32_t max_command_count{0};
    GpuResourceId argument_buffer{};
    std::uint64_t argument_buffer_offset{0};
    GpuResourceId count_buffer{};
    std::uint64_t count_buffer_offset{0};
    GpuQueueType queue{GpuQueueType::Direct};
    memory::FenceDependency submission_fence{};
};

// Manages D3D12 ID3D12CommandSignature creation and validated ExecuteIndirect recording
// (stride, 4-byte alignment, argument ordering, root-signature compatibility, buffer/count
// bounds, non-overlap, and UAV -> INDIRECT_ARGUMENT transitions per ADR-028).
class IndirectExecutionManager {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<IndirectExecutionManager>> create(
        D3d12DeviceContext& device,
        GpuMemoryManager& gpu_memory,
        PipelineCache& pipeline_cache,
        memory::RetirementManager& retirement) noexcept;

    ~IndirectExecutionManager() noexcept;

    IndirectExecutionManager(const IndirectExecutionManager&) = delete;
    IndirectExecutionManager& operator=(const IndirectExecutionManager&) = delete;

    [[nodiscard]] core::Result<IndirectSignatureHandle> create_signature(
        const IndirectSignatureDesc& desc) noexcept;

    [[nodiscard]] core::Status validate_execution(
        const IndirectExecutionDesc& exec) const noexcept;

    [[nodiscard]] core::Status validate_and_record_indirect(
        const IndirectExecutionDesc& exec,
        ICommandRecorder& recorder,
        SubresourceStateTracker* state_tracker = nullptr) const noexcept;

    [[nodiscard]] ID3D12CommandSignature* native_signature(
        IndirectSignatureHandle h) const noexcept;

    [[nodiscard]] bool is_dispatch_signature(IndirectSignatureHandle h) const noexcept;

    [[nodiscard]] core::Status retire_signature(
        IndirectSignatureHandle h,
        std::span<const memory::FenceDependency> deps = {}) noexcept;

    void shutdown() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit IndirectExecutionManager(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
