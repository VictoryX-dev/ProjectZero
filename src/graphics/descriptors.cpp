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

#include <pz/graphics/descriptors.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;

[[nodiscard]] D3D12_DESCRIPTOR_HEAP_TYPE to_d3d12_heap_type(DescriptorHeapKind kind) noexcept {
    switch (kind) {
        case DescriptorHeapKind::CbvSrvUav: return D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        case DescriptorHeapKind::Rtv: return D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        case DescriptorHeapKind::Dsv: return D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        case DescriptorHeapKind::Sampler: return D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        case DescriptorHeapKind::Count: break;
    }
    return D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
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

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct CpuDescriptorPool {
    struct Slot {
        std::uint64_t generation{1};
        bool alive{false};
        bool permanently_retired{false};
    };

    DescriptorHeapKind kind{DescriptorHeapKind::CbvSrvUav};
    ComPtr<ID3D12DescriptorHeap> heap{};
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_start{};
    std::uint32_t stride{0};
    std::uint32_t capacity{0};
    std::uint32_t in_use{0};
    mutable memory::ContentionMutex mutex{};  // Level 0.65
    std::vector<Slot> slots{};
    std::vector<std::uint16_t> free_slots{};

    [[nodiscard]] core::Status init(
        ID3D12Device* dev,
        DescriptorHeapKind k,
        std::uint32_t cap) noexcept {
        if (cap == 0 || cap > 65535u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "CPU descriptor pool capacity must be in [1, 65535]"));
        }
        kind = k;
        capacity = cap;
        const D3D12_DESCRIPTOR_HEAP_TYPE d3d_type = to_d3d12_heap_type(k);
        stride = dev->GetDescriptorHandleIncrementSize(d3d_type);

        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = d3d_type;
        desc.NumDescriptors = cap;
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        desc.NodeMask = 0;

        const HRESULT hr = dev->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap));
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "CreateDescriptorHeap (CPU staging) failed",
                static_cast<std::uint32_t>(hr)));
        }
        cpu_start = heap->GetCPUDescriptorHandleForHeapStart();

        try {
            slots.resize(cap);
            free_slots.reserve(cap);
            for (std::uint32_t i = cap; i > 0; --i) {
                free_slots.push_back(static_cast<std::uint16_t>(i - 1u));
            }
        } catch (...) {
            heap.Reset();
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "failed to allocate CPU descriptor pool metadata"));
        }
        return {};
    }

    [[nodiscard]] core::Result<CpuDescriptorHandle> allocate() noexcept {
        std::lock_guard lock(mutex);
        if (free_slots.empty()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "CPU descriptor staging pool exhausted"));
        }
        const std::uint16_t idx = free_slots.back();
        free_slots.pop_back();
        auto& s = slots[idx];
        s.alive = true;
        ++in_use;
        return pack_cpu_descriptor_handle(static_cast<std::uint8_t>(kind), 0u, idx, s.generation);
    }

    [[nodiscard]] core::Status free(CpuDescriptorHandle h) noexcept {
        const auto ht = unpack_cpu_descriptor_heap_type(h);
        const auto idx = unpack_cpu_descriptor_slot(h);
        const auto gen = unpack_cpu_descriptor_generation(h);
        if (ht != static_cast<std::uint8_t>(kind) || idx >= capacity || gen == 0) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "invalid CpuDescriptorHandle"));
        }

        std::lock_guard lock(mutex);
        auto& s = slots[idx];
        if (!s.alive || s.generation != gen) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "stale or double-freed CpuDescriptorHandle"));
        }
        s.alive = false;
        --in_use;
        if (s.generation >= kCpuDescriptorMaxGeneration) {
            s.permanently_retired = true;
        } else {
            ++s.generation;
            try {
                free_slots.push_back(idx);
            } catch (...) {
                s.permanently_retired = true;
            }
        }
        return {};
    }

    [[nodiscard]] core::Result<D3D12_CPU_DESCRIPTOR_HANDLE> resolve(CpuDescriptorHandle h) const noexcept {
        const auto ht = unpack_cpu_descriptor_heap_type(h);
        const auto idx = unpack_cpu_descriptor_slot(h);
        const auto gen = unpack_cpu_descriptor_generation(h);
        if (ht != static_cast<std::uint8_t>(kind) || idx >= capacity || gen == 0) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "invalid CpuDescriptorHandle or heap kind mismatch"));
        }

        std::lock_guard lock(mutex);
        const auto& s = slots[idx];
        if (!s.alive || s.generation != gen) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "stale CpuDescriptorHandle"));
        }
        D3D12_CPU_DESCRIPTOR_HANDLE out{};
        out.ptr = cpu_start.ptr + static_cast<SIZE_T>(idx) * static_cast<SIZE_T>(stride);
        return out;
    }

    void shutdown() noexcept {
        std::lock_guard lock(mutex);
        heap.Reset();
        slots.clear();
        free_slots.clear();
        in_use = 0;
    }
};

