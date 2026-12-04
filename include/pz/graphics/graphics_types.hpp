// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "pz/core/types.hpp"

// Forward-declare Win32/D3D12/DXGI COM interfaces so public headers stay free of <Windows.h>.
struct ID3D12Device;
struct ID3D12Device2;
struct ID3D12Device5;
struct ID3D12Device8;
struct ID3D12Resource;
struct ID3D12Heap;
struct ID3D12CommandQueue;
struct ID3D12CommandList;
struct ID3D12GraphicsCommandList;
struct ID3D12GraphicsCommandList4;
struct ID3D12GraphicsCommandList5;
struct ID3D12GraphicsCommandList6;
struct ID3D12GraphicsCommandList7;
struct ID3D12CommandAllocator;
struct ID3D12Fence;
struct ID3D12DescriptorHeap;
struct ID3D12PipelineState;
struct ID3D12PipelineLibrary1;
struct ID3D12StateObject;
struct ID3D12StateObjectProperties;
struct ID3D12RootSignature;
struct ID3D12CommandSignature;
struct ID3D12QueryHeap;
struct IDXGIAdapter3;
struct IDXGIFactory6;

namespace pz::graphics {

struct GpuHeapTag {};
using GpuHeapId = core::StrongId<GpuHeapTag, std::uint64_t>;

struct GpuResourceTag {};
using GpuResourceId = core::StrongId<GpuResourceTag, std::uint64_t>;

struct PipelineTag {};
using PipelineHandle = core::StrongId<PipelineTag, std::uint64_t>;

struct RootSignatureTag {};
using RootSignatureHandle = core::StrongId<RootSignatureTag, std::uint64_t>;

struct IndirectSignatureTag {};
using IndirectSignatureHandle = core::StrongId<IndirectSignatureTag, std::uint64_t>;

enum class PipelineKind : std::uint8_t {
    Graphics = 0,
    Compute = 1,
    // Retained for M6 backwards-compatibility tests (ADR-027).
    RaytracingUnsupportedInM6 = 2,
    // Milestone 10 production DXR & Mesh pipelines (ADR-049, ADR-050).
    Raytracing = 3,
    Mesh = 4,
};

struct CpuDescriptorTag {};
using CpuDescriptorHandle = core::StrongId<CpuDescriptorTag, std::uint64_t>;

inline constexpr std::uint64_t kCpuDescriptorMaxGeneration = 0x0000'00FF'FFFF'FFFFULL;

// Exact bit packing (ADR-025): [heap_type:4 | shard:4 | slot:16 | generation:40]
[[nodiscard]] constexpr CpuDescriptorHandle pack_cpu_descriptor_handle(
    std::uint8_t heap_type,
    std::uint8_t shard,
    std::uint16_t slot,
    std::uint64_t generation) noexcept {
    const std::uint64_t raw =
        (static_cast<std::uint64_t>(heap_type & 0x0Fu) << 60u) |
        (static_cast<std::uint64_t>(shard & 0x0Fu) << 56u) |
        (static_cast<std::uint64_t>(slot) << 40u) |
        (generation & kCpuDescriptorMaxGeneration);
    return CpuDescriptorHandle{raw};
}

[[nodiscard]] constexpr std::uint8_t unpack_cpu_descriptor_heap_type(
    CpuDescriptorHandle h) noexcept {
    return static_cast<std::uint8_t>((h.value() >> 60u) & 0x0Fu);
}

[[nodiscard]] constexpr std::uint8_t unpack_cpu_descriptor_shard(
    CpuDescriptorHandle h) noexcept {
    return static_cast<std::uint8_t>((h.value() >> 56u) & 0x0Fu);
}

[[nodiscard]] constexpr std::uint16_t unpack_cpu_descriptor_slot(
    CpuDescriptorHandle h) noexcept {
    return static_cast<std::uint16_t>((h.value() >> 40u) & 0xFFFFu);
}

[[nodiscard]] constexpr std::uint64_t unpack_cpu_descriptor_generation(
    CpuDescriptorHandle h) noexcept {
    return h.value() & kCpuDescriptorMaxGeneration;
}

struct GpuDescriptorTableHandle {
    std::uint32_t base_index{0};
    std::uint32_t count{0};
    std::uint64_t generation{0};
    std::uint64_t gpu_handle_ptr{0};
    std::uint64_t cpu_shadow_ptr{0};

