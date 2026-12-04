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
#include <span>

#include "pz/core/error.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/format_compatibility.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::graphics {

enum class DescriptorHeapKind : std::uint8_t {
    CbvSrvUav = 0,
    Rtv = 1,
    Dsv = 2,
    Sampler = 3,
    Count = 4,
};

struct DescriptorSystemConfig {
    std::uint32_t cpu_cbv_srv_uav_capacity{4096};
    std::uint32_t cpu_rtv_capacity{256};
    std::uint32_t cpu_dsv_capacity{128};
    std::uint32_t cpu_sampler_capacity{256};

    std::uint32_t gpu_cbv_srv_uav_persistent_capacity{16384};
    std::uint32_t gpu_cbv_srv_uav_ring_capacity{49152};

    std::uint32_t gpu_sampler_persistent_capacity{256};
    std::uint32_t gpu_sampler_ring_capacity{1024};
};

struct DescriptorSystemMetrics {
    std::uint32_t cpu_cbv_srv_uav_in_use{0};
    std::uint32_t cpu_rtv_in_use{0};
    std::uint32_t cpu_dsv_in_use{0};
    std::uint32_t cpu_sampler_in_use{0};

    std::uint32_t gpu_cbv_srv_uav_persistent_in_use{0};
    std::uint32_t gpu_cbv_srv_uav_ring_in_flight{0};
    std::uint32_t gpu_cbv_srv_uav_ring_capacity{0};

    std::uint32_t gpu_sampler_persistent_in_use{0};
    std::uint32_t gpu_sampler_ring_in_flight{0};
    std::uint32_t gpu_sampler_ring_capacity{0};

    std::uint64_t total_transient_publications{0};
    std::uint64_t total_transient_exhaustions{0};
    memory::LockContentionSnapshot contention{};
};

class DescriptorSystem {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<DescriptorSystem>> create(
        D3d12DeviceContext& device,
        memory::ITimelineProvider& timelines,
        memory::RetirementManager& retirement,
        const DescriptorSystemConfig& config = {}) noexcept;

    ~DescriptorSystem() noexcept;

    DescriptorSystem(const DescriptorSystem&) = delete;
    DescriptorSystem& operator=(const DescriptorSystem&) = delete;

    // 40-bit generation-validated CPU staging descriptor pools.
    [[nodiscard]] core::Result<CpuDescriptorHandle> allocate_cpu_descriptor(
        DescriptorHeapKind kind) noexcept;

    [[nodiscard]] core::Status free_cpu_descriptor(CpuDescriptorHandle handle) noexcept;

    [[nodiscard]] core::Result<D3D12_CPU_DESCRIPTOR_HANDLE> resolve_cpu_handle(
        CpuDescriptorHandle handle) const noexcept;

    [[nodiscard]] core::Status create_cbv(
        CpuDescriptorHandle dst,
        const D3D12_CONSTANT_BUFFER_VIEW_DESC& desc) noexcept;

    [[nodiscard]] core::Status create_buffer_srv(
        CpuDescriptorHandle dst,
        ID3D12Resource* resource,
        const D3D12_SHADER_RESOURCE_VIEW_DESC& desc) noexcept;

    [[nodiscard]] core::Status create_buffer_uav(
        CpuDescriptorHandle dst,
        ID3D12Resource* resource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc,
        ID3D12Resource* counter_resource = nullptr) noexcept;

    [[nodiscard]] core::Status create_texture2d_srv(
        CpuDescriptorHandle dst,
        ID3D12Resource* resource,
        const D3D12_SHADER_RESOURCE_VIEW_DESC& desc) noexcept;

    // Milestone 8 expanded format/swizzle/array/buffer descriptor helpers (ADR-038).
    [[nodiscard]] core::Status create_texture2d_srv_ex(
        CpuDescriptorHandle dst,
        ID3D12Resource* resource,
        GuestTextureFormat view_format,
        ShaderChannelSwizzle swizzle = ShaderChannelSwizzle::identity(),
        std::uint32_t most_detailed_mip = 0,
        std::uint32_t mip_levels = 0xFFFFFFFFu) noexcept;