struct ShaderVisibleHeap : std::enable_shared_from_this<ShaderVisibleHeap> {
    struct FreeSpan {
        std::uint32_t offset{0};
        std::uint32_t count{0};
    };

    struct ActivePersistent {
        std::uint32_t offset{0};
        std::uint32_t count{0};
        std::uint64_t generation{0};
        bool retired{false};
    };

    struct InFlightRingSlice {
        std::uint32_t start{0};
        std::uint32_t count{0};
        std::uint32_t pad_at_end{0};
        std::vector<memory::FenceDependency> deps{};
    };

    DescriptorHeapKind kind{DescriptorHeapKind::CbvSrvUav};
    ComPtr<ID3D12DescriptorHeap> heap{};
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_start{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_start{};
    std::uint32_t stride{0};
    std::uint32_t persistent_cap{0};
    std::uint32_t ring_cap{0};

    mutable memory::ContentionMutex mutex{};  // Level 0.65
    std::vector<FreeSpan> persistent_free{};
    std::unordered_map<std::uint64_t, ActivePersistent> persistent_active{};
    std::uint32_t persistent_in_use{0};
    std::uint64_t next_generation{1};
    std::uint64_t next_retire_key{1};

    std::uint32_t ring_head{0};
    std::uint32_t ring_used{0};
    std::deque<InFlightRingSlice> in_flight_ring{};

    std::atomic<std::uint64_t> total_publications{0};
    std::atomic<std::uint64_t> total_exhaustions{0};

    [[nodiscard]] core::Status init(
        ID3D12Device* dev,
        DescriptorHeapKind k,
        std::uint32_t pers_cap,
        std::uint32_t r_cap) noexcept {
        if (k != DescriptorHeapKind::CbvSrvUav && k != DescriptorHeapKind::Sampler) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "shader-visible heap supports only CbvSrvUav and Sampler"));
        }
        const std::uint64_t total = static_cast<std::uint64_t>(pers_cap) + static_cast<std::uint64_t>(r_cap);
        if (total == 0) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "shader-visible descriptor heap total capacity must be > 0"));
        }
        if (k == DescriptorHeapKind::Sampler && total > 2048ULL) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "D3D12 shader-visible Sampler heap cannot exceed 2048 descriptors"));
        }

        kind = k;
        persistent_cap = pers_cap;
        ring_cap = r_cap;
        const D3D12_DESCRIPTOR_HEAP_TYPE d3d_type = to_d3d12_heap_type(k);
        stride = dev->GetDescriptorHandleIncrementSize(d3d_type);

        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = d3d_type;
        desc.NumDescriptors = static_cast<UINT>(total);
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        desc.NodeMask = 0;

        const HRESULT hr = dev->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap));
        if (FAILED(hr)) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "CreateDescriptorHeap (shader-visible) failed",
                static_cast<std::uint32_t>(hr)));
        }

        cpu_start = heap->GetCPUDescriptorHandleForHeapStart();
        gpu_start = heap->GetGPUDescriptorHandleForHeapStart();

        try {
            if (pers_cap > 0) {
                persistent_free.push_back(FreeSpan{0, pers_cap});
            }
        } catch (...) {
            heap.Reset();
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "failed to initialize shader-visible heap free spans"));
        }
        return {};
    }

    void reclaim_ring_unlocked(const memory::ITimelineProvider& timelines) noexcept {
        while (!in_flight_ring.empty()) {
            const auto& front = in_flight_ring.front();
            if (!all_deps_completed(timelines, front.deps)) {
                break;
            }
            const std::uint32_t freed = front.count + front.pad_at_end;
            ring_used = (ring_used >= freed) ? (ring_used - freed) : 0u;
            in_flight_ring.pop_front();
        }
        if (in_flight_ring.empty()) {
            ring_head = 0;
            ring_used = 0;
        }
    }

    void return_persistent_span_unlocked(std::uint32_t offset, std::uint32_t count) noexcept {
        persistent_in_use = (persistent_in_use >= count) ? (persistent_in_use - count) : 0u;
        try {
            auto it = std::lower_bound(
                persistent_free.begin(),
                persistent_free.end(),
                offset,
                [](const FreeSpan& sp, std::uint32_t off) { return sp.offset < off; });
            it = persistent_free.insert(it, FreeSpan{offset, count});

            // Coalesce with next
            if (it + 1 != persistent_free.end() && it->offset + it->count == (it + 1)->offset) {
                it->count += (it + 1)->count;
                persistent_free.erase(it + 1);
            }
            // Coalesce with prev
            if (it != persistent_free.begin() && (it - 1)->offset + (it - 1)->count == it->offset) {
                (it - 1)->count += it->count;
                persistent_free.erase(it);
            }
        } catch (...) {
        }
    }

    void shutdown() noexcept {
        std::lock_guard lock(mutex);
        heap.Reset();
        persistent_free.clear();
        persistent_active.clear();
        in_flight_ring.clear();
        persistent_in_use = 0;
        ring_head = 0;
        ring_used = 0;
    }
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

}  // namespace

