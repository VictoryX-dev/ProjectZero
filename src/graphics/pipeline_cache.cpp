// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/pipeline_cache.hpp"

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
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/time.hpp"

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;

constexpr char kCacheEnvelopeMagic[8] = {'P', 'Z', 'P', 'C', 'L', 'I', 'B', '1'};
constexpr std::uint32_t kCacheEnvelopeVersion = 1u;

struct CacheBlobEnvelopeHeader {
    char magic[8]{};
    std::uint32_t envelope_version{kCacheEnvelopeVersion};
    std::uint32_t arch_bits{64u};
    std::uint32_t vendor_id{0};
    std::uint32_t device_id{0};
    std::uint32_t subsys_id{0};
    std::uint32_t revision{0};
    std::uint64_t driver_version{0};
    std::uint32_t payload_kind{1u};  // 1 = ID3D12PipelineLibrary1 serialized blob
    std::uint32_t reserved{0};
    std::uint64_t payload_bytes{0};
    std::uint64_t payload_fnv1a64{0};
};

[[nodiscard]] std::uint64_t fnv1a64(std::span<const std::byte> data, std::uint64_t seed = 14695981039346656037ULL) noexcept {
    std::uint64_t h = seed;
    for (const std::byte b : data) {
        h ^= static_cast<std::uint64_t>(b);
        h *= 1099511628211ULL;
    }
    return h;
}

