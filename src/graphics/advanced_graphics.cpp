// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/advanced_graphics.hpp"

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
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;

// Typed subobject wrapper matching D3D12_PIPELINE_STATE_STREAM_DESC alignment rules.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
template <typename Inner, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type>
struct alignas(void*) PsoSubobject {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{Type};
    Inner inner{};
};

struct alignas(void*) MeshPipelineStreamWithAs {
    PsoSubobject<ID3D12RootSignature*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> root_sig{};
    PsoSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS> as{};
    PsoSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS> ms{};
    PsoSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps{};
    PsoSubobject<D3D12_BLEND_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND> blend{};
    PsoSubobject<UINT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK> sample_mask{};
    PsoSubobject<D3D12_RASTERIZER_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER> rasterizer{};
    PsoSubobject<D3D12_DEPTH_STENCIL_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL> depth_stencil{};
    PsoSubobject<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> rtv_formats{};
    PsoSubobject<DXGI_FORMAT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT> dsv_format{};
    PsoSubobject<DXGI_SAMPLE_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC> sample_desc{};
};

struct alignas(void*) MeshPipelineStreamNoAs {
    PsoSubobject<ID3D12RootSignature*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> root_sig{};
    PsoSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS> ms{};
    PsoSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps{};
    PsoSubobject<D3D12_BLEND_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND> blend{};
    PsoSubobject<UINT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK> sample_mask{};
    PsoSubobject<D3D12_RASTERIZER_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER> rasterizer{};
    PsoSubobject<D3D12_DEPTH_STENCIL_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL> depth_stencil{};
    PsoSubobject<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> rtv_formats{};
    PsoSubobject<DXGI_FORMAT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT> dsv_format{};
    PsoSubobject<DXGI_SAMPLE_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC> sample_desc{};
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

struct MeshKey128 {
    std::uint64_t lo{0};
    std::uint64_t hi{0};
    [[nodiscard]] constexpr bool operator==(const MeshKey128&) const noexcept = default;
};

struct MeshKey128Hash {
    [[nodiscard]] std::size_t operator()(const MeshKey128& k) const noexcept {
        return static_cast<std::size_t>(k.lo ^ (k.hi * 0x9E37'79B9'7F4A'7C15ULL));
    }
};

[[nodiscard]] MeshKey128 hash_mesh_pipeline_desc(
    std::uint64_t rs_hash,
    const MeshPipelineDesc& d) noexcept {
    std::uint64_t lo = 14695981039346656037ULL;
    std::uint64_t hi = 0x9E37'79B9'7F4A'7C15ULL;
    auto feed = [&](const void* data, std::size_t len) noexcept {
        const auto* p = static_cast<const std::uint8_t*>(data);
        for (std::size_t i = 0; i < len; ++i) {
            lo ^= static_cast<std::uint64_t>(p[i]);
            lo *= 1099511628211ULL;
            hi ^= static_cast<std::uint64_t>(p[i]) + 0x9E37'79B9'7F4A'7C15ULL + (hi << 6u) + (hi >> 2u);
            hi *= 0xBF58'476D'1CE4'E5B9ULL;
        }
    };
    auto feed_pod = [&](const auto& v) noexcept { feed(&v, sizeof(v)); };

    feed_pod(rs_hash);
    const std::uint64_t as_sz = d.as_dxil.size();
    const std::uint64_t ms_sz = d.ms_dxil.size();
    const std::uint64_t ps_sz = d.ps_dxil.size();
    feed_pod(as_sz);
    if (as_sz > 0) feed(d.as_dxil.data(), as_sz);
    feed_pod(ms_sz);
    if (ms_sz > 0) feed(d.ms_dxil.data(), ms_sz);
    feed_pod(ps_sz);
    if (ps_sz > 0) feed(d.ps_dxil.data(), ps_sz);
    feed_pod(d.num_render_targets);
    feed_pod(d.rtv_formats);
    feed_pod(d.dsv_format);
    feed_pod(d.depth_enable);
    feed_pod(d.depth_write);
    feed_pod(d.depth_func);
    feed_pod(d.blend_enable);
    feed_pod(d.cull_mode);
    feed_pod(d.wireframe);
    if (lo == 0 && hi == 0) lo = 1ULL;
    return MeshKey128{lo, hi};
}

void set_debug_name_utf8(ID3D12Object* obj, std::string_view name) noexcept {
    if (obj == nullptr || name.empty()) {
        return;
    }
    try {
        const int needed = MultiByteToWideChar(
            CP_UTF8, 0, name.data(), static_cast<int>(name.size()), nullptr, 0);
        if (needed <= 0) {
            return;
        }
        std::wstring wide(static_cast<std::size_t>(needed), L'\0');
        (void)MultiByteToWideChar(
            CP_UTF8, 0, name.data(), static_cast<int>(name.size()), wide.data(), needed);
        (void)obj->SetName(wide.c_str());
    } catch (...) {
    }
}

void fill_common_mesh_state(
    const MeshPipelineDesc& d,
    D3D12_BLEND_DESC& blend,
    D3D12_RASTERIZER_DESC& rast,
    D3D12_DEPTH_STENCIL_DESC& ds,
    D3D12_RT_FORMAT_ARRAY& rtvs,
    DXGI_FORMAT& dsv_fmt) noexcept {
    blend = {};
    blend.AlphaToCoverageEnable = FALSE;
    blend.IndependentBlendEnable = FALSE;
    for (UINT i = 0; i < 8u; ++i) {
        auto& rt = blend.RenderTarget[i];
        rt.BlendEnable = d.blend_enable ? TRUE : FALSE;
        rt.LogicOpEnable = FALSE;
        rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
        rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }

    rast = {};
    rast.FillMode = d.wireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    rast.CullMode = static_cast<D3D12_CULL_MODE>(d.cull_mode);
    rast.FrontCounterClockwise = FALSE;
    rast.DepthClipEnable = TRUE;
    rast.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

    ds = {};
    ds.DepthEnable = d.depth_enable ? TRUE : FALSE;
    ds.DepthWriteMask = d.depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    ds.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(d.depth_func);
    ds.StencilEnable = FALSE;
    ds.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    ds.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;

    rtvs = {};
    rtvs.NumRenderTargets = d.num_render_targets;
    for (UINT i = 0; i < d.num_render_targets && i < 8u; ++i) {
        rtvs.RTFormats[i] = static_cast<DXGI_FORMAT>(d.rtv_formats[i]);
    }
    dsv_fmt = static_cast<DXGI_FORMAT>(d.dsv_format);
}

}  // namespace

struct AdvancedGraphicsManager::Impl {
    struct MeshPsoEntry {
        MeshPipelineHandle handle{};
        MeshKey128 key{};
        ComPtr<ID3D12PipelineState> pso{};
        ID3D12RootSignature* root_sig{nullptr};
    };