struct DescriptorSystem::Impl {
    Impl(
        D3d12DeviceContext& dev,
        memory::ITimelineProvider& tl,
        memory::RetirementManager& ret) noexcept
        : device(dev), timelines(tl), retirement(ret) {}

    D3d12DeviceContext& device;
    memory::ITimelineProvider& timelines;
    memory::RetirementManager& retirement;

    CpuDescriptorPool cpu_pools[static_cast<std::size_t>(DescriptorHeapKind::Count)]{};
    std::shared_ptr<ShaderVisibleHeap> gpu_cbv_srv_uav{};
    std::shared_ptr<ShaderVisibleHeap> gpu_sampler{};

    [[nodiscard]] ShaderVisibleHeap* shader_heap(DescriptorHeapKind kind) const noexcept {
        if (kind == DescriptorHeapKind::CbvSrvUav) {
            return gpu_cbv_srv_uav.get();
        }
        if (kind == DescriptorHeapKind::Sampler) {
            return gpu_sampler.get();
        }
        return nullptr;
    }

    [[nodiscard]] std::shared_ptr<ShaderVisibleHeap> shader_heap_shared(DescriptorHeapKind kind) const noexcept {
        if (kind == DescriptorHeapKind::CbvSrvUav) {
            return gpu_cbv_srv_uav;
        }
        if (kind == DescriptorHeapKind::Sampler) {
            return gpu_sampler;
        }
        return {};
    }
};

void DescriptorSystem::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

DescriptorSystem::DescriptorSystem(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

DescriptorSystem::~DescriptorSystem() noexcept {
    shutdown();
}

core::Result<std::unique_ptr<DescriptorSystem>> DescriptorSystem::create(
    D3d12DeviceContext& device,
    memory::ITimelineProvider& timelines,
    memory::RetirementManager& retirement,
    const DescriptorSystemConfig& config) noexcept {
    ID3D12Device* dev = device.native_device();
    if (dev == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "DescriptorSystem requires valid D3d12DeviceContext"));
    }

    try {
        std::unique_ptr<Impl, ImplDeleter> impl(new Impl(device, timelines, retirement));
        if (auto st = impl->cpu_pools[0].init(dev, DescriptorHeapKind::CbvSrvUav, config.cpu_cbv_srv_uav_capacity); !st) {
            return std::unexpected(st.error());
        }
        if (auto st = impl->cpu_pools[1].init(dev, DescriptorHeapKind::Rtv, config.cpu_rtv_capacity); !st) {
            return std::unexpected(st.error());
        }
        if (auto st = impl->cpu_pools[2].init(dev, DescriptorHeapKind::Dsv, config.cpu_dsv_capacity); !st) {
            return std::unexpected(st.error());
        }
        if (auto st = impl->cpu_pools[3].init(dev, DescriptorHeapKind::Sampler, config.cpu_sampler_capacity); !st) {
            return std::unexpected(st.error());
        }

        impl->gpu_cbv_srv_uav = std::make_shared<ShaderVisibleHeap>();
        if (auto st = impl->gpu_cbv_srv_uav->init(
                dev,
                DescriptorHeapKind::CbvSrvUav,
                config.gpu_cbv_srv_uav_persistent_capacity,
                config.gpu_cbv_srv_uav_ring_capacity);
            !st) {
            return std::unexpected(st.error());
        }

        impl->gpu_sampler = std::make_shared<ShaderVisibleHeap>();
        if (auto st = impl->gpu_sampler->init(
                dev,
                DescriptorHeapKind::Sampler,
                config.gpu_sampler_persistent_capacity,
                config.gpu_sampler_ring_capacity);
            !st) {
            return std::unexpected(st.error());
        }

        return std::unique_ptr<DescriptorSystem>(new DescriptorSystem(std::move(impl)));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate DescriptorSystem"));
    }
}

core::Result<CpuDescriptorHandle> DescriptorSystem::allocate_cpu_descriptor(
    DescriptorHeapKind kind) noexcept {
    if (!impl_ || kind >= DescriptorHeapKind::Count) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid DescriptorHeapKind"));
    }
    return impl_->cpu_pools[static_cast<std::size_t>(kind)].allocate();
}

core::Status DescriptorSystem::free_cpu_descriptor(CpuDescriptorHandle handle) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "DescriptorSystem is shut down"));
    }
    const auto ht = unpack_cpu_descriptor_heap_type(handle);
    if (ht >= static_cast<std::uint8_t>(DescriptorHeapKind::Count)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid CpuDescriptorHandle heap type"));
    }
    return impl_->cpu_pools[ht].free(handle);
}