struct DualHash128 {
    std::uint64_t lo{14695981039346656037ULL};
    std::uint64_t hi{0x9E37'79B9'7F4A'7C15ULL};

    void feed_bytes(const void* data, std::size_t len) noexcept {
        const auto* p = static_cast<const std::uint8_t*>(data);
        for (std::size_t i = 0; i < len; ++i) {
            lo ^= static_cast<std::uint64_t>(p[i]);
            lo *= 1099511628211ULL;
            hi ^= static_cast<std::uint64_t>(p[i]) + 0x9E37'79B9'7F4A'7C15ULL + (hi << 6u) + (hi >> 2u);
            hi *= 0xBF58'476D'1CE4'E5B9ULL;
        }
    }

    template <typename T>
    void feed_pod(const T& val) noexcept {
        feed_bytes(&val, sizeof(T));
    }

    void feed_string(std::string_view s) noexcept {
        const std::uint64_t len = s.size();
        feed_pod(len);
        if (len > 0) {
            feed_bytes(s.data(), s.size());
        }
    }

    [[nodiscard]] PipelineCacheKey finalize() const noexcept {
        PipelineCacheKey k{lo, hi};
        if (!k.is_valid()) {
            k.lo = 1ULL;
        }
        return k;
    }
};

struct PipelineCacheKeyHash {
    [[nodiscard]] std::size_t operator()(const PipelineCacheKey& k) const noexcept {
        return static_cast<std::size_t>(k.lo ^ (k.hi * 0x9E37'79B9'7F4A'7C15ULL));
    }
};

[[nodiscard]] std::wstring make_pipeline_library_name(const PipelineCacheKey& k) {
    wchar_t buf[48]{};
    (void)swprintf_s(
        buf,
        L"PZ_%016llX_%016llX",
        static_cast<unsigned long long>(k.hi),
        static_cast<unsigned long long>(k.lo));
    return std::wstring(buf);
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

[[nodiscard]] std::uint64_t query_adapter_driver_version(IDXGIAdapter3* adapter) noexcept {
    if (adapter == nullptr) {
        return 0;
    }
    LARGE_INTEGER umd{};
    if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd))) {
        return static_cast<std::uint64_t>(umd.QuadPart);
    }
    return 0;
}

[[nodiscard]] D3D12_SHADER_VISIBILITY to_d3d_visibility(ShaderVisibility v) noexcept {
    switch (v) {
        case ShaderVisibility::All:
            return D3D12_SHADER_VISIBILITY_ALL;
        case ShaderVisibility::Vertex:
            return D3D12_SHADER_VISIBILITY_VERTEX;
        case ShaderVisibility::Pixel:
            return D3D12_SHADER_VISIBILITY_PIXEL;
    }
    return D3D12_SHADER_VISIBILITY_ALL;
}

[[nodiscard]] std::uint64_t hash_root_signature_desc(const RootSignatureDesc& desc) noexcept {
    DualHash128 h{};
    h.feed_pod(desc.allow_input_assembler);
    h.feed_pod(desc.cbv_srv_uav_heap_directly_indexed);
    h.feed_pod(desc.sampler_heap_directly_indexed);
    const std::uint64_t pc = desc.params.size();
    h.feed_pod(pc);
    for (const auto& p : desc.params) {
        h.feed_pod(p.kind);
        h.feed_pod(p.shader_register);
        h.feed_pod(p.register_space);
        h.feed_pod(p.count);
        h.feed_pod(p.visibility);
        h.feed_pod(p.unbounded_descriptor_table);
        h.feed_pod(p.volatile_descriptors);
    }
    const std::uint64_t sc = desc.static_samplers.size();
    h.feed_pod(sc);
    for (const auto& s : desc.static_samplers) {
        h.feed_pod(s.shader_register);
        h.feed_pod(s.register_space);
        h.feed_pod(s.linear_filter);
        h.feed_pod(s.anisotropic);
        h.feed_pod(s.max_anisotropy);
        h.feed_pod(s.clamp_address);
        h.feed_pod(s.visibility);
    }
    const PipelineCacheKey k = h.finalize();
    return k.lo ^ (k.hi * 0xBF58'476D'1CE4'E5B9ULL);
}

struct OwnedGraphicsDesc {
    RootSignatureHandle root_signature{};
    std::vector<std::byte> vs_dxil{};
    std::vector<std::byte> ps_dxil{};
    std::vector<InputElementDesc> input_layout{};
    std::array<std::uint32_t, 8> rtv_formats{};
    std::uint32_t num_render_targets{1};
    std::uint32_t dsv_format{0};
    bool depth_enable{false};
    bool depth_write{true};
    bool blend_enable{false};
    std::uint32_t cull_mode{3};
    bool wireframe{false};
    std::uint32_t primitive_topology_type{3};
    std::string debug_name{};
    CompareFunc depth_func{CompareFunc::Less};
    bool stencil_enable{false};
    std::uint8_t stencil_read_mask{0xFFu};
    std::uint8_t stencil_write_mask{0xFFu};
    StencilFaceDesc front_stencil{};
    StencilFaceDesc back_stencil{};
    bool independent_blend_enable{false};
    std::array<RenderTargetBlendDesc, 8> rt_blends{};
    bool front_counter_clockwise{false};
    std::int32_t depth_bias{0};
    float slope_scaled_depth_bias{0.0f};
    float depth_bias_clamp{0.0f};

    [[nodiscard]] GraphicsPipelineDesc as_view() const noexcept {
        return GraphicsPipelineDesc{
            .kind = PipelineKind::Graphics,
            .root_signature = root_signature,
            .vs_dxil = vs_dxil,
            .ps_dxil = ps_dxil,
            .input_layout = input_layout,
            .rtv_formats = rtv_formats,
            .num_render_targets = num_render_targets,
            .dsv_format = dsv_format,
            .depth_enable = depth_enable,
            .depth_write = depth_write,
            .blend_enable = blend_enable,
            .cull_mode = cull_mode,
            .wireframe = wireframe,
            .primitive_topology_type = primitive_topology_type,
            .debug_name = debug_name,
            .depth_func = depth_func,
            .stencil_enable = stencil_enable,
            .stencil_read_mask = stencil_read_mask,
            .stencil_write_mask = stencil_write_mask,
            .front_stencil = front_stencil,
            .back_stencil = back_stencil,
            .independent_blend_enable = independent_blend_enable,
            .rt_blends = rt_blends,
            .front_counter_clockwise = front_counter_clockwise,
            .depth_bias = depth_bias,
            .slope_scaled_depth_bias = slope_scaled_depth_bias,
            .depth_bias_clamp = depth_bias_clamp,
        };
    }
};

struct OwnedComputeDesc {
    RootSignatureHandle root_signature{};
    std::vector<std::byte> cs_dxil{};
    std::string debug_name{};

    [[nodiscard]] ComputePipelineDesc as_view() const noexcept {
        return ComputePipelineDesc{
            .kind = PipelineKind::Compute,
            .root_signature = root_signature,
            .cs_dxil = cs_dxil,
            .debug_name = debug_name,
        };
    }
};

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct PipelineCache::Impl {
    struct RootSigRecord {
        RootSignatureHandle handle{};
        ComPtr<ID3D12RootSignature> root_sig{};
        std::uint64_t layout_hash{0};
    };

    struct PipelineRecord {
        PipelineHandle handle{};
        PipelineCacheKey key{};
        PipelineKind kind{PipelineKind::Graphics};
        RootSignatureHandle root_sig_handle{};
        ComPtr<ID3D12PipelineState> pso{};
    };

    struct AsyncJob {
        std::uint64_t id{0};
        PipelineKind kind{PipelineKind::Graphics};
        OwnedGraphicsDesc graphics_desc{};
        OwnedComputeDesc compute_desc{};
        AsyncCompileStatus status{AsyncCompileStatus::Pending};
        PipelineHandle result_handle{};
    };

    D3d12DeviceContext& device;
    memory::RetirementManager& retirement;
    std::uint64_t driver_version{0};

    // Concurrent read-mostly lookup lock (ADR-028).
    mutable memory::ContentionSharedMutex mutex{};
    std::unordered_map<std::uint64_t, RootSigRecord> root_sigs{};
    std::unordered_map<std::uint64_t, PipelineRecord> pipelines{};
    std::unordered_map<PipelineCacheKey, PipelineHandle, PipelineCacheKeyHash> key_to_handle{};
    std::vector<ComPtr<ID3D12PipelineState>> parked_psos_until_shutdown{};
    std::vector<ComPtr<ID3D12RootSignature>> parked_rs_until_shutdown{};

    // ID3D12PipelineLibrary1 + backing memory that MUST outlive pipeline_lib!
    mutable std::mutex library_mutex{};
    ComPtr<ID3D12Device1> device1{};
    ComPtr<ID3D12PipelineLibrary1> pipeline_lib{};
    std::vector<std::byte> loaded_library_backing_{};

    // Background async PSO worker pool (bounded completed-job history for endurance safety)
    static constexpr std::size_t kMaxRetainedAsyncJobs = 256;
    std::mutex async_mutex{};
    std::condition_variable async_cv{};
    std::deque<std::uint64_t> async_queue{};
    std::deque<std::uint64_t> completed_job_order{};
    std::unordered_map<std::uint64_t, AsyncJob> async_jobs{};
    std::vector<std::thread> workers{};
    bool stop_workers{false};

    std::atomic<std::uint64_t> next_rs_id{1};
    std::atomic<std::uint64_t> next_pso_id{1};
    std::atomic<std::uint64_t> next_job_id{1};
    std::atomic<std::uint64_t> next_retire_key{1};
    std::atomic<std::uint64_t> cache_hits{0};
    std::atomic<std::uint64_t> cache_misses{0};
    std::atomic<std::uint64_t> async_submitted{0};
    std::atomic<std::uint64_t> async_completed{0};
    std::atomic<std::uint64_t> async_pending{0};
    std::atomic<std::uint64_t> fallback_substitutions{0};
    std::atomic<std::uint8_t> fallback_policy_val{
        static_cast<std::uint8_t>(PipelineFallbackPolicy::StrictExactOnly)};
    std::atomic<std::uint64_t> total_compile_ns{0};
    std::atomic<std::uint64_t> disk_loads{0};
    std::atomic<std::uint64_t> disk_rejections{0};

    // Bounded compile latency ring buffer for exact p50/p95/p99/max telemetry (M7).
    static constexpr std::size_t kCompileSampleCapacity = 1024u;
    mutable std::mutex compile_stats_mutex{};
    std::array<std::uint64_t, kCompileSampleCapacity> compile_samples{};
    std::size_t compile_sample_count{0};
    std::size_t compile_sample_cursor{0};
    std::uint64_t compile_max_ns{0};

    void record_compile_latency(std::uint64_t duration_ns) noexcept {
        total_compile_ns.fetch_add(duration_ns, std::memory_order_relaxed);
        std::scoped_lock lock{compile_stats_mutex};
        compile_samples[compile_sample_cursor] = duration_ns;
        compile_sample_cursor = (compile_sample_cursor + 1u) % kCompileSampleCapacity;
        if (compile_sample_count < kCompileSampleCapacity) {
            ++compile_sample_count;
        }
        if (duration_ns > compile_max_ns) {
            compile_max_ns = duration_ns;
        }
    }

    Impl(D3d12DeviceContext& dev, memory::RetirementManager& ret) noexcept
        : device(dev),
          retirement(ret),
          driver_version(query_adapter_driver_version(dev.native_adapter())) {}

    ~Impl() noexcept {
        shutdown_internal();
    }

    [[nodiscard]] core::Result<PipelineCacheKey> compute_graphics_key_internal(
        const GraphicsPipelineDesc& desc) const noexcept {
        if (desc.kind == PipelineKind::RaytracingUnsupportedInM6) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "Raytracing pipelines are deferred to Milestone 10 (ADR-027)"));
        }
        std::uint64_t rs_hash = 0;
        {
            std::shared_lock lock{mutex};
            const auto it = root_sigs.find(desc.root_signature.value());
            if (it == root_sigs.end()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "invalid root_signature handle"));
            }
            rs_hash = it->second.layout_hash;
        }
        DualHash128 h{};
        const std::uint8_t tag = 'G';
        h.feed_pod(tag);
        h.feed_pod(rs_hash);
        const std::uint64_t vs_sz = desc.vs_dxil.size();
        const std::uint64_t ps_sz = desc.ps_dxil.size();
        h.feed_pod(vs_sz);
        if (vs_sz > 0) {
            h.feed_bytes(desc.vs_dxil.data(), desc.vs_dxil.size());
        }
        h.feed_pod(ps_sz);
        if (ps_sz > 0) {
            h.feed_bytes(desc.ps_dxil.data(), desc.ps_dxil.size());
        }
        const std::uint64_t il_cnt = desc.input_layout.size();
        h.feed_pod(il_cnt);
        for (const auto& el : desc.input_layout) {
            h.feed_string(el.semantic_name);
            h.feed_pod(el.semantic_index);
            h.feed_pod(el.dxgi_format);
            h.feed_pod(el.input_slot);
            h.feed_pod(el.aligned_byte_offset);
            h.feed_pod(el.per_instance);
            h.feed_pod(el.instance_step_rate);
        }
        h.feed_pod(desc.num_render_targets);
        h.feed_pod(desc.rtv_formats);
        h.feed_pod(desc.dsv_format);
        h.feed_pod(desc.depth_enable);
        h.feed_pod(desc.depth_write);
        h.feed_pod(desc.blend_enable);
        h.feed_pod(desc.cull_mode);
        h.feed_pod(desc.wireframe);
        h.feed_pod(desc.primitive_topology_type);
        // Milestone 8 full multi-pass render state key fields (ADR-038)
        h.feed_pod(desc.depth_func);
        h.feed_pod(desc.stencil_enable);
        h.feed_pod(desc.stencil_read_mask);
        h.feed_pod(desc.stencil_write_mask);
        h.feed_pod(desc.front_stencil);
        h.feed_pod(desc.back_stencil);
        h.feed_pod(desc.independent_blend_enable);
        h.feed_pod(desc.rt_blends);
        h.feed_pod(desc.front_counter_clockwise);
        h.feed_pod(desc.depth_bias);
        h.feed_pod(desc.slope_scaled_depth_bias);
        h.feed_pod(desc.depth_bias_clamp);
        return h.finalize();
    }

    [[nodiscard]] core::Result<PipelineCacheKey> compute_compute_key_internal(
        const ComputePipelineDesc& desc) const noexcept {
        if (desc.kind == PipelineKind::RaytracingUnsupportedInM6) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "Raytracing pipelines are deferred to Milestone 10 (ADR-027)"));
        }
        std::uint64_t rs_hash = 0;
        {
            std::shared_lock lock{mutex};
            const auto it = root_sigs.find(desc.root_signature.value());
            if (it == root_sigs.end()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "invalid root_signature handle"));
            }
            rs_hash = it->second.layout_hash;
        }
        DualHash128 h{};
        const std::uint8_t tag = 'C';
        h.feed_pod(tag);
        h.feed_pod(rs_hash);
        const std::uint64_t cs_sz = desc.cs_dxil.size();
        h.feed_pod(cs_sz);
        if (cs_sz > 0) {
            h.feed_bytes(desc.cs_dxil.data(), desc.cs_dxil.size());
        }
        return h.finalize();
    }

    [[nodiscard]] core::Result<PipelineHandle> compile_or_lookup_graphics(
        const GraphicsPipelineDesc& desc) noexcept {
        if (desc.kind == PipelineKind::RaytracingUnsupportedInM6) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "Raytracing pipelines are deferred to Milestone 10 (ADR-027)"));
        }
        if (desc.vs_dxil.empty() || desc.ps_dxil.empty() || desc.num_render_targets > 8u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "graphics pipeline requires non-empty VS/PS DXIL and <= 8 RTVs"));
        }

        const auto key_res = compute_graphics_key_internal(desc);
        if (!key_res.has_value()) {
            return std::unexpected(key_res.error());
        }
        const PipelineCacheKey key = key_res.value();

        ComPtr<ID3D12RootSignature> rs_com{};
        {
            std::shared_lock lock{mutex};
            if (const auto hit = key_to_handle.find(key); hit != key_to_handle.end()) {
                cache_hits.fetch_add(1, std::memory_order_relaxed);
                return hit->second;
            }
            const auto rs_it = root_sigs.find(desc.root_signature.value());
            if (rs_it == root_sigs.end()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "invalid root_signature handle"));
            }
            rs_com = rs_it->second.root_sig;
        }

        cache_misses.fetch_add(1, std::memory_order_relaxed);
        const core::Timestamp t0 = core::MonotonicClock::now();

        std::vector<D3D12_INPUT_ELEMENT_DESC> d3d_elements{};
        try {
            d3d_elements.reserve(desc.input_layout.size());
            for (const auto& el : desc.input_layout) {
                D3D12_INPUT_ELEMENT_DESC d{};
                d.SemanticName = el.semantic_name.c_str();
                d.SemanticIndex = el.semantic_index;
                d.Format = static_cast<DXGI_FORMAT>(el.dxgi_format);
                d.InputSlot = el.input_slot;
                d.AlignedByteOffset = el.aligned_byte_offset;
                d.InputSlotClass = el.per_instance
                                       ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA
                                       : D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
                d.InstanceDataStepRate = el.per_instance ? el.instance_step_rate : 0u;
                d3d_elements.push_back(d);
            }
        } catch (const std::bad_alloc&) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to allocate D3D12 input layout"));
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
        pso_desc.pRootSignature = rs_com.Get();
        pso_desc.VS = {desc.vs_dxil.data(), desc.vs_dxil.size()};
        pso_desc.PS = {desc.ps_dxil.data(), desc.ps_dxil.size()};
        pso_desc.BlendState.AlphaToCoverageEnable = FALSE;
        pso_desc.BlendState.IndependentBlendEnable = desc.independent_blend_enable ? TRUE : FALSE;
        const bool any_custom_rt_blend = [&]() noexcept {
            for (const auto& rb : desc.rt_blends) {
                if (rb.blend_enable || rb.write_mask != 0x0Fu ||
                    rb.src_blend != BlendFactor::One || rb.dst_blend != BlendFactor::Zero ||
                    rb.blend_op != BlendOp::Add || rb.src_blend_alpha != BlendFactor::One ||
                    rb.dst_blend_alpha != BlendFactor::Zero || rb.blend_op_alpha != BlendOp::Add) {
                    return true;
                }
            }
            return false;
        }();
        for (UINT i = 0; i < 8; ++i) {
            auto& rt = pso_desc.BlendState.RenderTarget[i];
            rt.LogicOpEnable = FALSE;
            if (desc.independent_blend_enable || any_custom_rt_blend) {
                const auto& src_rt = desc.independent_blend_enable ? desc.rt_blends[i] : desc.rt_blends[0];
                rt.BlendEnable = src_rt.blend_enable ? TRUE : FALSE;
                rt.SrcBlend = static_cast<D3D12_BLEND>(src_rt.src_blend);
                rt.DestBlend = static_cast<D3D12_BLEND>(src_rt.dst_blend);
                rt.BlendOp = static_cast<D3D12_BLEND_OP>(src_rt.blend_op);
                rt.SrcBlendAlpha = static_cast<D3D12_BLEND>(src_rt.src_blend_alpha);
                rt.DestBlendAlpha = static_cast<D3D12_BLEND>(src_rt.dst_blend_alpha);
                rt.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(src_rt.blend_op_alpha);
                rt.RenderTargetWriteMask = src_rt.write_mask;
            } else {
                // Backward-compatible M6/M7 default alpha blend when legacy blend_enable == true
                rt.BlendEnable = desc.blend_enable ? TRUE : FALSE;
                rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
                rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
                rt.BlendOp = D3D12_BLEND_OP_ADD;
                rt.SrcBlendAlpha = D3D12_BLEND_ONE;
                rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
                rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            }
        }
        pso_desc.SampleMask = UINT_MAX;
        pso_desc.RasterizerState.FillMode =
            desc.wireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
        pso_desc.RasterizerState.CullMode = static_cast<D3D12_CULL_MODE>(desc.cull_mode);
        pso_desc.RasterizerState.FrontCounterClockwise = desc.front_counter_clockwise ? TRUE : FALSE;
        pso_desc.RasterizerState.DepthBias = desc.depth_bias;
        pso_desc.RasterizerState.DepthBiasClamp = desc.depth_bias_clamp;
        pso_desc.RasterizerState.SlopeScaledDepthBias = desc.slope_scaled_depth_bias;
        pso_desc.RasterizerState.DepthClipEnable = TRUE;
        pso_desc.RasterizerState.MultisampleEnable = FALSE;
        pso_desc.RasterizerState.AntialiasedLineEnable = FALSE;
        pso_desc.RasterizerState.ForcedSampleCount = 0;
        pso_desc.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

        pso_desc.DepthStencilState.DepthEnable = desc.depth_enable ? TRUE : FALSE;
        pso_desc.DepthStencilState.DepthWriteMask =
            desc.depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        pso_desc.DepthStencilState.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(desc.depth_func);
        pso_desc.DepthStencilState.StencilEnable = desc.stencil_enable ? TRUE : FALSE;
        pso_desc.DepthStencilState.StencilReadMask = desc.stencil_read_mask;
        pso_desc.DepthStencilState.StencilWriteMask = desc.stencil_write_mask;
        auto to_d3d_stencil = [](const StencilFaceDesc& f) noexcept {
            D3D12_DEPTH_STENCILOP_DESC d{};
            d.StencilFailOp = static_cast<D3D12_STENCIL_OP>(f.fail_op);
            d.StencilDepthFailOp = static_cast<D3D12_STENCIL_OP>(f.depth_fail_op);
            d.StencilPassOp = static_cast<D3D12_STENCIL_OP>(f.pass_op);
            d.StencilFunc = static_cast<D3D12_COMPARISON_FUNC>(f.func);
            return d;
        };
        pso_desc.DepthStencilState.FrontFace = to_d3d_stencil(desc.front_stencil);
        pso_desc.DepthStencilState.BackFace = to_d3d_stencil(desc.back_stencil);

        pso_desc.InputLayout = {
            d3d_elements.empty() ? nullptr : d3d_elements.data(),
            static_cast<UINT>(d3d_elements.size()),
        };
        pso_desc.PrimitiveTopologyType =
            static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(desc.primitive_topology_type);
        pso_desc.NumRenderTargets = desc.num_render_targets;
        for (UINT i = 0; i < desc.num_render_targets; ++i) {
            pso_desc.RTVFormats[i] = static_cast<DXGI_FORMAT>(desc.rtv_formats[i]);
        }
        pso_desc.DSVFormat = static_cast<DXGI_FORMAT>(desc.dsv_format);
        pso_desc.SampleDesc = {1, 0};

        ComPtr<ID3D12PipelineState> pso{};
        std::wstring lib_name{};
        try {
            lib_name = make_pipeline_library_name(key);
        } catch (...) {
        }

        // Try ID3D12PipelineLibrary1 first if active!
        bool loaded_from_lib = false;
        if (!lib_name.empty()) {
            std::unique_lock lib_lock{library_mutex};
            if (pipeline_lib) {
                if (SUCCEEDED(pipeline_lib->LoadGraphicsPipeline(
                        lib_name.c_str(), &pso_desc, IID_PPV_ARGS(&pso)))) {
                    loaded_from_lib = true;
                }
            }
        }

        if (!loaded_from_lib) {
            const HRESULT hr =
                device.native_device()->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso));
            if (FAILED(hr)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PlatformWin32,
                    "CreateGraphicsPipelineState failed",
                    static_cast<std::uint32_t>(hr)));
            }
            if (!lib_name.empty()) {
                std::unique_lock lib_lock{library_mutex};
                if (pipeline_lib) {
                    (void)pipeline_lib->StorePipeline(lib_name.c_str(), pso.Get());
                }
            }
        }

        set_debug_name_utf8(pso.Get(), desc.debug_name);
        const core::Duration compile_dur = core::elapsed_between(t0, core::MonotonicClock::now());
        record_compile_latency(compile_dur.nanoseconds);

        ComPtr<ID3D12PipelineState> discarded{};
        PipelineHandle result_handle{};
        {
            std::unique_lock lock{mutex};
            if (const auto existing = key_to_handle.find(key); existing != key_to_handle.end()) {
                discarded = std::move(pso);
                result_handle = existing->second;
            } else {
                const PipelineHandle h{next_pso_id.fetch_add(1, std::memory_order_relaxed)};
                try {
                    pipelines.emplace(
                        h.value(),
                        PipelineRecord{
                            .handle = h,
                            .key = key,
                            .kind = PipelineKind::Graphics,
                            .root_sig_handle = desc.root_signature,
                            .pso = std::move(pso),
                        });
                    key_to_handle.emplace(key, h);
                    result_handle = h;
                } catch (const std::bad_alloc&) {
                    pipelines.erase(h.value());
                    discarded = std::move(pso);
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfMemory, "failed to insert graphics PSO into cache"));
                }
            }
        }
        discarded.Reset();
        return result_handle;
    }

    [[nodiscard]] core::Result<PipelineHandle> compile_or_lookup_compute(
        const ComputePipelineDesc& desc) noexcept {
        if (desc.kind == PipelineKind::RaytracingUnsupportedInM6) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "Raytracing pipelines are deferred to Milestone 10 (ADR-027)"));
        }
        if (desc.cs_dxil.empty()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "compute pipeline requires non-empty CS DXIL"));
        }

        const auto key_res = compute_compute_key_internal(desc);
        if (!key_res.has_value()) {
            return std::unexpected(key_res.error());
        }
        const PipelineCacheKey key = key_res.value();

        ComPtr<ID3D12RootSignature> rs_com{};
        {
            std::shared_lock lock{mutex};
            if (const auto hit = key_to_handle.find(key); hit != key_to_handle.end()) {
                cache_hits.fetch_add(1, std::memory_order_relaxed);
                return hit->second;
            }
            const auto rs_it = root_sigs.find(desc.root_signature.value());
            if (rs_it == root_sigs.end()) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument, "invalid root_signature handle"));
            }
            rs_com = rs_it->second.root_sig;
        }

        cache_misses.fetch_add(1, std::memory_order_relaxed);
        const core::Timestamp t0 = core::MonotonicClock::now();

        D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
        pso_desc.pRootSignature = rs_com.Get();
        pso_desc.CS = {desc.cs_dxil.data(), desc.cs_dxil.size()};

        ComPtr<ID3D12PipelineState> pso{};
        std::wstring lib_name{};
        try {
            lib_name = make_pipeline_library_name(key);
        } catch (...) {
        }

        bool loaded_from_lib = false;
        if (!lib_name.empty()) {
            std::unique_lock lib_lock{library_mutex};
            if (pipeline_lib) {
                if (SUCCEEDED(pipeline_lib->LoadComputePipeline(
                        lib_name.c_str(), &pso_desc, IID_PPV_ARGS(&pso)))) {
                    loaded_from_lib = true;
                }
            }
        }

        if (!loaded_from_lib) {
            const HRESULT hr =
                device.native_device()->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso));
            if (FAILED(hr)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PlatformWin32,
                    "CreateComputePipelineState failed",
                    static_cast<std::uint32_t>(hr)));
            }
            if (!lib_name.empty()) {
                std::unique_lock lib_lock{library_mutex};
                if (pipeline_lib) {
                    (void)pipeline_lib->StorePipeline(lib_name.c_str(), pso.Get());
                }
            }
        }

        set_debug_name_utf8(pso.Get(), desc.debug_name);
        const core::Duration compile_dur = core::elapsed_between(t0, core::MonotonicClock::now());
        record_compile_latency(compile_dur.nanoseconds);

        ComPtr<ID3D12PipelineState> discarded{};
        PipelineHandle result_handle{};
        {
            std::unique_lock lock{mutex};
            if (const auto existing = key_to_handle.find(key); existing != key_to_handle.end()) {
                discarded = std::move(pso);
                result_handle = existing->second;
            } else {
                const PipelineHandle h{next_pso_id.fetch_add(1, std::memory_order_relaxed)};
                try {
                    pipelines.emplace(
                        h.value(),
                        PipelineRecord{
                            .handle = h,
                            .key = key,
                            .kind = PipelineKind::Compute,
                            .root_sig_handle = desc.root_signature,
                            .pso = std::move(pso),
                        });
                    key_to_handle.emplace(key, h);
                    result_handle = h;
                } catch (const std::bad_alloc&) {
                    pipelines.erase(h.value());
                    discarded = std::move(pso);
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfMemory, "failed to insert compute PSO into cache"));
                }
            }
        }
        discarded.Reset();
        return result_handle;
    }

    void record_completed_job_unlocked(std::uint64_t job_id) noexcept {
        try {
            completed_job_order.push_back(job_id);
        } catch (...) {
            return;
        }
        while (completed_job_order.size() > kMaxRetainedAsyncJobs) {
            const std::uint64_t oldest = completed_job_order.front();
            completed_job_order.pop_front();
            async_jobs.erase(oldest);
        }
    }

    void worker_loop() noexcept {
        for (;;) {
            std::uint64_t job_id = 0;
            PipelineKind kind = PipelineKind::Graphics;
            OwnedGraphicsDesc graphics_copy{};
            OwnedComputeDesc compute_copy{};
            {
                std::unique_lock lock{async_mutex};
                async_cv.wait(lock, [this]() noexcept {
                    return stop_workers || !async_queue.empty();
                });
                if (stop_workers && async_queue.empty()) {
                    return;
                }
                job_id = async_queue.front();
                async_queue.pop_front();
                auto it = async_jobs.find(job_id);
                if (it == async_jobs.end()) {
                    continue;
                }
                kind = it->second.kind;
                // Move owned DXIL bytecode out immediately so it is not retained in async_jobs.
                if (kind == PipelineKind::Compute) {
                    compute_copy = std::move(it->second.compute_desc);
                    it->second.compute_desc = OwnedComputeDesc{};
                } else {
                    graphics_copy = std::move(it->second.graphics_desc);
                    it->second.graphics_desc = OwnedGraphicsDesc{};
                }
            }

            const auto res = (kind == PipelineKind::Compute)
                                 ? compile_or_lookup_compute(compute_copy.as_view())
                                 : compile_or_lookup_graphics(graphics_copy.as_view());

            {
                std::unique_lock lock{async_mutex};
                if (const auto it = async_jobs.find(job_id); it != async_jobs.end()) {
                    if (res.has_value()) {
                        it->second.result_handle = res.value();
                        it->second.status = AsyncCompileStatus::Ready;
                    } else {
                        it->second.status = AsyncCompileStatus::Failed;
                    }
                    record_completed_job_unlocked(job_id);
                }
            }
            async_pending.fetch_sub(1, std::memory_order_relaxed);
            async_completed.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void shutdown_internal() noexcept {
        // 1. Stop and join background PSO compilation workers BEFORE releasing D3D12 objects.
        {
            std::unique_lock lock{async_mutex};
            stop_workers = true;
        }
        async_cv.notify_all();
        for (std::thread& w : workers) {
            if (w.joinable()) {
                w.join();
            }
        }
        workers.clear();
        {
            std::unique_lock lock{async_mutex};
            async_queue.clear();
            completed_job_order.clear();
            async_jobs.clear();
            async_pending.store(0, std::memory_order_relaxed);
        }

        // 2. Poll pending retirements.
        (void)retirement.poll();

        // 3. Release pipelines, root signatures, and pipeline library strictly outside locks.
        std::vector<ComPtr<ID3D12PipelineState>> old_psos{};
        std::vector<ComPtr<ID3D12RootSignature>> old_rs{};
        {
            std::unique_lock lock{mutex};
            for (auto& [k, rec] : pipelines) {
                (void)k;
                old_psos.push_back(std::move(rec.pso));
            }
            pipelines.clear();
            key_to_handle.clear();
            for (auto& p : parked_psos_until_shutdown) {
                old_psos.push_back(std::move(p));
            }
            parked_psos_until_shutdown.clear();
            for (auto& [k, rec] : root_sigs) {
                (void)k;
                old_rs.push_back(std::move(rec.root_sig));
            }
            root_sigs.clear();
            for (auto& r : parked_rs_until_shutdown) {
                old_rs.push_back(std::move(r));
            }
            parked_rs_until_shutdown.clear();
        }
        old_psos.clear();
        old_rs.clear();

        // Release pipeline_lib BEFORE freeing loaded_library_backing_ (D3D12 lifetime rule!).
        {
            std::unique_lock lib_lock{library_mutex};
            pipeline_lib.Reset();
            loaded_library_backing_.clear();
            device1.Reset();
        }
    }
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void PipelineCache::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

PipelineCache::PipelineCache(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

PipelineCache::~PipelineCache() noexcept = default;

core::Result<std::unique_ptr<PipelineCache>> PipelineCache::create(
    D3d12DeviceContext& device,
    memory::RetirementManager& retirement,
    std::uint32_t async_worker_threads) noexcept {
    if (device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "PipelineCache requires initialized D3D12 device"));
    }

    std::unique_ptr<Impl, ImplDeleter> impl(new (std::nothrow) Impl(device, retirement));
    if (!impl) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate PipelineCache::Impl"));
    }

    // Attempt to initialize ID3D12PipelineLibrary1 via ID3D12Device1.
    if (SUCCEEDED(device.native_device()->QueryInterface(IID_PPV_ARGS(&impl->device1)))) {
        (void)impl->device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&impl->pipeline_lib));
    }

    const std::uint32_t worker_count = (std::min<std::uint32_t>)(async_worker_threads, 4u);
    try {
        impl->workers.reserve(worker_count);
        for (std::uint32_t i = 0; i < worker_count; ++i) {
            Impl* raw = impl.get();
            impl->workers.emplace_back([raw]() noexcept { raw->worker_loop(); });
        }
    } catch (...) {
        impl->shutdown_internal();
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to start PipelineCache worker threads"));
    }

    try {
        return std::unique_ptr<PipelineCache>(new PipelineCache(std::move(impl)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate PipelineCache"));
    }
}

core::Result<RootSignatureHandle> PipelineCache::create_root_signature(
    const RootSignatureDesc& desc) noexcept {
    if (!impl_ || impl_->device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "PipelineCache is not initialized"));
    }

    bool needs_v1_1 = desc.cbv_srv_uav_heap_directly_indexed || desc.sampler_heap_directly_indexed;
    for (const auto& p : desc.params) {
        if (p.unbounded_descriptor_table || p.volatile_descriptors) {
            needs_v1_1 = true;
            break;
        }
    }

    D3D12_ROOT_SIGNATURE_FLAGS rs_flags =
        desc.allow_input_assembler
            ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
            : D3D12_ROOT_SIGNATURE_FLAG_NONE;
    if (desc.cbv_srv_uav_heap_directly_indexed) {
        rs_flags |= D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    }
    if (desc.sampler_heap_directly_indexed) {
        rs_flags |= D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    }

    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers{};
    ComPtr<ID3DBlob> serialized{};
    ComPtr<ID3DBlob> error_blob{};
    HRESULT shr = E_FAIL;

    try {
        samplers.reserve(desc.static_samplers.size());
        for (const auto& s : desc.static_samplers) {
            D3D12_STATIC_SAMPLER_DESC sd{};
            if (s.anisotropic) {
                sd.Filter = D3D12_FILTER_ANISOTROPIC;
                sd.MaxAnisotropy = (std::clamp<UINT>)(s.max_anisotropy, 1u, 16u);
            } else {
                sd.Filter = s.linear_filter
                                ? D3D12_FILTER_MIN_MAG_MIP_LINEAR
                                : D3D12_FILTER_MIN_MAG_MIP_POINT;
                sd.MaxAnisotropy = 1;
            }
            const D3D12_TEXTURE_ADDRESS_MODE addr =
                s.clamp_address ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            sd.AddressU = addr;
            sd.AddressV = addr;
            sd.AddressW = addr;
            sd.MipLODBias = 0.0f;
            sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            sd.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
            sd.MinLOD = 0.0f;
            sd.MaxLOD = D3D12_FLOAT32_MAX;
            sd.ShaderRegister = s.shader_register;
            sd.RegisterSpace = s.register_space;
            sd.ShaderVisibility = to_d3d_visibility(s.visibility);
            samplers.push_back(sd);
        }

        if (needs_v1_1) {
            std::vector<D3D12_ROOT_PARAMETER1> params1{};
            std::vector<D3D12_DESCRIPTOR_RANGE1> ranges1{};
            ranges1.reserve(desc.params.size());
            params1.reserve(desc.params.size());
            for (const auto& p : desc.params) {
                D3D12_ROOT_PARAMETER1 rp{};
                rp.ShaderVisibility = to_d3d_visibility(p.visibility);
                switch (p.kind) {
                    case RootParamKind::Constants32Bit:
                        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                        rp.Constants.ShaderRegister = p.shader_register;
                        rp.Constants.RegisterSpace = p.register_space;
                        rp.Constants.Num32BitValues = p.count;
                        break;
                    case RootParamKind::Cbv:
                        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                        rp.Descriptor.ShaderRegister = p.shader_register;
                        rp.Descriptor.RegisterSpace = p.register_space;
                        rp.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_NONE;
                        break;
                    case RootParamKind::Srv:
                        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                        rp.Descriptor.ShaderRegister = p.shader_register;
                        rp.Descriptor.RegisterSpace = p.register_space;
                        rp.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_NONE;
                        break;
                    case RootParamKind::Uav:
                        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
                        rp.Descriptor.ShaderRegister = p.shader_register;
                        rp.Descriptor.RegisterSpace = p.register_space;
                        rp.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_NONE;
                        break;
                    case RootParamKind::DescriptorTableSrv:
                    case RootParamKind::DescriptorTableUav:
                    case RootParamKind::DescriptorTableCbv:
                    case RootParamKind::DescriptorTableSampler: {
                        D3D12_DESCRIPTOR_RANGE1 r{};
                        if (p.kind == RootParamKind::DescriptorTableSrv) {
                            r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                        } else if (p.kind == RootParamKind::DescriptorTableUav) {
                            r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
                        } else if (p.kind == RootParamKind::DescriptorTableCbv) {
                            r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
                        } else {
                            r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
                        }
                        r.NumDescriptors = p.unbounded_descriptor_table ? UINT_MAX : p.count;
                        r.BaseShaderRegister = p.shader_register;
                        r.RegisterSpace = p.register_space;
                        r.Flags = (p.volatile_descriptors || p.unbounded_descriptor_table)
                                      ? D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE
                                      : D3D12_DESCRIPTOR_RANGE_FLAG_NONE;
                        r.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
                        ranges1.push_back(r);
                        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                        rp.DescriptorTable.NumDescriptorRanges = 1;
                        rp.DescriptorTable.pDescriptorRanges = &ranges1.back();
                        break;
                    }
                }
                params1.push_back(rp);
            }

            D3D12_VERSIONED_ROOT_SIGNATURE_DESC vdesc{};
            vdesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
            vdesc.Desc_1_1.NumParameters = static_cast<UINT>(params1.size());
            vdesc.Desc_1_1.pParameters = params1.empty() ? nullptr : params1.data();
            vdesc.Desc_1_1.NumStaticSamplers = static_cast<UINT>(samplers.size());
            vdesc.Desc_1_1.pStaticSamplers = samplers.empty() ? nullptr : samplers.data();
            vdesc.Desc_1_1.Flags = rs_flags;

            shr = D3D12SerializeVersionedRootSignature(&vdesc, &serialized, &error_blob);
        } else {
            std::vector<D3D12_ROOT_PARAMETER> params{};
            std::vector<D3D12_DESCRIPTOR_RANGE> ranges{};
            ranges.reserve(desc.params.size());
            params.reserve(desc.params.size());
            for (const auto& p : desc.params) {
                D3D12_ROOT_PARAMETER rp{};
                rp.ShaderVisibility = to_d3d_visibility(p.visibility);
                switch (p.kind) {
                    case RootParamKind::Constants32Bit:
                        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                        rp.Constants.ShaderRegister = p.shader_register;
                        rp.Constants.RegisterSpace = p.register_space;
                        rp.Constants.Num32BitValues = p.count;
                        break;
                    case RootParamKind::Cbv:
                        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                        rp.Descriptor.ShaderRegister = p.shader_register;
                        rp.Descriptor.RegisterSpace = p.register_space;
                        break;
                    case RootParamKind::Srv:
                        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
                        rp.Descriptor.ShaderRegister = p.shader_register;
                        rp.Descriptor.RegisterSpace = p.register_space;
                        break;
                    case RootParamKind::Uav:
                        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
                        rp.Descriptor.ShaderRegister = p.shader_register;
                        rp.Descriptor.RegisterSpace = p.register_space;
                        break;
                    case RootParamKind::DescriptorTableSrv:
                    case RootParamKind::DescriptorTableUav:
                    case RootParamKind::DescriptorTableCbv:
                    case RootParamKind::DescriptorTableSampler: {
                        D3D12_DESCRIPTOR_RANGE r{};
                        if (p.kind == RootParamKind::DescriptorTableSrv) {
                            r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                        } else if (p.kind == RootParamKind::DescriptorTableUav) {
                            r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
                        } else if (p.kind == RootParamKind::DescriptorTableCbv) {
                            r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
                        } else {
                            r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
                        }
                        r.NumDescriptors = p.count;
                        r.BaseShaderRegister = p.shader_register;
                        r.RegisterSpace = p.register_space;
                        r.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
                        ranges.push_back(r);
                        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                        rp.DescriptorTable.NumDescriptorRanges = 1;
                        rp.DescriptorTable.pDescriptorRanges = &ranges.back();
                        break;
                    }
                }
                params.push_back(rp);
            }

            D3D12_ROOT_SIGNATURE_DESC rs_desc{};
            rs_desc.NumParameters = static_cast<UINT>(params.size());
            rs_desc.pParameters = params.empty() ? nullptr : params.data();
            rs_desc.NumStaticSamplers = static_cast<UINT>(samplers.size());
            rs_desc.pStaticSamplers = samplers.empty() ? nullptr : samplers.data();
            rs_desc.Flags = rs_flags;

            shr = D3D12SerializeRootSignature(
                &rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &error_blob);
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to build root signature parameters"));
    }

    if (FAILED(shr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "D3D12SerializeRootSignature failed",
            static_cast<std::uint32_t>(shr)));
    }

    ComPtr<ID3D12RootSignature> rs{};
    const HRESULT chr = impl_->device.native_device()->CreateRootSignature(
        0,
        serialized->GetBufferPointer(),
        serialized->GetBufferSize(),
        IID_PPV_ARGS(&rs));
    if (FAILED(chr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Device::CreateRootSignature failed",
            static_cast<std::uint32_t>(chr)));
    }
    set_debug_name_utf8(rs.Get(), desc.debug_name);

    const RootSignatureHandle h{impl_->next_rs_id.fetch_add(1, std::memory_order_relaxed)};
    const std::uint64_t lhash = hash_root_signature_desc(desc);
    {
        std::unique_lock lock{impl_->mutex};
        try {
            impl_->root_sigs.emplace(
                h.value(),
                Impl::RootSigRecord{
                    .handle = h,
                    .root_sig = std::move(rs),
                    .layout_hash = lhash,
                });
        } catch (const std::bad_alloc&) {
            lock.unlock();
            rs.Reset();
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to store root signature"));
        }
    }
    return h;
}