    struct FeedbackEntry {
        SamplerFeedbackInfo info{};
        ComPtr<ID3D12Resource> feedback_res{};
        ComPtr<ID3D12Resource> resolved_buf{};
    };

    D3d12DeviceContext& device;
    PipelineCache& pipeline_cache;
    GpuMemoryManager& gpu_memory;
    memory::RetirementManager& retirement;
    AdvancedGraphicsCapabilities caps{};

    mutable std::shared_mutex mesh_mutex{};
    std::unordered_map<std::uint64_t, MeshPsoEntry> mesh_psos{};
    std::unordered_map<MeshKey128, MeshPipelineHandle, MeshKey128Hash> mesh_key_map{};

    mutable std::mutex feedback_mutex{};
    std::unordered_map<std::uint64_t, FeedbackEntry> feedback_maps{};

    std::atomic<std::uint64_t> next_mesh_id{1};
    std::atomic<std::uint64_t> next_feedback_id{1};
    std::atomic<std::uint64_t> next_retire_key{1};
    std::atomic<std::uint64_t> mesh_hits{0};
    std::atomic<std::uint64_t> mesh_misses{0};
    std::atomic<std::uint64_t> vrs_images_created{0};
    std::atomic<std::uint64_t> feedback_created{0};
    std::atomic<std::uint64_t> feedback_resolves{0};
    std::atomic<std::uint64_t> feedback_unsupported{0};