core::Result<D3D12_CPU_DESCRIPTOR_HANDLE> DescriptorSystem::resolve_cpu_handle(
    CpuDescriptorHandle handle) const noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "DescriptorSystem is shut down"));
    }
    const auto ht = unpack_cpu_descriptor_heap_type(handle);
    if (ht >= static_cast<std::uint8_t>(DescriptorHeapKind::Count)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid CpuDescriptorHandle heap type"));
    }
    return impl_->cpu_pools[ht].resolve(handle);
}

core::Status DescriptorSystem::create_cbv(
    CpuDescriptorHandle dst,
    const D3D12_CONSTANT_BUFFER_VIEW_DESC& desc) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState, "DescriptorSystem unavailable"));
    }
    auto h = impl_->cpu_pools[static_cast<std::size_t>(DescriptorHeapKind::CbvSrvUav)].resolve(dst);
    if (!h.has_value()) {
        return std::unexpected(h.error());
    }
    impl_->device.native_device()->CreateConstantBufferView(&desc, *h);
    return {};
}

core::Status DescriptorSystem::create_buffer_srv(
    CpuDescriptorHandle dst,
    ID3D12Resource* resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC& desc) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr || resource == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, "invalid resource for SRV"));
    }
    auto h = impl_->cpu_pools[static_cast<std::size_t>(DescriptorHeapKind::CbvSrvUav)].resolve(dst);
    if (!h.has_value()) {
        return std::unexpected(h.error());
    }
    impl_->device.native_device()->CreateShaderResourceView(resource, &desc, *h);
    return {};
}

core::Status DescriptorSystem::create_buffer_uav(
    CpuDescriptorHandle dst,
    ID3D12Resource* resource,
    const D3D12_UNORDERED_ACCESS_VIEW_DESC& desc,
    ID3D12Resource* counter_resource) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr || resource == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, "invalid resource for UAV"));
    }
    auto h = impl_->cpu_pools[static_cast<std::size_t>(DescriptorHeapKind::CbvSrvUav)].resolve(dst);
    if (!h.has_value()) {
        return std::unexpected(h.error());
    }
    impl_->device.native_device()->CreateUnorderedAccessView(resource, counter_resource, &desc, *h);
    return {};
}

core::Status DescriptorSystem::create_texture2d_srv(
    CpuDescriptorHandle dst,
    ID3D12Resource* resource,
    const D3D12_SHADER_RESOURCE_VIEW_DESC& desc) noexcept {
    return create_buffer_srv(dst, resource, desc);
}

core::Status DescriptorSystem::create_texture2d_srv_ex(
    CpuDescriptorHandle dst,
    ID3D12Resource* resource,
    GuestTextureFormat view_format,
    ShaderChannelSwizzle swizzle,
    std::uint32_t most_detailed_mip,
    std::uint32_t mip_levels) noexcept {
    const auto info = query_format_compatibility(view_format);
    if (!info.supported || info.srv_dxgi_format == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            info.rejection_reason.empty() ? "unsupported SRV texture format" : info.rejection_reason));
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = static_cast<DXGI_FORMAT>(info.srv_dxgi_format);
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = swizzle.encode_d3d12_mapping();
    srv.Texture2D.MostDetailedMip = most_detailed_mip;
    srv.Texture2D.MipLevels = mip_levels;
    srv.Texture2D.PlaneSlice = 0u;
    srv.Texture2D.ResourceMinLODClamp = 0.0f;
    return create_buffer_srv(dst, resource, srv);
}

core::Status DescriptorSystem::create_texture2d_array_srv(
    CpuDescriptorHandle dst,
    ID3D12Resource* resource,
    GuestTextureFormat view_format,
    std::uint32_t first_array_slice,
    std::uint32_t array_size,
    ShaderChannelSwizzle swizzle,
    std::uint32_t most_detailed_mip,
    std::uint32_t mip_levels) noexcept {
    if (array_size == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "create_texture2d_array_srv requires array_size > 0"));
    }
    const auto info = query_format_compatibility(view_format);
    if (!info.supported || info.srv_dxgi_format == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            info.rejection_reason.empty() ? "unsupported Texture2DArray SRV format" : info.rejection_reason));
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = static_cast<DXGI_FORMAT>(info.srv_dxgi_format);
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Shader4ComponentMapping = swizzle.encode_d3d12_mapping();
    srv.Texture2DArray.MostDetailedMip = most_detailed_mip;
    srv.Texture2DArray.MipLevels = mip_levels;
    srv.Texture2DArray.FirstArraySlice = first_array_slice;
    srv.Texture2DArray.ArraySize = array_size;
    srv.Texture2DArray.PlaneSlice = 0u;
    srv.Texture2DArray.ResourceMinLODClamp = 0.0f;
    return create_buffer_srv(dst, resource, srv);
}