core::Result<PipelineCacheKey> PipelineCache::compute_graphics_key(
    const GraphicsPipelineDesc& desc) const noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "PipelineCache is not initialized"));
    }
    return impl_->compute_graphics_key_internal(desc);
}

core::Result<PipelineCacheKey> PipelineCache::compute_compute_key(
    const ComputePipelineDesc& desc) const noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "PipelineCache is not initialized"));
    }
    return impl_->compute_compute_key_internal(desc);
}

core::Result<PipelineHandle> PipelineCache::get_or_create_graphics(
    const GraphicsPipelineDesc& desc) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "PipelineCache is not initialized"));
    }
    return impl_->compile_or_lookup_graphics(desc);
}

core::Result<PipelineHandle> PipelineCache::get_or_create_compute(
    const ComputePipelineDesc& desc) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "PipelineCache is not initialized"));
    }
    return impl_->compile_or_lookup_compute(desc);
}

core::Result<std::uint64_t> PipelineCache::compile_graphics_async(
    const GraphicsPipelineDesc& desc) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "PipelineCache is not initialized"));
    }
    if (desc.kind == PipelineKind::RaytracingUnsupportedInM6) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "Raytracing pipelines are deferred to Milestone 10 (ADR-027)"));
    }

    OwnedGraphicsDesc owned{};
    try {
        owned.root_signature = desc.root_signature;
        owned.vs_dxil.assign(desc.vs_dxil.begin(), desc.vs_dxil.end());
        owned.ps_dxil.assign(desc.ps_dxil.begin(), desc.ps_dxil.end());
        owned.input_layout = desc.input_layout;
        owned.rtv_formats = desc.rtv_formats;
        owned.num_render_targets = desc.num_render_targets;
        owned.dsv_format = desc.dsv_format;
        owned.depth_enable = desc.depth_enable;
        owned.depth_write = desc.depth_write;
        owned.blend_enable = desc.blend_enable;
        owned.cull_mode = desc.cull_mode;
        owned.wireframe = desc.wireframe;
        owned.primitive_topology_type = desc.primitive_topology_type;
        owned.debug_name = desc.debug_name;
        owned.depth_func = desc.depth_func;
        owned.stencil_enable = desc.stencil_enable;
        owned.stencil_read_mask = desc.stencil_read_mask;
        owned.stencil_write_mask = desc.stencil_write_mask;
        owned.front_stencil = desc.front_stencil;
        owned.back_stencil = desc.back_stencil;
        owned.independent_blend_enable = desc.independent_blend_enable;
        owned.rt_blends = desc.rt_blends;
        owned.front_counter_clockwise = desc.front_counter_clockwise;
        owned.depth_bias = desc.depth_bias;
        owned.slope_scaled_depth_bias = desc.slope_scaled_depth_bias;
        owned.depth_bias_clamp = desc.depth_bias_clamp;
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to copy async graphics pipeline desc"));
    }

    const std::uint64_t job_id = impl_->next_job_id.fetch_add(1, std::memory_order_relaxed);
    impl_->async_submitted.fetch_add(1, std::memory_order_relaxed);

    // If configured with 0 worker threads, compile synchronously on caller thread.
    if (impl_->workers.empty()) {
        const auto res = impl_->compile_or_lookup_graphics(owned.as_view());
        std::unique_lock lock{impl_->async_mutex};
        try {
            Impl::AsyncJob job{};
            job.id = job_id;
            job.kind = PipelineKind::Graphics;
            job.status = res.has_value() ? AsyncCompileStatus::Ready : AsyncCompileStatus::Failed;
            if (res.has_value()) {
                job.result_handle = res.value();
            }
            impl_->async_jobs.emplace(job_id, std::move(job));
            impl_->record_completed_job_unlocked(job_id);
        } catch (const std::bad_alloc&) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to record async job result"));
        }
        impl_->async_completed.fetch_add(1, std::memory_order_relaxed);
        return job_id;
    }

    {
        std::unique_lock lock{impl_->async_mutex};
        if (impl_->stop_workers) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState, "PipelineCache is shutting down"));
        }
        try {
            Impl::AsyncJob job{};
            job.id = job_id;
            job.kind = PipelineKind::Graphics;
            job.graphics_desc = std::move(owned);
            job.status = AsyncCompileStatus::Pending;
            impl_->async_jobs.emplace(job_id, std::move(job));
            impl_->async_queue.push_back(job_id);
            impl_->async_pending.fetch_add(1, std::memory_order_relaxed);
        } catch (const std::bad_alloc&) {
            impl_->async_jobs.erase(job_id);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to enqueue async PSO job"));
        }
    }
    impl_->async_cv.notify_one();
    return job_id;
}