    Impl(D3d12DeviceContext& dev, PipelineCache& pc, GpuMemoryManager& gm,
         memory::RetirementManager& ret, AdvancedGraphicsCapabilities c) noexcept
        : device(dev), pipeline_cache(pc), gpu_memory(gm), retirement(ret), caps(c) {}
};

void AdvancedGraphicsManager::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

AdvancedGraphicsManager::AdvancedGraphicsManager(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

AdvancedGraphicsManager::~AdvancedGraphicsManager() noexcept {
    shutdown();
}

AdvancedGraphicsCapabilities AdvancedGraphicsManager::probe_capabilities(
    const D3d12DeviceContext& device) noexcept {
    AdvancedGraphicsCapabilities c{};
    ID3D12Device* dev = device.native_device();
    if (dev == nullptr) {
        return c;
    }

    const auto& ac = device.capabilities();
    c.enhanced_barriers_supported = ac.enhanced_barriers_supported;
    c.mesh_shader_tier = ac.mesh_shader_tier;
    c.variable_shading_rate_tier = ac.variable_shading_rate_tier;
    c.shading_rate_image_tile_size = ac.shading_rate_image_tile_size;
    c.sampler_feedback_tier = ac.sampler_feedback_tier;

    // Live hardware fallback probe if AdapterCapabilities wasn't populated for any field.
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 opt6{};
    if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &opt6, sizeof(opt6)))) {
        if (opt6.VariableShadingRateTier == D3D12_VARIABLE_SHADING_RATE_TIER_1) {
            c.variable_shading_rate_tier = 1u;
        } else if (opt6.VariableShadingRateTier >= D3D12_VARIABLE_SHADING_RATE_TIER_2) {
            c.variable_shading_rate_tier = 2u;
        }
        c.shading_rate_image_tile_size = opt6.ShadingRateImageTileSize;
    }

    D3D12_FEATURE_DATA_D3D12_OPTIONS7 opt7{};
    if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &opt7, sizeof(opt7)))) {
        c.mesh_shader_tier = (opt7.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1) ? 10u : 0u;
        if (opt7.SamplerFeedbackTier == D3D12_SAMPLER_FEEDBACK_TIER_0_9) {
            c.sampler_feedback_tier = 90u;
        } else if (opt7.SamplerFeedbackTier >= D3D12_SAMPLER_FEEDBACK_TIER_1_0) {
            c.sampler_feedback_tier = 100u;
        } else {
            c.sampler_feedback_tier = 0u;
        }
    }

    return c;
}