core::Status DescriptorSystem::create_byte_address_buffer_srv(
    CpuDescriptorHandle dst,
    ID3D12Resource* resource,
    std::uint32_t first_element_u32,
    std::uint32_t num_u32_elements) noexcept {
    if (num_u32_elements == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "create_byte_address_buffer_srv requires num_u32_elements > 0"));
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.FirstElement = first_element_u32;
    srv.Buffer.NumElements = num_u32_elements;
    srv.Buffer.StructureByteStride = 0u;
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    return create_buffer_srv(dst, resource, srv);
}

core::Status DescriptorSystem::create_byte_address_buffer_uav(
    CpuDescriptorHandle dst,
    ID3D12Resource* resource,
    std::uint32_t first_element_u32,
    std::uint32_t num_u32_elements) noexcept {
    if (num_u32_elements == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "create_byte_address_buffer_uav requires num_u32_elements > 0"));
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.FirstElement = first_element_u32;
    uav.Buffer.NumElements = num_u32_elements;
    uav.Buffer.StructureByteStride = 0u;
    uav.Buffer.CounterOffsetInBytes = 0u;
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    return create_buffer_uav(dst, resource, uav, nullptr);
}

core::Status DescriptorSystem::create_structured_buffer_srv(
    CpuDescriptorHandle dst,
    ID3D12Resource* resource,
    std::uint32_t num_elements,
    std::uint32_t stride_bytes,
    std::uint64_t first_element) noexcept {
    if (num_elements == 0u || stride_bytes == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "create_structured_buffer_srv requires non-zero num_elements and stride_bytes"));
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_UNKNOWN;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.FirstElement = first_element;
    srv.Buffer.NumElements = num_elements;
    srv.Buffer.StructureByteStride = stride_bytes;
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
    return create_buffer_srv(dst, resource, srv);
}

core::Status DescriptorSystem::create_structured_buffer_uav(
    CpuDescriptorHandle dst,
    ID3D12Resource* resource,
    std::uint32_t num_elements,
    std::uint32_t stride_bytes,
    std::uint64_t first_element) noexcept {
    if (num_elements == 0u || stride_bytes == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "create_structured_buffer_uav requires non-zero num_elements and stride_bytes"));
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_UNKNOWN;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.FirstElement = first_element;
    uav.Buffer.NumElements = num_elements;
    uav.Buffer.StructureByteStride = stride_bytes;
    uav.Buffer.CounterOffsetInBytes = 0u;
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
    return create_buffer_uav(dst, resource, uav, nullptr);
}

core::Status DescriptorSystem::create_rtv(
    CpuDescriptorHandle dst,
    ID3D12Resource* resource,
    const D3D12_RENDER_TARGET_VIEW_DESC* desc) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr || resource == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, "invalid resource for RTV"));
    }
    auto h = impl_->cpu_pools[static_cast<std::size_t>(DescriptorHeapKind::Rtv)].resolve(dst);
    if (!h.has_value()) {
        return std::unexpected(h.error());
    }
    impl_->device.native_device()->CreateRenderTargetView(resource, desc, *h);
    return {};
}

core::Status DescriptorSystem::create_dsv(
    CpuDescriptorHandle dst,
    ID3D12Resource* resource,
    const D3D12_DEPTH_STENCIL_VIEW_DESC* desc) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr || resource == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidArgument, "invalid resource for DSV"));
    }
    auto h = impl_->cpu_pools[static_cast<std::size_t>(DescriptorHeapKind::Dsv)].resolve(dst);
    if (!h.has_value()) {
        return std::unexpected(h.error());
    }
    impl_->device.native_device()->CreateDepthStencilView(resource, desc, *h);
    return {};
}

core::Status DescriptorSystem::create_sampler(
    CpuDescriptorHandle dst,
    const D3D12_SAMPLER_DESC& desc) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(core::ErrorCategory::InvalidState, "DescriptorSystem unavailable"));
    }
    auto h = impl_->cpu_pools[static_cast<std::size_t>(DescriptorHeapKind::Sampler)].resolve(dst);
    if (!h.has_value()) {
        return std::unexpected(h.error());
    }
    impl_->device.native_device()->CreateSampler(&desc, *h);
    return {};
}

core::Result<GpuDescriptorTableHandle> DescriptorSystem::allocate_persistent_gpu_range(
    DescriptorHeapKind kind,
    std::uint32_t count) noexcept {
    if (!impl_ || count == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "allocate_persistent_gpu_range requires count > 0"));
    }
    ShaderVisibleHeap* sv = impl_->shader_heap(kind);
    if (sv == nullptr || !sv->heap) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "persistent GPU descriptor ranges require CbvSrvUav or Sampler heap"));
    }

    std::lock_guard lock(sv->mutex);
    for (auto it = sv->persistent_free.begin(); it != sv->persistent_free.end(); ++it) {
        if (it->count >= count) {
            const std::uint32_t offset = it->offset;
            const std::uint64_t gen = sv->next_generation++;

            try {
                sv->persistent_active.emplace(
                    gen, ShaderVisibleHeap::ActivePersistent{offset, count, gen, false});
            } catch (...) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfMemory,
                    "failed to record persistent GPU descriptor range"));
            }

            if (it->count == count) {
                sv->persistent_free.erase(it);
            } else {
                it->offset += count;
                it->count -= count;
            }
            sv->persistent_in_use += count;

            GpuDescriptorTableHandle out{};
            out.base_index = offset;
            out.count = count;
            out.generation = gen;
            out.gpu_handle_ptr = sv->gpu_start.ptr + static_cast<UINT64>(offset) * sv->stride;
            out.cpu_shadow_ptr = sv->cpu_start.ptr + static_cast<SIZE_T>(offset) * sv->stride;
            return out;
        }
    }

    return std::unexpected(core::Error::make(
        core::ErrorCategory::OutOfMemory,
        "persistent bindless GPU descriptor region exhausted"));
}