    [[nodiscard]] core::Status create_texture2d_array_srv(
        CpuDescriptorHandle dst,
        ID3D12Resource* resource,
        GuestTextureFormat view_format,
        std::uint32_t first_array_slice,
        std::uint32_t array_size,
        ShaderChannelSwizzle swizzle = ShaderChannelSwizzle::identity(),
        std::uint32_t most_detailed_mip = 0,
        std::uint32_t mip_levels = 0xFFFFFFFFu) noexcept;

    [[nodiscard]] core::Status create_byte_address_buffer_srv(
        CpuDescriptorHandle dst,
        ID3D12Resource* resource,
        std::uint32_t first_element_u32,
        std::uint32_t num_u32_elements) noexcept;

    [[nodiscard]] core::Status create_byte_address_buffer_uav(
        CpuDescriptorHandle dst,
        ID3D12Resource* resource,
        std::uint32_t first_element_u32,
        std::uint32_t num_u32_elements) noexcept;

    [[nodiscard]] core::Status create_structured_buffer_srv(
        CpuDescriptorHandle dst,
        ID3D12Resource* resource,
        std::uint32_t num_elements,
        std::uint32_t stride_bytes,
        std::uint64_t first_element = 0) noexcept;

    [[nodiscard]] core::Status create_structured_buffer_uav(
        CpuDescriptorHandle dst,
        ID3D12Resource* resource,
        std::uint32_t num_elements,
        std::uint32_t stride_bytes,
        std::uint64_t first_element = 0) noexcept;

    [[nodiscard]] core::Status create_rtv(
        CpuDescriptorHandle dst,
        ID3D12Resource* resource,
        const D3D12_RENDER_TARGET_VIEW_DESC* desc = nullptr) noexcept;

    [[nodiscard]] core::Status create_dsv(
        CpuDescriptorHandle dst,
        ID3D12Resource* resource,
        const D3D12_DEPTH_STENCIL_VIEW_DESC* desc = nullptr) noexcept;

    [[nodiscard]] core::Status create_sampler(
        CpuDescriptorHandle dst,
        const D3D12_SAMPLER_DESC& desc) noexcept;

    // Shader-visible Persistent Bindless Region (retired strictly via RetirementManager).
    [[nodiscard]] core::Result<GpuDescriptorTableHandle> allocate_persistent_gpu_range(
        DescriptorHeapKind kind,
        std::uint32_t count) noexcept;

    [[nodiscard]] core::Status copy_to_persistent_gpu_slot(
        DescriptorHeapKind kind,
        const GpuDescriptorTableHandle& table,
        std::uint32_t slot_offset,
        CpuDescriptorHandle src_cpu_handle) noexcept;

    [[nodiscard]] core::Status retire_persistent_gpu_range(
        DescriptorHeapKind kind,
        const GpuDescriptorTableHandle& handle,
        std::span<const memory::FenceDependency> fence_deps) noexcept;

    // Milestone 9 (ADR-043): Resolves a generation- and bounds-validated shader-visible
    // heap index for SM 6.6 ResourceDescriptorHeap[idx] / SamplerDescriptorHeap[idx].
    [[nodiscard]] core::Result<std::uint32_t> resolve_gpu_heap_index(
        DescriptorHeapKind kind,
        const GpuDescriptorTableHandle& table,
        std::uint32_t slot_offset = 0) const noexcept;

    // Shader-visible Submission Transient Ring Region (reclaimed strictly by multi-queue fence
    // watermarks; returns OutOfMemory on exhaustion — NEVER overwrites live GPU descriptors!).
    [[nodiscard]] core::Result<GpuDescriptorTableHandle> publish_transient_table(
        DescriptorHeapKind kind,
        std::span<const CpuDescriptorHandle> src_handles,
        std::span<const memory::FenceDependency> in_flight_deps) noexcept;

    void reclaim_completed() noexcept;

    [[nodiscard]] ID3D12DescriptorHeap* native_shader_visible_cbv_srv_uav_heap() const noexcept;
    [[nodiscard]] ID3D12DescriptorHeap* native_shader_visible_sampler_heap() const noexcept;
    [[nodiscard]] std::uint32_t descriptor_increment_size(DescriptorHeapKind kind) const noexcept;
    [[nodiscard]] DescriptorSystemMetrics metrics() const noexcept;

    void shutdown() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit DescriptorSystem(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