core::Result<std::unique_ptr<AdvancedGraphicsManager>> AdvancedGraphicsManager::create(
    D3d12DeviceContext& device,
    PipelineCache& pipeline_cache,
    GpuMemoryManager& gpu_memory,
    memory::RetirementManager& retirement) noexcept {
    if (device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AdvancedGraphicsManager requires initialized D3d12DeviceContext"));
    }
    const auto caps = probe_capabilities(device);
    std::unique_ptr<Impl, ImplDeleter> impl(
        new (std::nothrow) Impl(device, pipeline_cache, gpu_memory, retirement, caps));
    if (!impl) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate AdvancedGraphicsManager::Impl"));
    }
    try {
        return std::unique_ptr<AdvancedGraphicsManager>(new AdvancedGraphicsManager(std::move(impl)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate AdvancedGraphicsManager"));
    }
}

const AdvancedGraphicsCapabilities& AdvancedGraphicsManager::capabilities() const noexcept {
    static const AdvancedGraphicsCapabilities kEmpty{};
    return impl_ ? impl_->caps : kEmpty;
}

PipelineCache& AdvancedGraphicsManager::pipeline_cache() noexcept {
    return impl_->pipeline_cache;
}

core::Status AdvancedGraphicsManager::validate_dispatch_mesh_args(
    std::uint32_t groups_x,
    std::uint32_t groups_y,
    std::uint32_t groups_z) noexcept {
    if (groups_x == 0u || groups_y == 0u || groups_z == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "DispatchMesh requires non-zero group counts"));
    }
    if (groups_x > 65535u || groups_y > 65535u || groups_z > 65535u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "DispatchMesh group dimension exceeds D3D12 65535 limit"));
    }
    const std::uint64_t total =
        static_cast<std::uint64_t>(groups_x) *
        static_cast<std::uint64_t>(groups_y) *
        static_cast<std::uint64_t>(groups_z);
    if (total > 4'194'304ULL) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "DispatchMesh total thread groups exceed D3D12 4,194,304 limit"));
    }
    return {};
}

core::Result<MeshPipelineHandle> AdvancedGraphicsManager::create_mesh_pipeline(
    const MeshPipelineDesc& desc) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AdvancedGraphicsManager is not initialized"));
    }
    if (impl_->caps.mesh_shader_tier == 0u) {
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
            core::ErrorCategory::UnsupportedFeature,
            "pz_graphics::AdvancedGraphicsManager",
            "host GPU does not support D3D12 Mesh Shaders (Tier 1)");
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "host GPU does not support D3D12 Mesh Shaders"));
    }
    if (desc.ms_dxil.empty() || desc.num_render_targets > 8u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "MeshPipelineDesc requires non-empty MS DXIL and <= 8 render targets"));
    }

    ID3D12RootSignature* rs = impl_->pipeline_cache.native_root_signature(desc.root_signature);
    if (rs == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "MeshPipelineDesc references invalid RootSignatureHandle"));
    }

    const std::uint64_t rs_hash = impl_->pipeline_cache.root_signature_layout_hash(desc.root_signature);
    const MeshKey128 key = hash_mesh_pipeline_desc(rs_hash, desc);
    {
        std::shared_lock lock(impl_->mesh_mutex);
        if (const auto it = impl_->mesh_key_map.find(key); it != impl_->mesh_key_map.end()) {
            impl_->mesh_hits.fetch_add(1, std::memory_order_relaxed);
            return it->second;
        }
    }

    // Compile Mesh PSO strictly outside mesh_mutex!
    impl_->mesh_misses.fetch_add(1, std::memory_order_relaxed);
    ComPtr<ID3D12Device2> dev2;
    if (FAILED(impl_->device.native_device()->QueryInterface(IID_PPV_ARGS(&dev2))) || !dev2) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "ID3D12Device2 unavailable for Mesh Pipeline State creation"));
    }

    ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = E_FAIL;
    if (!desc.as_dxil.empty()) {
        MeshPipelineStreamWithAs stream{};
        stream.root_sig.inner = rs;
        stream.as.inner = {desc.as_dxil.data(), desc.as_dxil.size()};
        stream.ms.inner = {desc.ms_dxil.data(), desc.ms_dxil.size()};
        stream.ps.inner = desc.ps_dxil.empty()
                              ? D3D12_SHADER_BYTECODE{nullptr, 0}
                              : D3D12_SHADER_BYTECODE{desc.ps_dxil.data(), desc.ps_dxil.size()};
        stream.sample_mask.inner = UINT_MAX;
        stream.sample_desc.inner = {1, 0};
        fill_common_mesh_state(
            desc, stream.blend.inner, stream.rasterizer.inner, stream.depth_stencil.inner,
            stream.rtv_formats.inner, stream.dsv_format.inner);

        D3D12_PIPELINE_STATE_STREAM_DESC sdesc{sizeof(stream), &stream};
        hr = dev2->CreatePipelineState(&sdesc, IID_PPV_ARGS(&pso));
    } else {
        MeshPipelineStreamNoAs stream{};
        stream.root_sig.inner = rs;
        stream.ms.inner = {desc.ms_dxil.data(), desc.ms_dxil.size()};
        stream.ps.inner = desc.ps_dxil.empty()
                              ? D3D12_SHADER_BYTECODE{nullptr, 0}
                              : D3D12_SHADER_BYTECODE{desc.ps_dxil.data(), desc.ps_dxil.size()};
        stream.sample_mask.inner = UINT_MAX;
        stream.sample_desc.inner = {1, 0};
        fill_common_mesh_state(
            desc, stream.blend.inner, stream.rasterizer.inner, stream.depth_stencil.inner,
            stream.rtv_formats.inner, stream.dsv_format.inner);

        D3D12_PIPELINE_STATE_STREAM_DESC sdesc{sizeof(stream), &stream};
        hr = dev2->CreatePipelineState(&sdesc, IID_PPV_ARGS(&pso));
    }

    if (FAILED(hr) || !pso) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Device2::CreatePipelineState (Mesh PSO) failed",
            static_cast<std::uint32_t>(hr)));
    }
    set_debug_name_utf8(pso.Get(), desc.debug_name);

    std::unique_lock lock(impl_->mesh_mutex);
    if (const auto it = impl_->mesh_key_map.find(key); it != impl_->mesh_key_map.end()) {
        return it->second;
    }
    const MeshPipelineHandle handle{impl_->next_mesh_id.fetch_add(1, std::memory_order_relaxed)};
    try {
        impl_->mesh_psos.emplace(handle.value(), Impl::MeshPsoEntry{handle, key, std::move(pso), rs});
        impl_->mesh_key_map.emplace(key, handle);
    } catch (...) {
        impl_->mesh_psos.erase(handle.value());
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to store MeshPipelineHandle in cache"));
    }
    return handle;
}