core::Status DescriptorSystem::copy_to_persistent_gpu_slot(
    DescriptorHeapKind kind,
    const GpuDescriptorTableHandle& table,
    std::uint32_t slot_offset,
    CpuDescriptorHandle src_cpu_handle) noexcept {
    if (!impl_ || !table.is_valid() || slot_offset >= table.count) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid persistent descriptor table handle or slot_offset"));
    }
    ShaderVisibleHeap* sv = impl_->shader_heap(kind);
    if (sv == nullptr || !sv->heap) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid shader-visible heap kind"));
    }

    auto src_res = impl_->cpu_pools[static_cast<std::size_t>(kind)].resolve(src_cpu_handle);
    if (!src_res.has_value()) {
        return std::unexpected(src_res.error());
    }

    D3D12_CPU_DESCRIPTOR_HANDLE dst_cpu{};
    {
        std::lock_guard lock(sv->mutex);
        auto it = sv->persistent_active.find(table.generation);
        if (it == sv->persistent_active.end() || it->second.retired ||
            it->second.offset != table.base_index || slot_offset >= it->second.count) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "stale or retired persistent GpuDescriptorTableHandle"));
        }
        dst_cpu.ptr = sv->cpu_start.ptr +
                      static_cast<SIZE_T>(it->second.offset + slot_offset) * static_cast<SIZE_T>(sv->stride);
    }

    impl_->device.native_device()->CopyDescriptorsSimple(1, dst_cpu, *src_res, to_d3d12_heap_type(kind));
    return {};
}

core::Status DescriptorSystem::retire_persistent_gpu_range(
    DescriptorHeapKind kind,
    const GpuDescriptorTableHandle& handle,
    std::span<const memory::FenceDependency> fence_deps) noexcept {
    if (!impl_ || !handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid persistent GpuDescriptorTableHandle"));
    }
    auto sv = impl_->shader_heap_shared(kind);
    if (!sv || !sv->heap) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid shader-visible heap kind"));
    }

    std::uint32_t offset = 0;
    std::uint32_t count = 0;
    std::uint64_t retire_key = 0;
    {
        std::lock_guard lock(sv->mutex);
        auto it = sv->persistent_active.find(handle.generation);
        if (it == sv->persistent_active.end() || it->second.retired) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "persistent GpuDescriptorTableHandle already retired or unknown"));
        }
        it->second.retired = true;
        offset = it->second.offset;
        count = it->second.count;
        retire_key = (static_cast<std::uint64_t>(kind) << 60u) | (0x0D00000000000000ULL) | sv->next_retire_key++;
    }

    // Retire strictly via RetirementManager (Level 5, outside Level 0.65 lock).
    std::weak_ptr<ShaderVisibleHeap> weak_sv = sv;
    const std::uint64_t gen = handle.generation;
    auto ret = impl_->retirement.retire(
        retire_key,
        fence_deps,
        [weak_sv, gen, offset, count]() noexcept {
            if (auto locked = weak_sv.lock()) {
                std::lock_guard lk(locked->mutex);
                locked->persistent_active.erase(gen);
                locked->return_persistent_span_unlocked(offset, count);
            }
        });
    if (!ret.has_value()) {
        std::lock_guard lock(sv->mutex);
        if (auto it = sv->persistent_active.find(gen); it != sv->persistent_active.end()) {
            it->second.retired = false;
        }
        return std::unexpected(ret.error());
    }
    return {};
}