core::Result<std::uint64_t> PipelineCache::compile_compute_async(
    const ComputePipelineDesc& desc) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "PipelineCache is not initialized"));
    }
    if (desc.kind == PipelineKind::RaytracingUnsupportedInM6) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "Raytracing pipelines are deferred to Milestone 10 (ADR-027)"));
    }
    if (desc.cs_dxil.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "compute pipeline requires non-empty CS DXIL"));
    }

    OwnedComputeDesc owned{};
    try {
        owned.root_signature = desc.root_signature;
        owned.cs_dxil.assign(desc.cs_dxil.begin(), desc.cs_dxil.end());
        owned.debug_name = desc.debug_name;
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to copy async compute pipeline desc"));
    }

    const std::uint64_t job_id = impl_->next_job_id.fetch_add(1, std::memory_order_relaxed);
    impl_->async_submitted.fetch_add(1, std::memory_order_relaxed);

    if (impl_->workers.empty()) {
        const auto res = impl_->compile_or_lookup_compute(owned.as_view());
        std::unique_lock lock{impl_->async_mutex};
        try {
            Impl::AsyncJob job{};
            job.id = job_id;
            job.kind = PipelineKind::Compute;
            job.status = res.has_value() ? AsyncCompileStatus::Ready : AsyncCompileStatus::Failed;
            if (res.has_value()) {
                job.result_handle = res.value();
            }
            impl_->async_jobs.emplace(job_id, std::move(job));
            impl_->record_completed_job_unlocked(job_id);
        } catch (const std::bad_alloc&) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to record async compute job result"));
        }
        impl_->async_completed.fetch_add(1, std::memory_order_relaxed);
        return job_id;
    }

    {
        std::unique_lock lock{impl_->async_mutex};
        if (impl_->stop_workers) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState, "PipelineCache is shutting down"));
        }
        try {
            Impl::AsyncJob job{};
            job.id = job_id;
            job.kind = PipelineKind::Compute;
            job.compute_desc = std::move(owned);
            job.status = AsyncCompileStatus::Pending;
            impl_->async_jobs.emplace(job_id, std::move(job));
            impl_->async_queue.push_back(job_id);
            impl_->async_pending.fetch_add(1, std::memory_order_relaxed);
        } catch (const std::bad_alloc&) {
            impl_->async_jobs.erase(job_id);
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to enqueue async compute PSO job"));
        }
    }
    impl_->async_cv.notify_one();
    return job_id;
}