ID3D12PipelineState* AdvancedGraphicsManager::native_mesh_pipeline(MeshPipelineHandle h) const noexcept {
    if (!impl_ || !h.is_valid()) return nullptr;
    std::shared_lock lock(impl_->mesh_mutex);
    const auto it = impl_->mesh_psos.find(h.value());
    return (it != impl_->mesh_psos.end()) ? it->second.pso.Get() : nullptr;
}

ID3D12RootSignature* AdvancedGraphicsManager::native_mesh_root_signature(MeshPipelineHandle h) const noexcept {
    if (!impl_ || !h.is_valid()) return nullptr;
    std::shared_lock lock(impl_->mesh_mutex);
    const auto it = impl_->mesh_psos.find(h.value());
    return (it != impl_->mesh_psos.end()) ? it->second.root_sig : nullptr;
}

core::Status AdvancedGraphicsManager::retire_mesh_pipeline(
    MeshPipelineHandle h,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || !h.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid MeshPipelineHandle"));
    }
    ComPtr<ID3D12PipelineState> pso;
    {
        std::unique_lock lock(impl_->mesh_mutex);
        const auto it = impl_->mesh_psos.find(h.value());
        if (it == impl_->mesh_psos.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "unknown MeshPipelineHandle"));
        }
        impl_->mesh_key_map.erase(it->second.key);
        pso = std::move(it->second.pso);
        impl_->mesh_psos.erase(it);
    }
    ID3D12PipelineState* raw = pso.Detach();
    const std::uint64_t rkey =
        0x0A10000000000000ULL | impl_->next_retire_key.fetch_add(1, std::memory_order_relaxed);
    auto st = impl_->retirement.retire(rkey, deps, [raw]() noexcept {
        if (raw != nullptr) raw->Release();
    });
    if (!st.has_value()) {
        if (raw != nullptr) raw->Release();
        return std::unexpected(st.error());
    }
    return {};
}