core::Result<std::uint32_t> DescriptorSystem::resolve_gpu_heap_index(
    DescriptorHeapKind kind,
    const GpuDescriptorTableHandle& table,
    std::uint32_t slot_offset) const noexcept {
    if (!impl_ || !table.is_valid() || slot_offset >= table.count) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid GpuDescriptorTableHandle or slot_offset for SM 6.6 heap index resolution"));
    }
    ShaderVisibleHeap* sv = impl_->shader_heap(kind);
    if (sv == nullptr || !sv->heap) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "resolve_gpu_heap_index requires CbvSrvUav or Sampler shader-visible heap"));
    }

    std::lock_guard lock(sv->mutex);
    const std::uint64_t total_cap =
        static_cast<std::uint64_t>(sv->persistent_cap) + static_cast<std::uint64_t>(sv->ring_cap);
    const std::uint64_t abs_idx =
        static_cast<std::uint64_t>(table.base_index) + static_cast<std::uint64_t>(slot_offset);
    if (abs_idx >= total_cap) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "resolved GPU descriptor heap index exceeds heap capacity"));
    }

    const std::uint64_t expected_gpu_ptr =
        sv->gpu_start.ptr + static_cast<UINT64>(table.base_index) * static_cast<UINT64>(sv->stride);
    if (table.gpu_handle_ptr != expected_gpu_ptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "GpuDescriptorTableHandle does not belong to this shader-visible heap"));
    }

    if (table.base_index < sv->persistent_cap) {
        const auto it = sv->persistent_active.find(table.generation);
        if (it == sv->persistent_active.end() || it->second.retired ||
            it->second.offset != table.base_index || slot_offset >= it->second.count) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "stale or retired persistent GpuDescriptorTableHandle"));
        }
    }
    return static_cast<std::uint32_t>(abs_idx);
}

core::Result<GpuDescriptorTableHandle> DescriptorSystem::publish_transient_table(
    DescriptorHeapKind kind,
    std::span<const CpuDescriptorHandle> src_handles,
    std::span<const memory::FenceDependency> in_flight_deps) noexcept {
    if (!impl_ || src_handles.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "publish_transient_table requires at least one source CpuDescriptorHandle"));
    }
    ShaderVisibleHeap* sv = impl_->shader_heap(kind);
    if (sv == nullptr || !sv->heap) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "transient table publication requires CbvSrvUav or Sampler heap"));
    }

    const auto count = static_cast<std::uint32_t>(src_handles.size());
    if (count > sv->ring_cap) {
        sv->total_exhaustions.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "requested transient descriptor table exceeds ring capacity"));
    }

    // Resolve and validate all CPU staging handles BEFORE mutating ring state.
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> resolved_src;
    try {
        resolved_src.reserve(src_handles.size());
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate temporary descriptor resolution list"));
    }
    for (const auto h : src_handles) {
        auto r = impl_->cpu_pools[static_cast<std::size_t>(kind)].resolve(h);
        if (!r.has_value()) {
            return std::unexpected(r.error());
        }
        resolved_src.push_back(*r);
    }

    std::vector<memory::FenceDependency> deps_copy;
    try {
        deps_copy.assign(in_flight_deps.begin(), in_flight_deps.end());
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to copy transient descriptor fence dependencies"));
    }

    std::uint32_t abs_base = 0;
    std::uint64_t gen = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE dst_cpu_base{};
    D3D12_GPU_DESCRIPTOR_HANDLE dst_gpu_base{};
    std::uint32_t stride = 0;

    {
        std::lock_guard lock(sv->mutex);  // Level 0.65
        sv->reclaim_ring_unlocked(impl_->timelines);

        std::uint32_t alloc_start = sv->ring_head;
        std::uint32_t pad_at_end = 0;
        if (alloc_start + count > sv->ring_cap) {
            pad_at_end = sv->ring_cap - alloc_start;
            alloc_start = 0;
        }

        if (static_cast<std::uint64_t>(sv->ring_used) + pad_at_end + count > sv->ring_cap) {
            sv->total_exhaustions.fetch_add(1, std::memory_order_relaxed);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "shader-visible transient descriptor ring exhausted (in-flight GPU descriptors protected)"));
        }

        try {
            sv->in_flight_ring.push_back(ShaderVisibleHeap::InFlightRingSlice{
                alloc_start, count, pad_at_end, std::move(deps_copy)});
        } catch (...) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "failed to record transient descriptor ring entry"));
        }

        sv->ring_head = (alloc_start + count) % sv->ring_cap;
        sv->ring_used += (pad_at_end + count);
        gen = sv->next_generation++;
        abs_base = sv->persistent_cap + alloc_start;
        stride = sv->stride;
        dst_cpu_base.ptr = sv->cpu_start.ptr + static_cast<SIZE_T>(abs_base) * static_cast<SIZE_T>(stride);
        dst_gpu_base.ptr = sv->gpu_start.ptr + static_cast<UINT64>(abs_base) * static_cast<UINT64>(stride);
        sv->total_publications.fetch_add(1, std::memory_order_relaxed);
    }

    const D3D12_DESCRIPTOR_HEAP_TYPE d3d_type = to_d3d12_heap_type(kind);
    ID3D12Device* dev = impl_->device.native_device();
    for (std::uint32_t i = 0; i < count; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE dst_slot{};
        dst_slot.ptr = dst_cpu_base.ptr + static_cast<SIZE_T>(i) * static_cast<SIZE_T>(stride);
        dev->CopyDescriptorsSimple(1, dst_slot, resolved_src[i], d3d_type);
    }

    GpuDescriptorTableHandle out{};
    out.base_index = abs_base;
    out.count = count;
    out.generation = gen;
    out.gpu_handle_ptr = dst_gpu_base.ptr;
    out.cpu_shadow_ptr = dst_cpu_base.ptr;
    return out;
}