void PipelineCache::record_fallback_substitution() noexcept {
    if (impl_) {
        impl_->fallback_substitutions.fetch_add(1, std::memory_order_relaxed);
    }
}

void PipelineCache::set_fallback_policy(PipelineFallbackPolicy policy) noexcept {
    if (impl_) {
        impl_->fallback_policy_val.store(static_cast<std::uint8_t>(policy), std::memory_order_release);
    }
}

PipelineFallbackPolicy PipelineCache::fallback_policy() const noexcept {
    if (!impl_) {
        return PipelineFallbackPolicy::StrictExactOnly;
    }
    return static_cast<PipelineFallbackPolicy>(
        impl_->fallback_policy_val.load(std::memory_order_acquire));
}

core::Status PipelineCache::request_fallback_substitution(std::string_view context_label) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "PipelineCache is not initialized"));
    }
    if (fallback_policy() == PipelineFallbackPolicy::StrictExactOnly) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "fallback PSO substitution forbidden under PipelineFallbackPolicy::StrictExactOnly (ADR-038)"));
    }
    impl_->fallback_substitutions.fetch_add(1, std::memory_order_relaxed);
    core::CompatibilityDiagnostics::instance().record(
        core::DiagnosticCategory::DiagnosticPipelineFallbackUsed,
        core::ErrorCategory::InvalidState,
        "pz_graphics::PipelineCache",
        context_label.empty() ? "diagnostic fallback PSO substituted while async compile pending" : context_label);
    return {};
}