core::Result<GpuResourceId> AdvancedGraphicsManager::create_vrs_shading_rate_image(
    std::uint32_t render_width,
    std::uint32_t render_height,
    std::uint32_t& out_tiles_x,
    std::uint32_t& out_tiles_y,
    std::string_view debug_name) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AdvancedGraphicsManager is not initialized"));
    }
    if (impl_->caps.variable_shading_rate_tier < 2u || impl_->caps.shading_rate_image_tile_size == 0u) {
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
            core::ErrorCategory::UnsupportedFeature,
            "pz_graphics::AdvancedGraphicsManager",
            "host GPU does not support Tier-2 Variable Rate Shading Image");
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "host GPU does not support Tier-2 Variable Rate Shading Image"));
    }
    if (render_width == 0u || render_height == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "VRS shading rate image requires non-zero render dimensions"));
    }

    const std::uint32_t tile = impl_->caps.shading_rate_image_tile_size;
    out_tiles_x = (render_width + tile - 1u) / tile;
    out_tiles_y = (render_height + tile - 1u) / tile;

    GpuTexture2DDesc td{};
    td.width = out_tiles_x;
    td.height = out_tiles_y;
    td.dxgi_format = static_cast<std::uint32_t>(DXGI_FORMAT_R8_UINT);
    td.allow_render_target = false;
    td.allow_depth_stencil = false;
    td.allow_uav = false;
    td.use_placed_suballocation = false;
    td.debug_name = debug_name.empty() ? std::string_view{"PZ_VrsShadingRateImage"} : debug_name;

    auto id_r = impl_->gpu_memory.create_texture_2d(td);
    if (id_r.has_value()) {
        impl_->vrs_images_created.fetch_add(1, std::memory_order_relaxed);
    }
    return id_r;
}