void DescriptorSystem::reclaim_completed() noexcept {
    if (!impl_) {
        return;
    }
    if (impl_->gpu_cbv_srv_uav) {
        std::lock_guard lock(impl_->gpu_cbv_srv_uav->mutex);
        impl_->gpu_cbv_srv_uav->reclaim_ring_unlocked(impl_->timelines);
    }
    if (impl_->gpu_sampler) {
        std::lock_guard lock(impl_->gpu_sampler->mutex);
        impl_->gpu_sampler->reclaim_ring_unlocked(impl_->timelines);
    }
}

ID3D12DescriptorHeap* DescriptorSystem::native_shader_visible_cbv_srv_uav_heap() const noexcept {
    return (impl_ && impl_->gpu_cbv_srv_uav) ? impl_->gpu_cbv_srv_uav->heap.Get() : nullptr;
}

ID3D12DescriptorHeap* DescriptorSystem::native_shader_visible_sampler_heap() const noexcept {
    return (impl_ && impl_->gpu_sampler) ? impl_->gpu_sampler->heap.Get() : nullptr;
}

std::uint32_t DescriptorSystem::descriptor_increment_size(DescriptorHeapKind kind) const noexcept {
    if (!impl_ || kind >= DescriptorHeapKind::Count) {
        return 0;
    }
    return impl_->cpu_pools[static_cast<std::size_t>(kind)].stride;
}

DescriptorSystemMetrics DescriptorSystem::metrics() const noexcept {
    DescriptorSystemMetrics m{};
    if (!impl_) {
        return m;
    }
    auto add_cont = [&](const memory::ContentionMutex& mtx) {
        const auto s = mtx.snapshot();
        m.contention.acquisitions += s.acquisitions;
        m.contention.contentions += s.contentions;
    };
    {
        std::lock_guard lk(impl_->cpu_pools[0].mutex);
        m.cpu_cbv_srv_uav_in_use = impl_->cpu_pools[0].in_use;
    }
    {
        std::lock_guard lk(impl_->cpu_pools[1].mutex);
        m.cpu_rtv_in_use = impl_->cpu_pools[1].in_use;
    }
    {
        std::lock_guard lk(impl_->cpu_pools[2].mutex);
        m.cpu_dsv_in_use = impl_->cpu_pools[2].in_use;
    }
    {
        std::lock_guard lk(impl_->cpu_pools[3].mutex);
        m.cpu_sampler_in_use = impl_->cpu_pools[3].in_use;
    }
    for (const auto& p : impl_->cpu_pools) {
        add_cont(p.mutex);
    }
    if (impl_->gpu_cbv_srv_uav) {
        std::lock_guard lk(impl_->gpu_cbv_srv_uav->mutex);
        m.gpu_cbv_srv_uav_persistent_in_use = impl_->gpu_cbv_srv_uav->persistent_in_use;
        m.gpu_cbv_srv_uav_ring_in_flight = impl_->gpu_cbv_srv_uav->ring_used;
        m.gpu_cbv_srv_uav_ring_capacity = impl_->gpu_cbv_srv_uav->ring_cap;
        m.total_transient_publications += impl_->gpu_cbv_srv_uav->total_publications.load(std::memory_order_relaxed);
        m.total_transient_exhaustions += impl_->gpu_cbv_srv_uav->total_exhaustions.load(std::memory_order_relaxed);
        add_cont(impl_->gpu_cbv_srv_uav->mutex);
    }
    if (impl_->gpu_sampler) {
        std::lock_guard lk(impl_->gpu_sampler->mutex);
        m.gpu_sampler_persistent_in_use = impl_->gpu_sampler->persistent_in_use;
        m.gpu_sampler_ring_in_flight = impl_->gpu_sampler->ring_used;
        m.gpu_sampler_ring_capacity = impl_->gpu_sampler->ring_cap;
        m.total_transient_publications += impl_->gpu_sampler->total_publications.load(std::memory_order_relaxed);
        m.total_transient_exhaustions += impl_->gpu_sampler->total_exhaustions.load(std::memory_order_relaxed);
        add_cont(impl_->gpu_sampler->mutex);
    }
    return m;
}

void DescriptorSystem::shutdown() noexcept {
    if (!impl_) {
        return;
    }
    for (auto& p : impl_->cpu_pools) {
        p.shutdown();
    }
    if (impl_->gpu_cbv_srv_uav) {
        impl_->gpu_cbv_srv_uav->shutdown();
    }
    if (impl_->gpu_sampler) {
        impl_->gpu_sampler->shutdown();
    }
}

}  // namespace pz::graphics