AsyncCompileStatus PipelineCache::poll_async_compile(
    std::uint64_t job_id,
    PipelineHandle& out_handle) noexcept {
    out_handle = PipelineHandle{};
    if (!impl_ || job_id == 0) {
        return AsyncCompileStatus::Failed;
    }
    std::unique_lock lock{impl_->async_mutex};
    const auto it = impl_->async_jobs.find(job_id);
    if (it == impl_->async_jobs.end()) {
        return AsyncCompileStatus::Failed;
    }
    const AsyncCompileStatus st = it->second.status;
    if (st == AsyncCompileStatus::Ready) {
        out_handle = it->second.result_handle;
    }
    return st;
}

ID3D12PipelineState* PipelineCache::native_pipeline(PipelineHandle h) const noexcept {
    if (!impl_ || !h.is_valid()) {
        return nullptr;
    }
    std::shared_lock lock{impl_->mutex};
    const auto it = impl_->pipelines.find(h.value());
    return (it != impl_->pipelines.end()) ? it->second.pso.Get() : nullptr;
}

ID3D12RootSignature* PipelineCache::native_root_signature(RootSignatureHandle h) const noexcept {
    if (!impl_ || !h.is_valid()) {
        return nullptr;
    }
    std::shared_lock lock{impl_->mutex};
    const auto it = impl_->root_sigs.find(h.value());
    return (it != impl_->root_sigs.end()) ? it->second.root_sig.Get() : nullptr;
}