core::Result<SamplerFeedbackTextureId> AdvancedGraphicsManager::create_sampler_feedback_map(
    const SamplerFeedbackDesc& desc,
    ID3D12Resource* targeted_texture,
    DescriptorSystem& descriptors,
    CpuDescriptorHandle dst_uav_cpu) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AdvancedGraphicsManager is not initialized"));
    }
    if (impl_->caps.sampler_feedback_tier < 90u) {
        impl_->feedback_unsupported.fetch_add(1, std::memory_order_relaxed);
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
            core::ErrorCategory::UnsupportedFeature,
            "pz_graphics::AdvancedGraphicsManager",
            "host GPU driver reports SamplerFeedbackTier == 0 (unsupported; ADR-050)");
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "host GPU does not support D3D12 Sampler Feedback"));
    }
    if (targeted_texture == nullptr || desc.target_width == 0u || desc.target_height == 0u ||
        desc.mip_region_width == 0u || desc.mip_region_height == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid SamplerFeedbackDesc or targeted_texture"));
    }

    auto uav_cpu_r = descriptors.resolve_cpu_handle(dst_uav_cpu);
    if (!uav_cpu_r.has_value()) {
        return std::unexpected(uav_cpu_r.error());
    }

    ComPtr<ID3D12Device8> dev8;
    if (FAILED(impl_->device.native_device()->QueryInterface(IID_PPV_ARGS(&dev8))) || !dev8) {
        impl_->feedback_unsupported.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "ID3D12Device8 unavailable for Sampler Feedback"));
    }

    D3D12_RESOURCE_DESC1 fb_desc{};
    fb_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    fb_desc.Width = desc.target_width;
    fb_desc.Height = desc.target_height;
    fb_desc.DepthOrArraySize = 1;
    fb_desc.MipLevels = desc.target_mip_levels;
    fb_desc.Format = DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE;
    fb_desc.SampleDesc = {1, 0};
    fb_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    fb_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    fb_desc.SamplerFeedbackMipRegion = {desc.mip_region_width, desc.mip_region_height, 1u};

    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;

    ComPtr<ID3D12Resource> fb_res;
    HRESULT hr = dev8->CreateCommittedResource2(
        &hp,
        D3D12_HEAP_FLAG_NONE,
        &fb_desc,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        nullptr,
        nullptr,
        IID_PPV_ARGS(&fb_res));
    if (FAILED(hr) || !fb_res) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Device8::CreateCommittedResource2 (SamplerFeedback) failed",
            static_cast<std::uint32_t>(hr)));
    }
    set_debug_name_utf8(fb_res.Get(), desc.debug_name);

    const std::uint32_t res_w = (desc.target_width + desc.mip_region_width - 1u) / desc.mip_region_width;
    const std::uint32_t res_h = (desc.target_height + desc.mip_region_height - 1u) / desc.mip_region_height;
    const std::uint64_t row_pitch = (static_cast<std::uint64_t>(res_w) + 255ULL) & ~255ULL;
    const std::uint64_t res_bytes = (std::max<std::uint64_t>)(row_pitch * res_h, 256ULL);

    D3D12_RESOURCE_DESC rb_desc{};
    rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rb_desc.Width = res_bytes;
    rb_desc.Height = 1;
    rb_desc.DepthOrArraySize = 1;
    rb_desc.MipLevels = 1;
    rb_desc.Format = DXGI_FORMAT_UNKNOWN;
    rb_desc.SampleDesc = {1, 0};
    rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rb_desc.Flags = D3D12_RESOURCE_FLAG_NONE;

    D3D12_HEAP_PROPERTIES rb_hp{};
    rb_hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    ComPtr<ID3D12Resource> resolved_buf;
    hr = impl_->device.native_device()->CreateCommittedResource(
        &rb_hp,
        D3D12_HEAP_FLAG_NONE,
        &rb_desc,
        D3D12_RESOURCE_STATE_RESOLVE_DEST,
        nullptr,
        IID_PPV_ARGS(&resolved_buf));
    if (FAILED(hr) || !resolved_buf) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "CreateCommittedResource (SamplerFeedback resolve dest) failed",
            static_cast<std::uint32_t>(hr)));
    }

    dev8->CreateSamplerFeedbackUnorderedAccessView(targeted_texture, fb_res.Get(), *uav_cpu_r);

    const SamplerFeedbackTextureId id{impl_->next_feedback_id.fetch_add(1, std::memory_order_relaxed)};
    SamplerFeedbackInfo info{
        .id = id,
        .feedback_resource = fb_res.Get(),
        .resolved_buffer = resolved_buf.Get(),
        .resolved_width = res_w,
        .resolved_height = res_h,
        .resolved_bytes = res_bytes,
    };

    {
        std::lock_guard lock(impl_->feedback_mutex);
        try {
            impl_->feedback_maps.emplace(
                id.value(), Impl::FeedbackEntry{info, std::move(fb_res), std::move(resolved_buf)});
        } catch (...) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory,
                "failed to register SamplerFeedbackTextureId"));
        }
    }
    impl_->feedback_created.fetch_add(1, std::memory_order_relaxed);
    return id;
}