    [[nodiscard]] constexpr bool is_valid() const noexcept {
        return generation != 0 && count != 0;
    }
};

enum class GpuQueueType : std::uint8_t {
    Direct = 0,
    Compute = 1,
    Copy = 2,
    Count = 3,
};

struct CommandSubmissionTicket {
    GpuQueueType queue{GpuQueueType::Direct};
    std::uint64_t epoch{0};

    [[nodiscard]] constexpr bool is_valid() const noexcept { return epoch != 0; }
};

enum class GpuHeapDomain : std::uint8_t {
    DefaultDeviceLocal = 0,
    Upload = 1,
    Readback = 2,
    GpuUploadDirect = 3,
};

enum class GpuResourceCoherencyClass : std::uint8_t {
    ImmutableGpu = 0,
    ExplicitStagedUploadReadback = 1,
    PrivateWriteWatchCoherent = 2,
    SmallBufferShadowDiff = 3,
    ScopedEpochPageTrap = 4,
    DirectGpuUploadHeap = 5,
    UnsynchronizedConcurrentCpuGpuAliased = 6,
};

// Mirrors exact D3D12_RESOURCE_STATES bitmasks without pulling <d3d12.h> into public headers.
enum class GpuResourceState : std::uint32_t {
    Common = 0u,
    VertexAndConstantBuffer = 0x1u,
    IndexBuffer = 0x2u,
    RenderTarget = 0x4u,
    UnorderedAccess = 0x8u,
    DepthWrite = 0x10u,
    DepthRead = 0x20u,
    NonPixelShaderResource = 0x40u,
    PixelShaderResource = 0x80u,
    AllShaderResource = 0x40u | 0x80u,
    IndirectArgument = 0x200u,
    CopyDest = 0x400u,
    CopySource = 0x800u,
    GenericRead = 0x1u | 0x2u | 0x40u | 0x80u | 0x200u | 0x800u,
    RaytracingAccelerationStructure = 0x400000u,
    ShadingRateSource = 0x1000000u,
};

struct AdapterCapabilities {
    std::string adapter_name{};
    std::uint32_t vendor_id{0};
    std::uint32_t device_id{0};
    std::uint32_t subsys_id{0};
    std::uint32_t revision{0};
    std::uint64_t dedicated_vram_bytes{0};
    std::uint64_t shared_system_bytes{0};
    bool is_software_adapter{false};
    std::uint32_t max_feature_level{0};
    std::uint32_t max_shader_model{0};
    std::uint32_t max_gpu_va_bits_per_resource{0};
    std::uint32_t max_gpu_va_bits_per_process{0};
    bool is_uma{false};
    bool is_cache_coherent_uma{false};
    bool gpu_upload_heap_supported{false};
    bool rebar_custom_l1_cpu_visible{false};
    std::uint32_t resource_binding_tier{0};
    std::uint32_t resource_heap_tier{0};
    bool enhanced_barriers_supported{false};
    // Milestone 10 advanced GPU capability tiers (ADR-049, ADR-050):
    // raytracing_tier: 0 = None, 10 = Tier_1_0, 11 = Tier_1_1
    std::uint32_t raytracing_tier{0};
    // mesh_shader_tier: 0 = None, 10 = Tier_1
    std::uint32_t mesh_shader_tier{0};
    // variable_shading_rate_tier: 0 = None, 1 = Tier_1, 2 = Tier_2
    std::uint32_t variable_shading_rate_tier{0};
    std::uint32_t shading_rate_image_tile_size{0};
    // sampler_feedback_tier: 0 = None, 90 = Tier_0_9, 100 = Tier_1_0
    std::uint32_t sampler_feedback_tier{0};
    // tiled_resources_tier: 0 = NotSupported, 1..4
    std::uint32_t tiled_resources_tier{0};
};

struct DxgiMemoryBudgetInfo {
    std::uint64_t local_budget_bytes{0};
    std::uint64_t local_current_usage_bytes{0};
    std::uint64_t non_local_budget_bytes{0};
    std::uint64_t non_local_current_usage_bytes{0};
};

struct DeviceLossReport {
    bool device_lost{false};
    std::uint32_t removed_reason_hresult{0};
    std::uint64_t page_fault_gpu_va{0};
    std::vector<std::string> dred_breadcrumbs{};
};

}  // namespace pz::graphics