RootSignatureHandle PipelineCache::root_signature_of(PipelineHandle h) const noexcept {
    if (!impl_ || !h.is_valid()) {
        return RootSignatureHandle{};
    }
    std::shared_lock lock{impl_->mutex};
    const auto it = impl_->pipelines.find(h.value());
    return (it != impl_->pipelines.end()) ? it->second.root_sig_handle : RootSignatureHandle{};
}

std::uint64_t PipelineCache::root_signature_layout_hash(RootSignatureHandle h) const noexcept {
    if (!impl_ || !h.is_valid()) {
        return 0;
    }
    std::shared_lock lock{impl_->mutex};
    const auto it = impl_->root_sigs.find(h.value());
    return (it != impl_->root_sigs.end()) ? it->second.layout_hash : 0ULL;
}

core::Status PipelineCache::retire_pipeline(
    PipelineHandle h,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || !h.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid PipelineHandle"));
    }
    Impl::PipelineRecord extracted{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->pipelines.find(h.value());
        if (it == impl_->pipelines.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "PipelineHandle not found"));
        }
        impl_->key_to_handle.erase(it->second.key);
        extracted = std::move(it->second);
        impl_->pipelines.erase(it);
    }

    if (deps.empty()) {
        extracted.pso.Reset();
        return core::Status{};
    }

    auto restore_or_park = [&](Impl::PipelineRecord&& rec) noexcept {
        std::unique_lock lock{impl_->mutex};
        try {
            const PipelineCacheKey k = rec.key;
            impl_->pipelines.emplace(h.value(), std::move(rec));
            impl_->key_to_handle.emplace(k, h);
        } catch (...) {
            impl_->pipelines.erase(h.value());
            try {
                impl_->parked_psos_until_shutdown.push_back(std::move(rec.pso));
            } catch (...) {
                (void)rec.pso.Detach();
            }
        }
    };

    const std::uint64_t key =
        (0xB600'0000'0000'0000ULL) | impl_->next_retire_key.fetch_add(1, std::memory_order_relaxed);
    std::shared_ptr<ComPtr<ID3D12PipelineState>> holder{};
    try {
        holder = std::make_shared<ComPtr<ID3D12PipelineState>>(std::move(extracted.pso));
        auto ret = impl_->retirement.retire(
            key, deps, [holder]() mutable noexcept { holder->Reset(); });
        if (!ret.has_value()) {
            extracted.pso = std::move(*holder);
            restore_or_park(std::move(extracted));
            return std::unexpected(ret.error());
        }
    } catch (const std::bad_alloc&) {
        if (holder) {
            extracted.pso = std::move(*holder);
        }
        restore_or_park(std::move(extracted));
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to schedule PSO retirement"));
    }
    return core::Status{};
}

core::Status PipelineCache::retire_root_signature(
    RootSignatureHandle h,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || !h.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid RootSignatureHandle"));
    }
    Impl::RootSigRecord extracted{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->root_sigs.find(h.value());
        if (it == impl_->root_sigs.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "RootSignatureHandle not found"));
        }
        extracted = std::move(it->second);
        impl_->root_sigs.erase(it);
    }

    if (deps.empty()) {
        extracted.root_sig.Reset();
        return core::Status{};
    }

    auto restore_or_park = [&](Impl::RootSigRecord&& rec) noexcept {
        std::unique_lock lock{impl_->mutex};
        try {
            impl_->root_sigs.emplace(h.value(), std::move(rec));
        } catch (...) {
            try {
                impl_->parked_rs_until_shutdown.push_back(std::move(rec.root_sig));
            } catch (...) {
                (void)rec.root_sig.Detach();
            }
        }
    };

    const std::uint64_t key =
        (0xB700'0000'0000'0000ULL) | impl_->next_retire_key.fetch_add(1, std::memory_order_relaxed);
    std::shared_ptr<ComPtr<ID3D12RootSignature>> holder{};
    try {
        holder = std::make_shared<ComPtr<ID3D12RootSignature>>(std::move(extracted.root_sig));
        auto ret = impl_->retirement.retire(
            key, deps, [holder]() mutable noexcept { holder->Reset(); });
        if (!ret.has_value()) {
            extracted.root_sig = std::move(*holder);
            restore_or_park(std::move(extracted));
            return std::unexpected(ret.error());
        }
    } catch (const std::bad_alloc&) {
        if (holder) {
            extracted.root_sig = std::move(*holder);
        }
        restore_or_park(std::move(extracted));
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to schedule RootSignature retirement"));
    }
    return core::Status{};
}