core::Status AdvancedGraphicsManager::record_resolve_sampler_feedback(
    SamplerFeedbackTextureId id,
    ICommandRecorder& recorder) noexcept {
    if (!impl_ || !id.is_valid() || recorder.native_command_list() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid arguments for record_resolve_sampler_feedback"));
    }

    ComPtr<ID3D12Resource> fb_res;
    ComPtr<ID3D12Resource> res_buf;
    {
        std::lock_guard lock(impl_->feedback_mutex);
        const auto it = impl_->feedback_maps.find(id.value());
        if (it == impl_->feedback_maps.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "unknown SamplerFeedbackTextureId"));
        }
        fb_res = it->second.feedback_res;
        res_buf = it->second.resolved_buf;
    }

    ComPtr<ID3D12GraphicsCommandList1> cmd1;
    if (FAILED(recorder.native_command_list()->QueryInterface(IID_PPV_ARGS(&cmd1))) || !cmd1) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "ID3D12GraphicsCommandList1 unavailable for ResolveSubresourceRegion"));
    }

    recorder.transition_resource(
        fb_res.Get(),
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    recorder.flush_barriers();

    cmd1->ResolveSubresourceRegion(
        res_buf.Get(),
        0u,
        0u,
        0u,
        fb_res.Get(),
        0u,
        nullptr,
        DXGI_FORMAT_R8_UINT,
        D3D12_RESOLVE_MODE_DECODE_SAMPLER_FEEDBACK);

    recorder.transition_resource(
        fb_res.Get(),
        D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    impl_->feedback_resolves.fetch_add(1, std::memory_order_relaxed);
    return {};
}

core::Result<SamplerFeedbackInfo> AdvancedGraphicsManager::query_sampler_feedback(
    SamplerFeedbackTextureId id) const noexcept {
    if (!impl_ || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid SamplerFeedbackTextureId"));
    }
    std::lock_guard lock(impl_->feedback_mutex);
    const auto it = impl_->feedback_maps.find(id.value());
    if (it == impl_->feedback_maps.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "unknown SamplerFeedbackTextureId"));
    }
    return it->second.info;
}

core::Status AdvancedGraphicsManager::retire_sampler_feedback_map(
    SamplerFeedbackTextureId id,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || !id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid SamplerFeedbackTextureId"));
    }
    ComPtr<ID3D12Resource> fb_res;
    ComPtr<ID3D12Resource> res_buf;
    {
        std::lock_guard lock(impl_->feedback_mutex);
        const auto it = impl_->feedback_maps.find(id.value());
        if (it == impl_->feedback_maps.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "unknown SamplerFeedbackTextureId"));
        }
        fb_res = std::move(it->second.feedback_res);
        res_buf = std::move(it->second.resolved_buf);
        impl_->feedback_maps.erase(it);
    }

    ID3D12Resource* raw_fb = fb_res.Detach();
    ID3D12Resource* raw_rb = res_buf.Detach();
    const std::uint64_t rkey =
        0x0A20000000000000ULL | impl_->next_retire_key.fetch_add(1, std::memory_order_relaxed);
    auto st = impl_->retirement.retire(rkey, deps, [raw_fb, raw_rb]() noexcept {
        if (raw_fb != nullptr) raw_fb->Release();
        if (raw_rb != nullptr) raw_rb->Release();
    });
    if (!st.has_value()) {
        if (raw_fb != nullptr) raw_fb->Release();
        if (raw_rb != nullptr) raw_rb->Release();
        return std::unexpected(st.error());
    }
    return {};
}

AdvancedGraphicsMetrics AdvancedGraphicsManager::metrics() const noexcept {
    AdvancedGraphicsMetrics m{};
    if (!impl_) return m;
    {
        std::shared_lock lock(impl_->mesh_mutex);
        m.mesh_pso_count = impl_->mesh_psos.size();
    }
    m.mesh_pso_cache_hits = impl_->mesh_hits.load(std::memory_order_relaxed);
    m.mesh_pso_cache_misses = impl_->mesh_misses.load(std::memory_order_relaxed);
    m.vrs_images_created = impl_->vrs_images_created.load(std::memory_order_relaxed);
    m.sampler_feedback_maps_created = impl_->feedback_created.load(std::memory_order_relaxed);
    m.sampler_feedback_resolves = impl_->feedback_resolves.load(std::memory_order_relaxed);
    m.sampler_feedback_unsupported_rejections = impl_->feedback_unsupported.load(std::memory_order_relaxed);
    return m;
}

void AdvancedGraphicsManager::shutdown() noexcept {
    if (!impl_) return;
    {
        std::unique_lock lock(impl_->mesh_mutex);
        impl_->mesh_psos.clear();
        impl_->mesh_key_map.clear();
    }
    {
        std::lock_guard lock(impl_->feedback_mutex);
        impl_->feedback_maps.clear();
    }
}

}  // namespace pz::graphics