core::Result<std::vector<std::byte>> PipelineCache::save_cache_blob() const noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "PipelineCache is not initialized"));
    }

    std::vector<std::byte> payload{};
    {
        std::unique_lock lib_lock{impl_->library_mutex};
        if (!impl_->pipeline_lib) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "ID3D12PipelineLibrary1 is not available on this device"));
        }
        const SIZE_T sz = impl_->pipeline_lib->GetSerializedSize();
        try {
            payload.resize(sz);
        } catch (const std::bad_alloc&) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to allocate serialized library buffer"));
        }
        if (sz > 0) {
            const HRESULT hr = impl_->pipeline_lib->Serialize(payload.data(), sz);
            if (FAILED(hr)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::PlatformWin32,
                    "ID3D12PipelineLibrary1::Serialize failed",
                    static_cast<std::uint32_t>(hr)));
            }
        }
    }

    const AdapterCapabilities& caps = impl_->device.capabilities();
    CacheBlobEnvelopeHeader hdr{};
    std::memcpy(hdr.magic, kCacheEnvelopeMagic, sizeof(kCacheEnvelopeMagic));
    hdr.envelope_version = kCacheEnvelopeVersion;
    hdr.arch_bits = 64u;
    hdr.vendor_id = caps.vendor_id;
    hdr.device_id = caps.device_id;
    hdr.subsys_id = caps.subsys_id;
    hdr.revision = caps.revision;
    hdr.driver_version = impl_->driver_version;
    hdr.payload_kind = 1u;
    hdr.payload_bytes = payload.size();
    hdr.payload_fnv1a64 = fnv1a64(payload);

    std::vector<std::byte> out{};
    try {
        out.resize(sizeof(hdr) + payload.size());
        std::memcpy(out.data(), &hdr, sizeof(hdr));
        if (!payload.empty()) {
            std::memcpy(out.data() + sizeof(hdr), payload.data(), payload.size());
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to assemble PSO cache envelope"));
    }
    return out;
}

core::Status PipelineCache::load_cache_blob(std::span<const std::byte> blob) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "PipelineCache is not initialized"));
    }

    auto reject = [&](std::string_view msg) noexcept {
        impl_->disk_rejections.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(core::ErrorCategory::ConfigError, msg));
    };

    if (blob.size() < sizeof(CacheBlobEnvelopeHeader)) {
        return reject("PSO cache blob smaller than envelope header");
    }

    CacheBlobEnvelopeHeader hdr{};
    std::memcpy(&hdr, blob.data(), sizeof(hdr));

    if (std::memcmp(hdr.magic, kCacheEnvelopeMagic, sizeof(kCacheEnvelopeMagic)) != 0) {
        return reject("PSO cache blob magic mismatch");
    }
    if (hdr.envelope_version != kCacheEnvelopeVersion || hdr.arch_bits != 64u ||
        hdr.payload_kind != 1u) {
        return reject("PSO cache blob envelope version or architecture mismatch");
    }

    const AdapterCapabilities& caps = impl_->device.capabilities();
    if (hdr.vendor_id != caps.vendor_id || hdr.device_id != caps.device_id ||
        hdr.subsys_id != caps.subsys_id || hdr.revision != caps.revision ||
        hdr.driver_version != impl_->driver_version) {
        return reject("PSO cache blob adapter or driver version mismatch");
    }

    if (sizeof(hdr) + hdr.payload_bytes != blob.size()) {
        return reject("PSO cache blob payload length mismatch");
    }

    const std::span<const std::byte> payload = blob.subspan(sizeof(hdr));
    if (fnv1a64(payload) != hdr.payload_fnv1a64) {
        return reject("PSO cache blob FNV-1a64 CRC corruption detected");
    }

    std::unique_lock lib_lock{impl_->library_mutex};
    if (!impl_->device1) {
        return reject("ID3D12Device1 unavailable for loading pipeline library");
    }

    std::vector<std::byte> backing{};
    try {
        backing.assign(payload.begin(), payload.end());
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to copy pipeline library backing blob"));
    }

    ComPtr<ID3D12PipelineLibrary1> loaded_lib{};
    const HRESULT hr = impl_->device1->CreatePipelineLibrary(
        backing.empty() ? nullptr : backing.data(),
        backing.size(),
        IID_PPV_ARGS(&loaded_lib));
    if (FAILED(hr)) {
        impl_->disk_rejections.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(core::Error::make(
            core::ErrorCategory::ConfigError,
            "ID3D12Device1::CreatePipelineLibrary rejected serialized cache blob",
            static_cast<std::uint32_t>(hr)));
    }

    // Release old pipeline_lib BEFORE swapping out old backing memory!
    impl_->pipeline_lib.Reset();
    impl_->loaded_library_backing_ = std::move(backing);
    impl_->pipeline_lib = std::move(loaded_lib);
    impl_->disk_loads.fetch_add(1, std::memory_order_relaxed);
    return core::Status{};
}

PipelineCacheMetrics PipelineCache::metrics() const noexcept {
    PipelineCacheMetrics m{};
    if (!impl_) {
        return m;
    }
    {
        std::shared_lock lock{impl_->mutex};
        m.root_signature_count = impl_->root_sigs.size();
        for (const auto& [k, rec] : impl_->pipelines) {
            (void)k;
            if (rec.kind == PipelineKind::Graphics) {
                ++m.graphics_pso_count;
            } else if (rec.kind == PipelineKind::Compute) {
                ++m.compute_pso_count;
            }
        }
        m.contention = impl_->mutex.snapshot();
    }
    {
        std::unique_lock lib_lock{impl_->library_mutex};
        m.using_pipeline_library = (impl_->pipeline_lib != nullptr);
    }
    m.cache_hits = impl_->cache_hits.load(std::memory_order_relaxed);
    m.cache_misses = impl_->cache_misses.load(std::memory_order_relaxed);
    m.async_jobs_submitted = impl_->async_submitted.load(std::memory_order_relaxed);
    m.async_jobs_completed = impl_->async_completed.load(std::memory_order_relaxed);
    m.async_jobs_pending = impl_->async_pending.load(std::memory_order_relaxed);
    m.fallback_substitutions = impl_->fallback_substitutions.load(std::memory_order_relaxed);
    m.total_compile_time_ns = impl_->total_compile_ns.load(std::memory_order_relaxed);
    m.disk_cache_loads = impl_->disk_loads.load(std::memory_order_relaxed);
    m.disk_cache_rejections = impl_->disk_rejections.load(std::memory_order_relaxed);

    std::array<std::uint64_t, Impl::kCompileSampleCapacity> sorted_samples{};
    std::size_t sample_n = 0;
    {
        std::scoped_lock slock{impl_->compile_stats_mutex};
        sample_n = impl_->compile_sample_count;
        m.compile_max_ns = impl_->compile_max_ns;
        if (sample_n > 0u) {
            std::copy_n(impl_->compile_samples.begin(), sample_n, sorted_samples.begin());
        }
    }
    if (sample_n > 0u) {
        std::sort(sorted_samples.begin(), sorted_samples.begin() + static_cast<std::ptrdiff_t>(sample_n));
        auto pct = [&](std::size_t p) noexcept -> std::uint64_t {
            const std::size_t idx = ((sample_n - 1u) * p) / 100u;
            return sorted_samples[idx];
        };
        m.compile_p50_ns = pct(50u);
        m.compile_p95_ns = pct(95u);
        m.compile_p99_ns = pct(99u);
    }
    return m;
}

void PipelineCache::shutdown() noexcept {
    if (impl_) {
        impl_->shutdown_internal();
    }
}

}  // namespace pz::graphics
