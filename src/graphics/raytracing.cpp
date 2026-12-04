// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/raytracing.hpp"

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
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"
#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/time.hpp"

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;

constexpr std::uint64_t kFnvOffset1 = 14695981039346656037ULL;
constexpr std::uint64_t kFnvOffset2 = 0x9E3779B97F4A7C15ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

struct Key128 {
    std::uint64_t lo{kFnvOffset1};
    std::uint64_t hi{kFnvOffset2};

    [[nodiscard]] bool operator==(const Key128&) const noexcept = default;
};

struct Key128Hash {
    [[nodiscard]] std::size_t operator()(const Key128& k) const noexcept {
        return static_cast<std::size_t>(k.lo ^ (k.hi * 0x9E3779B97F4A7C15ULL));
    }
};

void hash_bytes(Key128& k, const void* data, std::size_t len) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < len; ++i) {
        k.lo ^= p[i];
        k.lo *= kFnvPrime;
        k.hi ^= static_cast<std::uint64_t>(p[i]) + 0x9E3779B9ULL + (k.hi << 6u) + (k.hi >> 2u);
    }
}

void hash_wstring(Key128& k, const std::wstring& s) noexcept {
    const std::uint64_t len = s.size();
    hash_bytes(k, &len, sizeof(len));
    if (!s.empty()) {
        hash_bytes(k, s.data(), s.size() * sizeof(wchar_t));
    }
}

[[nodiscard]] Key128 compute_rtpso_key(const RtStateObjectDesc& desc) noexcept {
    Key128 k{};
    if (!desc.dxil_library_bytes.empty()) {
        hash_bytes(k, desc.dxil_library_bytes.data(), desc.dxil_library_bytes.size());
    }
    const std::uint64_t exp_cnt = desc.export_names.size();
    hash_bytes(k, &exp_cnt, sizeof(exp_cnt));
    for (const auto& e : desc.export_names) {
        hash_wstring(k, e);
    }
    const std::uint64_t hg_cnt = desc.hit_groups.size();
    hash_bytes(k, &hg_cnt, sizeof(hg_cnt));
    for (const auto& hg : desc.hit_groups) {
        hash_wstring(k, hg.name);
        hash_wstring(k, hg.closest_hit_export);
        hash_wstring(k, hg.any_hit_export);
        hash_wstring(k, hg.intersection_export);
        const std::uint8_t proc = hg.procedural ? 1u : 0u;
        hash_bytes(k, &proc, sizeof(proc));
    }
    const auto rs_ptr = reinterpret_cast<std::uintptr_t>(desc.global_root_signature);
    hash_bytes(k, &rs_ptr, sizeof(rs_ptr));
    hash_bytes(k, &desc.max_payload_bytes, sizeof(desc.max_payload_bytes));
    hash_bytes(k, &desc.max_attribute_bytes, sizeof(desc.max_attribute_bytes));
    hash_bytes(k, &desc.max_recursion_depth, sizeof(desc.max_recursion_depth));
    return k;
}

void emit_uav_barrier(ID3D12GraphicsCommandList4* cmd4, ID3D12Resource* res) noexcept {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.UAV.pResource = res;
    cmd4->ResourceBarrier(1, &b);
}

void emit_transition_barrier(
    ID3D12GraphicsCommandList4* cmd4,
    ID3D12Resource* res,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    cmd4->ResourceBarrier(1, &b);
}

[[nodiscard]] core::Result<std::vector<D3D12_RAYTRACING_GEOMETRY_DESC>> build_d3d12_geometries(
    std::span<const BlasTriangleGeometryDesc> geoms) noexcept {
    if (geoms.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "BLAS requires at least one triangle geometry"));
    }
    try {
        std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> out{};
        out.reserve(geoms.size());
        for (const auto& g : geoms) {
            if (g.vertex_buffer_gpu_va == 0 || g.vertex_count < 3u || g.vertex_stride_bytes < 8u) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "invalid BLAS triangle vertex buffer GPU VA, count, or stride"));
            }
            if (g.index_buffer_gpu_va != 0 && (g.index_count < 3u || (g.index_count % 3u) != 0u)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "invalid BLAS index count (must be >= 3 and multiple of 3)"));
            }
            if (g.index_buffer_gpu_va != 0 &&
                g.index_dxgi_format != static_cast<std::uint32_t>(DXGI_FORMAT_R32_UINT) &&
                g.index_dxgi_format != static_cast<std::uint32_t>(DXGI_FORMAT_R16_UINT)) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "BLAS index format must be DXGI_FORMAT_R16_UINT or DXGI_FORMAT_R32_UINT"));
            }
            if (g.transform3x4_gpu_va != 0 && (g.transform3x4_gpu_va % 16ULL) != 0ULL) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::AlignmentViolation,
                    "BLAS Transform3x4 GPU VA must be 16-byte aligned"));
            }

            D3D12_RAYTRACING_GEOMETRY_DESC d{};
            d.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            d.Flags = g.opaque ? D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE
                               : D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
            d.Triangles.Transform3x4 = g.transform3x4_gpu_va;
            d.Triangles.IndexFormat = (g.index_buffer_gpu_va != 0)
                                          ? static_cast<DXGI_FORMAT>(g.index_dxgi_format)
                                          : DXGI_FORMAT_UNKNOWN;
            d.Triangles.VertexFormat = static_cast<DXGI_FORMAT>(g.vertex_dxgi_format);
            d.Triangles.IndexCount = (g.index_buffer_gpu_va != 0) ? g.index_count : 0u;
            d.Triangles.VertexCount = g.vertex_count;
            d.Triangles.IndexBuffer = g.index_buffer_gpu_va;
            d.Triangles.VertexBuffer.StartAddress = g.vertex_buffer_gpu_va;
            d.Triangles.VertexBuffer.StrideInBytes = g.vertex_stride_bytes;
            out.push_back(d);
        }
        return out;
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM constructing BLAS geometry descriptors"));
    }
}

[[nodiscard]] D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS compute_build_flags(
    bool allow_update,
    bool allow_compaction,
    bool prefer_fast_trace,
    bool prefer_fast_build,
    bool perform_update) noexcept {
    auto flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE;
    if (allow_update) {
        flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
    }
    if (allow_compaction) {
        flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
    }
    if (prefer_fast_trace && !prefer_fast_build) {
        flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
    } else if (prefer_fast_build) {
        flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    }
    if (perform_update) {
        flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
    }
    return flags;
}

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct RaytracingManager::Impl {
    struct BlasRecord {
        BlasHandle handle{};
        GpuResourceId buffer_id{};
        std::uint64_t gpu_va{0};
        std::uint64_t size_bytes{0};
        std::uint64_t update_scratch_bytes{0};
        std::uint32_t geometry_count{0};
        bool allow_update{false};
        bool allow_compaction{false};
        bool prefer_fast_trace{true};
        bool prefer_fast_build{false};
        bool is_compacted{false};
    };

    struct TlasRecord {
        TlasHandle handle{};
        GpuResourceId buffer_id{};
        std::uint64_t gpu_va{0};
        std::uint64_t size_bytes{0};
        std::uint64_t update_scratch_bytes{0};
        std::uint32_t instance_count{0};
        std::uint32_t max_instance_capacity{0};
        bool allow_update{false};
        bool prefer_fast_trace{true};
        bool prefer_fast_build{false};
    };

    struct PendingScratchRecord {
        std::uint64_t token{0};
        GpuResourceId scratch_buffer_id{};
        GpuResourceId aux_upload_buffer_id{};  // TLAS instance upload buffer, if any
        std::uint64_t scratch_bytes{0};
        bool is_compacted_source_blas{false};
    };

    struct CompactionQueryRecord {
        CompactionQueryHandle handle{};
        BlasHandle source_blas{};
        GpuResourceId uav_buffer_id{};
        GpuResourceId readback_buffer_id{};
        memory::FenceDependency query_fence{};
        bool sealed{false};
    };

    struct RtPipelineRecord {
        RtPipelineHandle handle{};
        Key128 key{};
        ComPtr<ID3D12StateObject> state_object{};
        ComPtr<ID3D12StateObjectProperties> properties{};
    };

    struct SbtRecord {
        SbtAllocation alloc{};
    };

    D3d12DeviceContext& device;
    GpuMemoryManager& gpu_memory;
    memory::RetirementManager& retirement;
    memory::ITimelineProvider& timelines;
    RaytracingConfig config{};

    // Lock Level 0.69 (ADR-049): strictly below 0.68 CommandContextPool and above
    // 0.71 GpuResidencyManager / 0.72 GpuMemoryManager / 5.00 RetirementManager.
    // NEVER held during CreateStateObject, gpu_memory calls, or retirement calls!
    mutable memory::ContentionMutex mutex{};

    std::unordered_map<std::uint64_t, BlasRecord> blases{};
    std::unordered_map<std::uint64_t, TlasRecord> tlases{};
    std::unordered_map<std::uint64_t, PendingScratchRecord> unsealed_scratch{};
    std::unordered_map<std::uint64_t, CompactionQueryRecord> compaction_queries{};
    std::unordered_map<std::uint64_t, RtPipelineRecord> pipelines{};
    std::unordered_map<Key128, RtPipelineHandle, Key128Hash> pipeline_cache{};
    std::unordered_map<std::uint64_t, SbtRecord> sbts{};

    std::atomic<std::uint64_t> next_blas_id{1};
    std::atomic<std::uint64_t> next_tlas_id{1};
    std::atomic<std::uint64_t> next_rtpso_id{1};
    std::atomic<std::uint64_t> next_sbt_id{1};
    std::atomic<std::uint64_t> next_query_id{1};
    std::atomic<std::uint64_t> next_scratch_token{1};
    std::atomic<std::uint64_t> next_retire_key{1};
    std::shared_ptr<std::atomic<bool>> alive_flag{std::make_shared<std::atomic<bool>>(true)};

    // Accounting
    std::uint64_t blas_bytes{0};
    std::uint64_t tlas_bytes{0};
    std::uint64_t sbt_bytes{0};
    std::atomic<std::uint64_t> scratch_bytes_allocated{0};
    std::atomic<std::uint64_t> scratch_bytes_in_flight{0};
    std::uint64_t uncompacted_bytes_total{0};
    std::uint64_t compacted_bytes_total{0};
    std::uint64_t compaction_bytes_saved{0};
    std::atomic<std::uint64_t> blas_builds{0};
    std::atomic<std::uint64_t> blas_updates{0};
    std::atomic<std::uint64_t> blas_compactions{0};
    std::atomic<std::uint64_t> blas_copies{0};
    std::atomic<std::uint64_t> tlas_builds{0};
    std::atomic<std::uint64_t> tlas_updates{0};
    std::atomic<std::uint64_t> dispatch_rays_calls{0};
    std::atomic<std::uint64_t> total_as_build_cpu_ns{0};
    std::atomic<std::uint64_t> total_dispatch_rays_cpu_ns{0};
    std::uint64_t rtpso_cache_hits{0};
    std::uint64_t rtpso_cache_misses{0};

    Impl(
        D3d12DeviceContext& dev,
        GpuMemoryManager& mem,
        memory::RetirementManager& ret,
        memory::ITimelineProvider& tl,
        const RaytracingConfig& cfg) noexcept
        : device(dev), gpu_memory(mem), retirement(ret), timelines(tl), config(cfg) {}

    ~Impl() noexcept {
        shutdown_internal();
    }

    [[nodiscard]] core::Status check_rt_supported() const noexcept {
        if (device.native_device5() == nullptr || device.capabilities().raytracing_tier < 10u) {
            core::CompatibilityDiagnostics::instance().record(
                core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
                core::ErrorCategory::UnsupportedFeature,
                "pz_graphics::RaytracingManager",
                "Hardware raytracing requires ID3D12Device5 and D3D12_RAYTRACING_TIER_1_0+");
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "Hardware DXR is not supported on this adapter/device"));
        }
        return core::Status{};
    }

    [[nodiscard]] core::Result<ComPtr<ID3D12GraphicsCommandList4>> query_cmd4(
        ID3D12GraphicsCommandList* cmd_list) const noexcept {
        if (cmd_list == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "ID3D12GraphicsCommandList is null"));
        }
        ComPtr<ID3D12GraphicsCommandList4> cmd4{};
        const HRESULT hr = cmd_list->QueryInterface(IID_PPV_ARGS(&cmd4));
        if (FAILED(hr) || !cmd4) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::UnsupportedFeature,
                "Command list does not support ID3D12GraphicsCommandList4 (DXR)",
                static_cast<std::uint32_t>(hr)));
        }
        return cmd4;
    }

    [[nodiscard]] core::Result<GpuResourceId> allocate_scratch_buffer(
        std::uint64_t raw_bytes,
        std::string_view debug_name) noexcept {
        const std::uint64_t req = (std::max<std::uint64_t>)(raw_bytes, kAsByteAlignment);
        const auto aligned = core::align_up(req, kAsByteAlignment);
        if (!aligned.has_value()) {
            return std::unexpected(aligned.error());
        }
        if (config.max_in_flight_scratch_bytes > 0u) {
            const std::uint64_t cur = scratch_bytes_in_flight.load(std::memory_order_acquire);
            if (cur + aligned.value() > config.max_in_flight_scratch_bytes) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfMemory,
                    "RaytracingManager max_in_flight_scratch_bytes limit exceeded"));
            }
        }
        auto buf = gpu_memory.create_buffer(GpuBufferDesc{
            .size = core::ByteSize{aligned.value()},
            .domain = GpuHeapDomain::DefaultDeviceLocal,
            .allow_uav = true,
            .use_placed_suballocation = false,
            .debug_name = debug_name,
            .initial_raytracing_as_state = false,
        });
        if (!buf.has_value()) {
            return std::unexpected(buf.error());
        }
        const auto info = gpu_memory.query_resource(buf.value());
        if (!info.has_value() || (info->gpu_va % kAsByteAlignment) != 0ULL) {
            (void)gpu_memory.retire_resource(buf.value(), {});
            return std::unexpected(core::Error::make(
                core::ErrorCategory::AlignmentViolation,
                "DXR scratch buffer GPU VA is not 256-byte aligned"));
        }
        scratch_bytes_allocated.fetch_add(aligned.value(), std::memory_order_relaxed);
        scratch_bytes_in_flight.fetch_add(aligned.value(), std::memory_order_relaxed);
        return buf.value();
    }

    void decrement_in_flight_scratch(std::uint64_t bytes) noexcept {
        if (bytes == 0) {
            return;
        }
        std::uint64_t cur = scratch_bytes_in_flight.load(std::memory_order_relaxed);
        while (true) {
            const std::uint64_t next = (cur >= bytes) ? (cur - bytes) : 0ULL;
            if (scratch_bytes_in_flight.compare_exchange_weak(
                    cur, next, std::memory_order_release, std::memory_order_relaxed)) {
                break;
            }
        }
    }

    core::Status retire_scratch_record_outside_lock(
        PendingScratchRecord&& rec,
        std::span<const memory::FenceDependency> deps) noexcept {
        if (rec.aux_upload_buffer_id.is_valid()) {
            (void)gpu_memory.retire_resource(rec.aux_upload_buffer_id, deps);
        }
        core::Status st{};
        if (rec.scratch_buffer_id.is_valid()) {
            st = gpu_memory.retire_resource(rec.scratch_buffer_id, deps);
        }
        if (rec.scratch_bytes > 0) {
            if (deps.empty()) {
                decrement_in_flight_scratch(rec.scratch_bytes);
            } else {
                const std::uint64_t key =
                    (0xA700'0000'0000'0000ULL) | next_retire_key.fetch_add(1, std::memory_order_relaxed);
                Impl* const raw = this;
                auto alive = alive_flag;
                const std::uint64_t bytes = rec.scratch_bytes;
                const auto r = retirement.retire(
                    key,
                    deps,
                    [raw, alive = std::move(alive), bytes]() noexcept {
                        if (alive->load(std::memory_order_acquire)) {
                            raw->decrement_in_flight_scratch(bytes);
                        }
                    });
                if (!r.has_value()) {
                    decrement_in_flight_scratch(bytes);
                }
            }
        }
        return st;
    }

    void shutdown_internal() noexcept {
        alive_flag->store(false, std::memory_order_release);

        std::vector<GpuResourceId> bufs_to_retire{};
        std::vector<ComPtr<ID3D12StateObject>> rtpsos_to_drop{};
        std::vector<ComPtr<ID3D12StateObjectProperties>> props_to_drop{};
        {
            std::unique_lock lock{mutex};
            for (auto& [k, b] : blases) {
                (void)k;
                if (b.buffer_id.is_valid()) bufs_to_retire.push_back(b.buffer_id);
            }
            blases.clear();
            blas_bytes = 0;

            for (auto& [k, t] : tlases) {
                (void)k;
                if (t.buffer_id.is_valid()) bufs_to_retire.push_back(t.buffer_id);
            }
            tlases.clear();
            tlas_bytes = 0;

            for (auto& [k, s] : sbts) {
                (void)k;
                if (s.alloc.buffer_id.is_valid()) bufs_to_retire.push_back(s.alloc.buffer_id);
            }
            sbts.clear();
            sbt_bytes = 0;

            for (auto& [k, sc] : unsealed_scratch) {
                (void)k;
                if (sc.scratch_buffer_id.is_valid()) bufs_to_retire.push_back(sc.scratch_buffer_id);
                if (sc.aux_upload_buffer_id.is_valid()) bufs_to_retire.push_back(sc.aux_upload_buffer_id);
            }
            unsealed_scratch.clear();
            scratch_bytes_in_flight.store(0, std::memory_order_release);

            for (auto& [k, q] : compaction_queries) {
                (void)k;
                if (q.uav_buffer_id.is_valid()) bufs_to_retire.push_back(q.uav_buffer_id);
                if (q.readback_buffer_id.is_valid()) bufs_to_retire.push_back(q.readback_buffer_id);
            }
            compaction_queries.clear();

            for (auto& [k, p] : pipelines) {
                (void)k;
                props_to_drop.push_back(std::move(p.properties));
                rtpsos_to_drop.push_back(std::move(p.state_object));
            }
            pipelines.clear();
            pipeline_cache.clear();
        }

        // Release COM state objects and GPU buffers strictly outside Level 0.69 mutex.
        props_to_drop.clear();
        rtpsos_to_drop.clear();
        for (const GpuResourceId bid : bufs_to_retire) {
            (void)gpu_memory.retire_resource(bid, {});
        }
    }
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void RaytracingManager::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

RaytracingManager::RaytracingManager(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

RaytracingManager::~RaytracingManager() noexcept = default;

core::Result<std::unique_ptr<RaytracingManager>> RaytracingManager::create(
    D3d12DeviceContext& device,
    GpuMemoryManager& gpu_memory,
    memory::RetirementManager& retirement,
    memory::ITimelineProvider& timelines,
    const RaytracingConfig& config) noexcept {
    if (device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "D3d12DeviceContext is not initialized"));
    }
    try {
        std::unique_ptr<Impl, ImplDeleter> impl(
            new Impl(device, gpu_memory, retirement, timelines, config));
        return std::unique_ptr<RaytracingManager>(new RaytracingManager(std::move(impl)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM creating RaytracingManager"));
    }
}

bool RaytracingManager::is_raytracing_supported() const noexcept {
    return impl_ && impl_->device.native_device5() != nullptr &&
           impl_->device.capabilities().raytracing_tier >= 10u;
}

bool RaytracingManager::is_inline_rayquery_supported() const noexcept {
    return impl_ && impl_->device.native_device5() != nullptr &&
           impl_->device.capabilities().raytracing_tier >= 11u;
}

std::uint32_t RaytracingManager::raytracing_tier() const noexcept {
    return impl_ ? impl_->device.capabilities().raytracing_tier : 0u;
}

core::Result<BlasBuildResult> RaytracingManager::build_blas(
    ID3D12GraphicsCommandList* cmd_list,
    const BlasBuildDesc& desc) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "RaytracingManager not initialized"));
    }
    if (const auto st = impl_->check_rt_supported(); !st.has_value()) {
        return std::unexpected(st.error());
    }
    auto cmd4_res = impl_->query_cmd4(cmd_list);
    if (!cmd4_res.has_value()) {
        return std::unexpected(cmd4_res.error());
    }
    auto geoms_res = build_d3d12_geometries(desc.geometries);
    if (!geoms_res.has_value()) {
        return std::unexpected(geoms_res.error());
    }

    const core::Timestamp t0 = core::MonotonicClock::now();

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
    inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    inputs.Flags = compute_build_flags(
        desc.allow_update, desc.allow_compaction, desc.prefer_fast_trace, desc.prefer_fast_build, false);
    inputs.NumDescs = static_cast<UINT>(geoms_res->size());
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.pGeometryDescs = geoms_res->data();

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
    impl_->device.native_device5()->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
    if (prebuild.ResultDataMaxSizeInBytes == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "GetRaytracingAccelerationStructurePrebuildInfo(BLAS) returned 0 bytes"));
    }

    const auto result_aligned = core::align_up(prebuild.ResultDataMaxSizeInBytes, kAsByteAlignment);
    const auto scratch_aligned = core::align_up(
        (std::max<std::uint64_t>)(prebuild.ScratchDataSizeInBytes, kAsByteAlignment),
        kAsByteAlignment);
    if (!result_aligned.has_value()) {
        return std::unexpected(result_aligned.error());
    }
    if (!scratch_aligned.has_value()) {
        return std::unexpected(scratch_aligned.error());
    }

    auto as_buf = impl_->gpu_memory.create_buffer(GpuBufferDesc{
        .size = core::ByteSize{result_aligned.value()},
        .domain = GpuHeapDomain::DefaultDeviceLocal,
        .allow_uav = true,
        .use_placed_suballocation = false,
        .debug_name = desc.debug_name.empty() ? std::string_view{"PZ_BLAS"} : std::string_view{desc.debug_name},
        .initial_raytracing_as_state = true,
    });
    if (!as_buf.has_value()) {
        return std::unexpected(as_buf.error());
    }
    const auto as_info = impl_->gpu_memory.query_resource(as_buf.value());
    if (!as_info.has_value() || (as_info->gpu_va % kAsByteAlignment) != 0ULL) {
        (void)impl_->gpu_memory.retire_resource(as_buf.value(), {});
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation, "BLAS GPU VA is not 256-byte aligned"));
    }

    auto scratch_buf = impl_->allocate_scratch_buffer(scratch_aligned.value(), "PZ_BLAS_Scratch");
    if (!scratch_buf.has_value()) {
        (void)impl_->gpu_memory.retire_resource(as_buf.value(), {});
        return std::unexpected(scratch_buf.error());
    }
    const auto scratch_info = impl_->gpu_memory.query_resource(scratch_buf.value());

    // Transition brand-new scratch buffer from COMMON -> UNORDERED_ACCESS before build.
    emit_transition_barrier(
        cmd4_res->Get(),
        scratch_info->resource,
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build_desc{};
    build_desc.DestAccelerationStructureData = as_info->gpu_va;
    build_desc.Inputs = inputs;
    build_desc.SourceAccelerationStructureData = 0;
    build_desc.ScratchAccelerationStructureData = scratch_info->gpu_va;

    cmd4_res->Get()->BuildRaytracingAccelerationStructure(&build_desc, 0, nullptr);
    // Mandatory post-build UAV barrier (ADR-049, Prevention Matrix #14).
    emit_uav_barrier(cmd4_res->Get(), as_info->resource);

    const BlasHandle handle{impl_->next_blas_id.fetch_add(1, std::memory_order_relaxed)};
    const std::uint64_t scratch_token = impl_->next_scratch_token.fetch_add(1, std::memory_order_relaxed);

    try {
        std::unique_lock lock{impl_->mutex};
        impl_->blases.emplace(
            handle.value(),
            Impl::BlasRecord{
                .handle = handle,
                .buffer_id = as_buf.value(),
                .gpu_va = as_info->gpu_va,
                .size_bytes = result_aligned.value(),
                .update_scratch_bytes = prebuild.UpdateScratchDataSizeInBytes,
                .geometry_count = static_cast<std::uint32_t>(geoms_res->size()),
                .allow_update = desc.allow_update,
                .allow_compaction = desc.allow_compaction,
                .prefer_fast_trace = desc.prefer_fast_trace,
                .prefer_fast_build = desc.prefer_fast_build,
                .is_compacted = false,
            });
        impl_->blas_bytes += result_aligned.value();
        impl_->unsealed_scratch.emplace(
            scratch_token,
            Impl::PendingScratchRecord{
                .token = scratch_token,
                .scratch_buffer_id = scratch_buf.value(),
                .aux_upload_buffer_id = GpuResourceId{},
                .scratch_bytes = scratch_aligned.value(),
                .is_compacted_source_blas = false,
            });
    } catch (const std::bad_alloc&) {
        (void)impl_->gpu_memory.retire_resource(as_buf.value(), {});
        (void)impl_->gpu_memory.retire_resource(scratch_buf.value(), {});
        impl_->decrement_in_flight_scratch(scratch_aligned.value());
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM tracking BLAS record"));
    }

    const std::uint64_t dt_ns =
        core::elapsed_between(t0, core::MonotonicClock::now()).nanoseconds;
    impl_->blas_builds.fetch_add(1, std::memory_order_relaxed);
    impl_->total_as_build_cpu_ns.fetch_add(dt_ns, std::memory_order_relaxed);

    return BlasBuildResult{
        .handle = handle,
        .scratch_token = scratch_token,
        .result_bytes = result_aligned.value(),
        .scratch_bytes = scratch_aligned.value(),
    };
}

core::Result<std::uint64_t> RaytracingManager::update_blas(
    ID3D12GraphicsCommandList* cmd_list,
    BlasHandle blas,
    std::span<const BlasTriangleGeometryDesc> updated_geometries) noexcept {
    if (!impl_ || !blas.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid BlasHandle"));
    }
    if (const auto st = impl_->check_rt_supported(); !st.has_value()) {
        return std::unexpected(st.error());
    }
    auto cmd4_res = impl_->query_cmd4(cmd_list);
    if (!cmd4_res.has_value()) {
        return std::unexpected(cmd4_res.error());
    }

    Impl::BlasRecord rec{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->blases.find(blas.value());
        if (it == impl_->blases.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "BlasHandle not found"));
        }
        rec = it->second;
    }

    if (!rec.allow_update) {
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
            core::ErrorCategory::InvalidState,
            "pz_graphics::RaytracingManager",
            "update_blas rejected: BLAS was not built with ALLOW_UPDATE");
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "cannot update BLAS created without allow_update"));
    }
    if (updated_geometries.size() != rec.geometry_count) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "update_blas geometry count must match original BLAS geometry count"));
    }

    auto geoms_res = build_d3d12_geometries(updated_geometries);
    if (!geoms_res.has_value()) {
        return std::unexpected(geoms_res.error());
    }

    const core::Timestamp t0 = core::MonotonicClock::now();

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
    inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    inputs.Flags = compute_build_flags(
        true, rec.allow_compaction, rec.prefer_fast_trace, rec.prefer_fast_build, true);
    inputs.NumDescs = static_cast<UINT>(geoms_res->size());
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.pGeometryDescs = geoms_res->data();

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
    impl_->device.native_device5()->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
    const std::uint64_t scratch_req = (std::max<std::uint64_t>)(
        (std::max<std::uint64_t>)(prebuild.UpdateScratchDataSizeInBytes, rec.update_scratch_bytes),
        kAsByteAlignment);
    const auto scratch_aligned = core::align_up(scratch_req, kAsByteAlignment);
    if (!scratch_aligned.has_value()) {
        return std::unexpected(scratch_aligned.error());
    }

    auto scratch_buf = impl_->allocate_scratch_buffer(scratch_aligned.value(), "PZ_BLAS_UpdateScratch");
    if (!scratch_buf.has_value()) {
        return std::unexpected(scratch_buf.error());
    }
    const auto scratch_info = impl_->gpu_memory.query_resource(scratch_buf.value());
    ID3D12Resource* const as_res = impl_->gpu_memory.native_resource(rec.buffer_id);
    if (as_res == nullptr) {
        (void)impl_->gpu_memory.retire_resource(scratch_buf.value(), {});
        impl_->decrement_in_flight_scratch(scratch_aligned.value());
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "BLAS backing resource is null"));
    }

    emit_transition_barrier(
        cmd4_res->Get(),
        scratch_info->resource,
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build_desc{};
    build_desc.DestAccelerationStructureData = rec.gpu_va;
    build_desc.SourceAccelerationStructureData = rec.gpu_va;
    build_desc.Inputs = inputs;
    build_desc.ScratchAccelerationStructureData = scratch_info->gpu_va;

    cmd4_res->Get()->BuildRaytracingAccelerationStructure(&build_desc, 0, nullptr);
    emit_uav_barrier(cmd4_res->Get(), as_res);

    const std::uint64_t scratch_token = impl_->next_scratch_token.fetch_add(1, std::memory_order_relaxed);
    try {
        std::unique_lock lock{impl_->mutex};
        impl_->unsealed_scratch.emplace(
            scratch_token,
            Impl::PendingScratchRecord{
                .token = scratch_token,
                .scratch_buffer_id = scratch_buf.value(),
                .aux_upload_buffer_id = GpuResourceId{},
                .scratch_bytes = scratch_aligned.value(),
                .is_compacted_source_blas = false,
            });
    } catch (const std::bad_alloc&) {
        (void)impl_->gpu_memory.retire_resource(scratch_buf.value(), {});
        impl_->decrement_in_flight_scratch(scratch_aligned.value());
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM tracking BLAS update scratch"));
    }

    const std::uint64_t dt_ns =
        core::elapsed_between(t0, core::MonotonicClock::now()).nanoseconds;
    impl_->blas_updates.fetch_add(1, std::memory_order_relaxed);
    impl_->total_as_build_cpu_ns.fetch_add(dt_ns, std::memory_order_relaxed);
    return scratch_token;
}

core::Result<BlasHandle> RaytracingManager::copy_blas(
    ID3D12GraphicsCommandList* cmd_list,
    BlasHandle source_blas,
    std::string_view debug_name) noexcept {
    if (!impl_ || !source_blas.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid source BlasHandle"));
    }
    if (const auto st = impl_->check_rt_supported(); !st.has_value()) {
        return std::unexpected(st.error());
    }
    auto cmd4_res = impl_->query_cmd4(cmd_list);
    if (!cmd4_res.has_value()) {
        return std::unexpected(cmd4_res.error());
    }

    Impl::BlasRecord src{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->blases.find(source_blas.value());
        if (it == impl_->blases.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "source BlasHandle not found"));
        }
        src = it->second;
    }

    auto dst_buf = impl_->gpu_memory.create_buffer(GpuBufferDesc{
        .size = core::ByteSize{src.size_bytes},
        .domain = GpuHeapDomain::DefaultDeviceLocal,
        .allow_uav = true,
        .use_placed_suballocation = false,
        .debug_name = debug_name.empty() ? std::string_view{"PZ_BLAS_Clone"} : debug_name,
        .initial_raytracing_as_state = true,
    });
    if (!dst_buf.has_value()) {
        return std::unexpected(dst_buf.error());
    }
    const auto dst_info = impl_->gpu_memory.query_resource(dst_buf.value());

    cmd4_res->Get()->CopyRaytracingAccelerationStructure(
        dst_info->gpu_va,
        src.gpu_va,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE);
    emit_uav_barrier(cmd4_res->Get(), dst_info->resource);

    const BlasHandle new_handle{impl_->next_blas_id.fetch_add(1, std::memory_order_relaxed)};
    try {
        std::unique_lock lock{impl_->mutex};
        Impl::BlasRecord dst = src;
        dst.handle = new_handle;
        dst.buffer_id = dst_buf.value();
        dst.gpu_va = dst_info->gpu_va;
        impl_->blases.emplace(new_handle.value(), std::move(dst));
        impl_->blas_bytes += src.size_bytes;
    } catch (const std::bad_alloc&) {
        (void)impl_->gpu_memory.retire_resource(dst_buf.value(), {});
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM recording cloned BLAS"));
    }

    impl_->blas_copies.fetch_add(1, std::memory_order_relaxed);
    return new_handle;
}

core::Result<TlasBuildResult> RaytracingManager::build_tlas(
    ID3D12GraphicsCommandList* cmd_list,
    const TlasBuildDesc& desc) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "RaytracingManager not initialized"));
    }
    if (const auto st = impl_->check_rt_supported(); !st.has_value()) {
        return std::unexpected(st.error());
    }
    auto cmd4_res = impl_->query_cmd4(cmd_list);
    if (!cmd4_res.has_value()) {
        return std::unexpected(cmd4_res.error());
    }

    const std::uint32_t inst_count = static_cast<std::uint32_t>(desc.instances.size());
    const std::uint32_t max_cap = (desc.max_instance_capacity > 0u)
                                      ? (std::max)(desc.max_instance_capacity, inst_count)
                                      : inst_count;
    if (max_cap == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "TLAS requires at least one instance or non-zero max_instance_capacity"));
    }

    // Resolve all BLAS GPU VAs under Level 0.69 mutex before buffer creation.
    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> d3d_instances{};
    try {
        d3d_instances.resize(inst_count);
        std::unique_lock lock{impl_->mutex};
        for (std::uint32_t i = 0; i < inst_count; ++i) {
            const auto& in = desc.instances[i];
            std::uint64_t blas_va = in.explicit_blas_gpu_va;
            if (in.blas.is_valid()) {
                const auto it = impl_->blases.find(in.blas.value());
                if (it == impl_->blases.end()) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidArgument,
                        "TLAS instance references unknown BlasHandle"));
                }
                blas_va = it->second.gpu_va;
            }
            if (blas_va == 0 || (blas_va % kAsByteAlignment) != 0ULL) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::AlignmentViolation,
                    "TLAS instance BLAS GPU VA must be non-zero and 256-byte aligned"));
            }
            auto& out = d3d_instances[i];
            std::memcpy(out.Transform, in.transform, sizeof(out.Transform));
            out.InstanceID = in.instance_id & 0x00FF'FFFFu;
            out.InstanceMask = in.instance_mask;
            out.InstanceContributionToHitGroupIndex = in.contribution_to_hit_group_index & 0x00FF'FFFFu;
            out.Flags = in.flags;
            out.AccelerationStructure = blas_va;
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM building TLAS instance descriptors"));
    }

    const core::Timestamp t0 = core::MonotonicClock::now();

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS prebuild_inputs{};
    prebuild_inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    prebuild_inputs.Flags = compute_build_flags(
        desc.allow_update, false, desc.prefer_fast_trace, desc.prefer_fast_build, false);
    prebuild_inputs.NumDescs = max_cap;
    prebuild_inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
    impl_->device.native_device5()->GetRaytracingAccelerationStructurePrebuildInfo(
        &prebuild_inputs, &prebuild);
    if (prebuild.ResultDataMaxSizeInBytes == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "GetRaytracingAccelerationStructurePrebuildInfo(TLAS) returned 0 bytes"));
    }

    const auto result_aligned = core::align_up(prebuild.ResultDataMaxSizeInBytes, kAsByteAlignment);
    const auto scratch_aligned = core::align_up(
        (std::max<std::uint64_t>)(prebuild.ScratchDataSizeInBytes, kAsByteAlignment),
        kAsByteAlignment);
    if (!result_aligned.has_value()) {
        return std::unexpected(result_aligned.error());
    }
    if (!scratch_aligned.has_value()) {
        return std::unexpected(scratch_aligned.error());
    }

    const std::uint64_t inst_buf_bytes = (std::max<std::uint64_t>)(
        static_cast<std::uint64_t>(inst_count) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
        sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
    auto inst_buf = impl_->gpu_memory.create_buffer(GpuBufferDesc{
        .size = core::ByteSize{inst_buf_bytes},
        .domain = GpuHeapDomain::Upload,
        .allow_uav = false,
        .use_placed_suballocation = false,
        .debug_name = "PZ_TLAS_InstancesUpload",
    });
    if (!inst_buf.has_value()) {
        return std::unexpected(inst_buf.error());
    }
    const auto inst_info = impl_->gpu_memory.query_resource(inst_buf.value());
    if (!inst_info.has_value() || inst_info->mapped_cpu_ptr == nullptr ||
        (inst_info->gpu_va % kInstanceDescAlignment) != 0ULL) {
        (void)impl_->gpu_memory.retire_resource(inst_buf.value(), {});
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "TLAS instance upload buffer is not 16-byte aligned or unmapped"));
    }
    if (!d3d_instances.empty()) {
        std::memcpy(
            inst_info->mapped_cpu_ptr,
            d3d_instances.data(),
            d3d_instances.size() * sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
    }

    auto as_buf = impl_->gpu_memory.create_buffer(GpuBufferDesc{
        .size = core::ByteSize{result_aligned.value()},
        .domain = GpuHeapDomain::DefaultDeviceLocal,
        .allow_uav = true,
        .use_placed_suballocation = false,
        .debug_name = desc.debug_name.empty() ? std::string_view{"PZ_TLAS"} : std::string_view{desc.debug_name},
        .initial_raytracing_as_state = true,
    });
    if (!as_buf.has_value()) {
        (void)impl_->gpu_memory.retire_resource(inst_buf.value(), {});
        return std::unexpected(as_buf.error());
    }
    const auto as_info = impl_->gpu_memory.query_resource(as_buf.value());

    auto scratch_buf = impl_->allocate_scratch_buffer(scratch_aligned.value(), "PZ_TLAS_Scratch");
    if (!scratch_buf.has_value()) {
        (void)impl_->gpu_memory.retire_resource(inst_buf.value(), {});
        (void)impl_->gpu_memory.retire_resource(as_buf.value(), {});
        return std::unexpected(scratch_buf.error());
    }
    const auto scratch_info = impl_->gpu_memory.query_resource(scratch_buf.value());

    emit_transition_barrier(
        cmd4_res->Get(),
        scratch_info->resource,
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS build_inputs = prebuild_inputs;
    build_inputs.NumDescs = inst_count;
    build_inputs.InstanceDescs = inst_info->gpu_va;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build_desc{};
    build_desc.DestAccelerationStructureData = as_info->gpu_va;
    build_desc.Inputs = build_inputs;
    build_desc.SourceAccelerationStructureData = 0;
    build_desc.ScratchAccelerationStructureData = scratch_info->gpu_va;

    cmd4_res->Get()->BuildRaytracingAccelerationStructure(&build_desc, 0, nullptr);
    emit_uav_barrier(cmd4_res->Get(), as_info->resource);

    const TlasHandle handle{impl_->next_tlas_id.fetch_add(1, std::memory_order_relaxed)};
    const std::uint64_t scratch_token = impl_->next_scratch_token.fetch_add(1, std::memory_order_relaxed);
    try {
        std::unique_lock lock{impl_->mutex};
        impl_->tlases.emplace(
            handle.value(),
            Impl::TlasRecord{
                .handle = handle,
                .buffer_id = as_buf.value(),
                .gpu_va = as_info->gpu_va,
                .size_bytes = result_aligned.value(),
                .update_scratch_bytes = prebuild.UpdateScratchDataSizeInBytes,
                .instance_count = inst_count,
                .max_instance_capacity = max_cap,
                .allow_update = desc.allow_update,
                .prefer_fast_trace = desc.prefer_fast_trace,
                .prefer_fast_build = desc.prefer_fast_build,
            });
        impl_->tlas_bytes += result_aligned.value();
        impl_->unsealed_scratch.emplace(
            scratch_token,
            Impl::PendingScratchRecord{
                .token = scratch_token,
                .scratch_buffer_id = scratch_buf.value(),
                .aux_upload_buffer_id = inst_buf.value(),
                .scratch_bytes = scratch_aligned.value(),
                .is_compacted_source_blas = false,
            });
    } catch (const std::bad_alloc&) {
        (void)impl_->gpu_memory.retire_resource(inst_buf.value(), {});
        (void)impl_->gpu_memory.retire_resource(as_buf.value(), {});
        (void)impl_->gpu_memory.retire_resource(scratch_buf.value(), {});
        impl_->decrement_in_flight_scratch(scratch_aligned.value());
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM recording TLAS"));
    }

    const std::uint64_t dt_ns =
        core::elapsed_between(t0, core::MonotonicClock::now()).nanoseconds;
    impl_->tlas_builds.fetch_add(1, std::memory_order_relaxed);
    impl_->total_as_build_cpu_ns.fetch_add(dt_ns, std::memory_order_relaxed);

    return TlasBuildResult{
        .handle = handle,
        .scratch_token = scratch_token,
        .result_bytes = result_aligned.value(),
        .scratch_bytes = scratch_aligned.value(),
    };
}

core::Result<std::uint64_t> RaytracingManager::update_tlas(
    ID3D12GraphicsCommandList* cmd_list,
    TlasHandle tlas,
    std::span<const TlasInstanceDesc> updated_instances) noexcept {
    if (!impl_ || !tlas.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid TlasHandle"));
    }
    if (const auto st = impl_->check_rt_supported(); !st.has_value()) {
        return std::unexpected(st.error());
    }
    auto cmd4_res = impl_->query_cmd4(cmd_list);
    if (!cmd4_res.has_value()) {
        return std::unexpected(cmd4_res.error());
    }

    Impl::TlasRecord rec{};
    std::vector<D3D12_RAYTRACING_INSTANCE_DESC> d3d_instances{};
    try {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->tlases.find(tlas.value());
        if (it == impl_->tlases.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "TlasHandle not found"));
        }
        rec = it->second;
        if (!rec.allow_update) {
            core::CompatibilityDiagnostics::instance().record(
                core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
                core::ErrorCategory::InvalidState,
                "pz_graphics::RaytracingManager",
                "update_tlas rejected: TLAS was not built with ALLOW_UPDATE");
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "cannot update TLAS created without allow_update"));
        }
        if (updated_instances.size() > rec.max_instance_capacity) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds,
                "update_tlas instance count exceeds max_instance_capacity"));
        }
        d3d_instances.resize(updated_instances.size());
        for (std::size_t i = 0; i < updated_instances.size(); ++i) {
            const auto& in = updated_instances[i];
            std::uint64_t blas_va = in.explicit_blas_gpu_va;
            if (in.blas.is_valid()) {
                const auto bit = impl_->blases.find(in.blas.value());
                if (bit == impl_->blases.end()) {
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::InvalidArgument,
                        "update_tlas instance references unknown BlasHandle"));
                }
                blas_va = bit->second.gpu_va;
            }
            if (blas_va == 0 || (blas_va % kAsByteAlignment) != 0ULL) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::AlignmentViolation,
                    "update_tlas instance BLAS GPU VA must be non-zero and 256-byte aligned"));
            }
            auto& out = d3d_instances[i];
            std::memcpy(out.Transform, in.transform, sizeof(out.Transform));
            out.InstanceID = in.instance_id & 0x00FF'FFFFu;
            out.InstanceMask = in.instance_mask;
            out.InstanceContributionToHitGroupIndex = in.contribution_to_hit_group_index & 0x00FF'FFFFu;
            out.Flags = in.flags;
            out.AccelerationStructure = blas_va;
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM building TLAS update instances"));
    }

    const core::Timestamp t0 = core::MonotonicClock::now();

    const std::uint32_t new_count = static_cast<std::uint32_t>(d3d_instances.size());
    const std::uint64_t inst_buf_bytes = (std::max<std::uint64_t>)(
        static_cast<std::uint64_t>(new_count) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
        sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
    auto inst_buf = impl_->gpu_memory.create_buffer(GpuBufferDesc{
        .size = core::ByteSize{inst_buf_bytes},
        .domain = GpuHeapDomain::Upload,
        .allow_uav = false,
        .use_placed_suballocation = false,
        .debug_name = "PZ_TLAS_UpdateInstancesUpload",
    });
    if (!inst_buf.has_value()) {
        return std::unexpected(inst_buf.error());
    }
    const auto inst_info = impl_->gpu_memory.query_resource(inst_buf.value());
    if (!inst_info.has_value() || inst_info->mapped_cpu_ptr == nullptr ||
        (inst_info->gpu_va % kInstanceDescAlignment) != 0ULL) {
        (void)impl_->gpu_memory.retire_resource(inst_buf.value(), {});
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "TLAS update instance buffer is not 16-byte aligned"));
    }
    if (!d3d_instances.empty()) {
        std::memcpy(
            inst_info->mapped_cpu_ptr,
            d3d_instances.data(),
            d3d_instances.size() * sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
    }

    // D3D12 PERFORM_UPDATE requires matching NumDescs on TLAS; if instance count changed,
    // fall back cleanly to an in-place full TLAS rebuild within the same capacity buffer.
    const bool can_perform_update = (new_count == rec.instance_count && new_count > 0u);
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
    inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    inputs.Flags = compute_build_flags(
        true, false, rec.prefer_fast_trace, rec.prefer_fast_build, can_perform_update);
    inputs.NumDescs = new_count;
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.InstanceDescs = inst_info->gpu_va;

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
    impl_->device.native_device5()->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
    const std::uint64_t scratch_req = can_perform_update
                                          ? (std::max<std::uint64_t>)(prebuild.UpdateScratchDataSizeInBytes,
                                                                      rec.update_scratch_bytes)
                                          : prebuild.ScratchDataSizeInBytes;
    const auto scratch_aligned = core::align_up(
        (std::max<std::uint64_t>)(scratch_req, kAsByteAlignment), kAsByteAlignment);
    if (!scratch_aligned.has_value()) {
        (void)impl_->gpu_memory.retire_resource(inst_buf.value(), {});
        return std::unexpected(scratch_aligned.error());
    }

    auto scratch_buf = impl_->allocate_scratch_buffer(scratch_aligned.value(), "PZ_TLAS_UpdateScratch");
    if (!scratch_buf.has_value()) {
        (void)impl_->gpu_memory.retire_resource(inst_buf.value(), {});
        return std::unexpected(scratch_buf.error());
    }
    const auto scratch_info = impl_->gpu_memory.query_resource(scratch_buf.value());
    ID3D12Resource* const as_res = impl_->gpu_memory.native_resource(rec.buffer_id);
    if (as_res == nullptr) {
        (void)impl_->gpu_memory.retire_resource(inst_buf.value(), {});
        (void)impl_->gpu_memory.retire_resource(scratch_buf.value(), {});
        impl_->decrement_in_flight_scratch(scratch_aligned.value());
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "TLAS backing resource is null"));
    }

    emit_transition_barrier(
        cmd4_res->Get(),
        scratch_info->resource,
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build_desc{};
    build_desc.DestAccelerationStructureData = rec.gpu_va;
    build_desc.SourceAccelerationStructureData = can_perform_update ? rec.gpu_va : 0ULL;
    build_desc.Inputs = inputs;
    build_desc.ScratchAccelerationStructureData = scratch_info->gpu_va;

    cmd4_res->Get()->BuildRaytracingAccelerationStructure(&build_desc, 0, nullptr);
    emit_uav_barrier(cmd4_res->Get(), as_res);

    const std::uint64_t scratch_token = impl_->next_scratch_token.fetch_add(1, std::memory_order_relaxed);
    try {
        std::unique_lock lock{impl_->mutex};
        if (const auto it = impl_->tlases.find(tlas.value()); it != impl_->tlases.end()) {
            it->second.instance_count = new_count;
        }
        impl_->unsealed_scratch.emplace(
            scratch_token,
            Impl::PendingScratchRecord{
                .token = scratch_token,
                .scratch_buffer_id = scratch_buf.value(),
                .aux_upload_buffer_id = inst_buf.value(),
                .scratch_bytes = scratch_aligned.value(),
                .is_compacted_source_blas = false,
            });
    } catch (const std::bad_alloc&) {
        (void)impl_->gpu_memory.retire_resource(inst_buf.value(), {});
        (void)impl_->gpu_memory.retire_resource(scratch_buf.value(), {});
        impl_->decrement_in_flight_scratch(scratch_aligned.value());
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM tracking TLAS update scratch"));
    }

    const std::uint64_t dt_ns =
        core::elapsed_between(t0, core::MonotonicClock::now()).nanoseconds;
    impl_->tlas_updates.fetch_add(1, std::memory_order_relaxed);
    impl_->total_as_build_cpu_ns.fetch_add(dt_ns, std::memory_order_relaxed);
    return scratch_token;
}

core::Result<CompactionQueryHandle> RaytracingManager::record_blas_compaction_query(
    ID3D12GraphicsCommandList* cmd_list,
    BlasHandle blas) noexcept {
    if (!impl_ || !blas.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid BlasHandle for compaction query"));
    }
    if (const auto st = impl_->check_rt_supported(); !st.has_value()) {
        return std::unexpected(st.error());
    }
    auto cmd4_res = impl_->query_cmd4(cmd_list);
    if (!cmd4_res.has_value()) {
        return std::unexpected(cmd4_res.error());
    }

    Impl::BlasRecord rec{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->blases.find(blas.value());
        if (it == impl_->blases.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "BlasHandle not found"));
        }
        rec = it->second;
    }

    if (!rec.allow_compaction) {
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
            core::ErrorCategory::InvalidState,
            "pz_graphics::RaytracingManager",
            "record_blas_compaction_query rejected: BLAS was not built with ALLOW_COMPACTION");
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "BLAS was not created with allow_compaction"));
    }

    auto uav_buf = impl_->gpu_memory.create_buffer(GpuBufferDesc{
        .size = core::ByteSize{256u},
        .domain = GpuHeapDomain::DefaultDeviceLocal,
        .allow_uav = true,
        .use_placed_suballocation = false,
        .debug_name = "PZ_BLAS_CompactionInfoUAV",
    });
    if (!uav_buf.has_value()) {
        return std::unexpected(uav_buf.error());
    }

    auto rb_buf = impl_->gpu_memory.create_buffer(GpuBufferDesc{
        .size = core::ByteSize{256u},
        .domain = GpuHeapDomain::Readback,
        .allow_uav = false,
        .use_placed_suballocation = false,
        .debug_name = "PZ_BLAS_CompactionInfoReadback",
    });
    if (!rb_buf.has_value()) {
        (void)impl_->gpu_memory.retire_resource(uav_buf.value(), {});
        return std::unexpected(rb_buf.error());
    }

    const auto uav_info = impl_->gpu_memory.query_resource(uav_buf.value());
    const auto rb_info = impl_->gpu_memory.query_resource(rb_buf.value());

    emit_transition_barrier(
        cmd4_res->Get(),
        uav_info->resource,
        D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC pb{};
    pb.DestBuffer = uav_info->gpu_va;
    pb.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
    const D3D12_GPU_VIRTUAL_ADDRESS src_va = rec.gpu_va;
    cmd4_res->Get()->EmitRaytracingAccelerationStructurePostbuildInfo(&pb, 1, &src_va);

    emit_transition_barrier(
        cmd4_res->Get(),
        uav_info->resource,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_COPY_SOURCE);
    cmd4_res->Get()->CopyBufferRegion(rb_info->resource, 0, uav_info->resource, 0, sizeof(std::uint64_t));

    const CompactionQueryHandle qh{impl_->next_query_id.fetch_add(1, std::memory_order_relaxed)};
    try {
        std::unique_lock lock{impl_->mutex};
        impl_->compaction_queries.emplace(
            qh.value(),
            Impl::CompactionQueryRecord{
                .handle = qh,
                .source_blas = blas,
                .uav_buffer_id = uav_buf.value(),
                .readback_buffer_id = rb_buf.value(),
                .query_fence = {},
                .sealed = false,
            });
    } catch (const std::bad_alloc&) {
        (void)impl_->gpu_memory.retire_resource(uav_buf.value(), {});
        (void)impl_->gpu_memory.retire_resource(rb_buf.value(), {});
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM storing compaction query"));
    }
    return qh;
}

core::Status RaytracingManager::seal_compaction_query(
    CompactionQueryHandle query,
    memory::FenceDependency query_fence) noexcept {
    if (!impl_ || !query.is_valid() || !query_fence.domain.is_valid() ||
        query_fence.required_epoch == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid CompactionQueryHandle or FenceDependency"));
    }
    std::unique_lock lock{impl_->mutex};
    const auto it = impl_->compaction_queries.find(query.value());
    if (it == impl_->compaction_queries.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "CompactionQueryHandle not found"));
    }
    it->second.query_fence = query_fence;
    it->second.sealed = true;
    return core::Status{};
}

core::Result<CompactionResult> RaytracingManager::compact_blas_after_fence(
    ID3D12GraphicsCommandList* cmd_list,
    CompactionQueryHandle query,
    std::span<const memory::FenceDependency> compact_copy_deps) noexcept {
    if (!impl_ || !query.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid CompactionQueryHandle"));
    }
    if (const auto st = impl_->check_rt_supported(); !st.has_value()) {
        return std::unexpected(st.error());
    }
    auto cmd4_res = impl_->query_cmd4(cmd_list);
    if (!cmd4_res.has_value()) {
        return std::unexpected(cmd4_res.error());
    }

    // Phase 1: Validate query fence completion BEFORE touching readback memory (ADR-049).
    Impl::CompactionQueryRecord qrec{};
    Impl::BlasRecord src_blas{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto qit = impl_->compaction_queries.find(query.value());
        if (qit == impl_->compaction_queries.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "CompactionQueryHandle not found"));
        }
        if (!qit->second.sealed) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "compaction query has not been sealed with a submission FenceDependency"));
        }
        const auto completed = impl_->timelines.completed_epoch(qit->second.query_fence.domain);
        if (!completed.has_value() || completed.value() < qit->second.query_fence.required_epoch) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "compaction query fence has not yet completed on GPU; readback blocked"));
        }
        const auto bit = impl_->blases.find(qit->second.source_blas.value());
        if (bit == impl_->blases.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidState,
                "source BLAS for compaction query no longer exists"));
        }
        qrec = qit->second;
        src_blas = bit->second;
    }

    const auto rb_info = impl_->gpu_memory.query_resource(qrec.readback_buffer_id);
    if (!rb_info.has_value() || rb_info->mapped_cpu_ptr == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "compaction readback buffer is unavailable"));
    }
    std::uint64_t raw_compacted_bytes = 0;
    std::memcpy(&raw_compacted_bytes, rb_info->mapped_cpu_ptr, sizeof(raw_compacted_bytes));
    if (raw_compacted_bytes == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "compaction postbuild query reported 0 compacted bytes"));
    }
    const auto compacted_aligned = core::align_up(raw_compacted_bytes, kAsByteAlignment);
    if (!compacted_aligned.has_value()) {
        return std::unexpected(compacted_aligned.error());
    }

    auto dst_buf = impl_->gpu_memory.create_buffer(GpuBufferDesc{
        .size = core::ByteSize{compacted_aligned.value()},
        .domain = GpuHeapDomain::DefaultDeviceLocal,
        .allow_uav = true,
        .use_placed_suballocation = false,
        .debug_name = "PZ_BLAS_Compacted",
        .initial_raytracing_as_state = true,
    });
    if (!dst_buf.has_value()) {
        return std::unexpected(dst_buf.error());
    }
    const auto dst_info = impl_->gpu_memory.query_resource(dst_buf.value());

    cmd4_res->Get()->CopyRaytracingAccelerationStructure(
        dst_info->gpu_va,
        src_blas.gpu_va,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
    emit_uav_barrier(cmd4_res->Get(), dst_info->resource);

    const BlasHandle new_handle{impl_->next_blas_id.fetch_add(1, std::memory_order_relaxed)};
    const std::uint64_t saved =
        (src_blas.size_bytes > compacted_aligned.value())
            ? (src_blas.size_bytes - compacted_aligned.value())
            : 0ULL;
    std::uint64_t pending_token = 0;

    try {
        std::unique_lock lock{impl_->mutex};
        impl_->compaction_queries.erase(query.value());
        impl_->blases.erase(src_blas.handle.value());
        if (impl_->blas_bytes >= src_blas.size_bytes) {
            impl_->blas_bytes -= src_blas.size_bytes;
        } else {
            impl_->blas_bytes = 0;
        }
        Impl::BlasRecord compacted = src_blas;
        compacted.handle = new_handle;
        compacted.buffer_id = dst_buf.value();
        compacted.gpu_va = dst_info->gpu_va;
        compacted.size_bytes = compacted_aligned.value();
        compacted.allow_compaction = false;
        compacted.is_compacted = true;
        impl_->blases.emplace(new_handle.value(), std::move(compacted));
        impl_->blas_bytes += compacted_aligned.value();
        impl_->uncompacted_bytes_total += src_blas.size_bytes;
        impl_->compacted_bytes_total += compacted_aligned.value();
        impl_->compaction_bytes_saved += saved;

        if (compact_copy_deps.empty()) {
            pending_token = impl_->next_scratch_token.fetch_add(1, std::memory_order_relaxed);
            impl_->unsealed_scratch.emplace(
                pending_token,
                Impl::PendingScratchRecord{
                    .token = pending_token,
                    .scratch_buffer_id = src_blas.buffer_id,
                    .aux_upload_buffer_id = GpuResourceId{},
                    .scratch_bytes = 0,
                    .is_compacted_source_blas = true,
                });
        }
    } catch (const std::bad_alloc&) {
        (void)impl_->gpu_memory.retire_resource(dst_buf.value(), {});
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM recording compacted BLAS"));
    }

    // Query UAV + Readback buffers already completed on query_fence; reclaim immediately.
    (void)impl_->gpu_memory.retire_resource(qrec.uav_buffer_id, {});
    (void)impl_->gpu_memory.retire_resource(qrec.readback_buffer_id, {});

    if (!compact_copy_deps.empty()) {
        (void)impl_->gpu_memory.retire_resource(src_blas.buffer_id, compact_copy_deps);
    }

    impl_->blas_compactions.fetch_add(1, std::memory_order_relaxed);

    return CompactionResult{
        .compacted_blas = new_handle,
        .original_bytes = src_blas.size_bytes,
        .compacted_bytes = compacted_aligned.value(),
        .bytes_saved = saved,
        .pending_retire_token = pending_token,
    };
}

core::Status RaytracingManager::seal_scratch_allocation(
    std::uint64_t scratch_token,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || scratch_token == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid scratch token"));
    }
    Impl::PendingScratchRecord rec{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->unsealed_scratch.find(scratch_token);
        if (it == impl_->unsealed_scratch.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "scratch token not found or already sealed"));
        }
        rec = std::move(it->second);
        impl_->unsealed_scratch.erase(it);
    }
    return impl_->retire_scratch_record_outside_lock(std::move(rec), deps);
}

core::Status RaytracingManager::seal_pending_submissions(
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "RaytracingManager not initialized"));
    }
    std::vector<Impl::PendingScratchRecord> pending{};
    {
        std::unique_lock lock{impl_->mutex};
        pending.reserve(impl_->unsealed_scratch.size());
        for (auto& [k, rec] : impl_->unsealed_scratch) {
            (void)k;
            pending.push_back(std::move(rec));
        }
        impl_->unsealed_scratch.clear();
    }
    core::Status first_err{};
    for (auto& rec : pending) {
        const auto st = impl_->retire_scratch_record_outside_lock(std::move(rec), deps);
        if (!st.has_value() && first_err.has_value()) {
            first_err = st;
        }
    }
    return first_err;
}

core::Result<RtPipelineHandle> RaytracingManager::create_state_object(
    const RtStateObjectDesc& desc) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "RaytracingManager not initialized"));
    }
    if (const auto st = impl_->check_rt_supported(); !st.has_value()) {
        return std::unexpected(st.error());
    }
    if (desc.dxil_library_bytes.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "RTPSO requires non-empty DXIL library bytes"));
    }
    if (desc.global_root_signature == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "RTPSO requires non-null global_root_signature"));
    }
    if (desc.max_payload_bytes == 0u || desc.max_payload_bytes > kMaxRtPayloadBytes) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "RTPSO max_payload_bytes must be in [1, 128]"));
    }
    if (desc.max_attribute_bytes == 0u || desc.max_attribute_bytes > kMaxRtAttributeBytes) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "RTPSO max_attribute_bytes must be in [1, 32]"));
    }
    if (desc.max_recursion_depth == 0u || desc.max_recursion_depth > kMaxRtRecursionDepth) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "RTPSO max_recursion_depth must be in [1, 31]"));
    }

    const Key128 key = compute_rtpso_key(desc);
    if (impl_->config.enable_rtpso_cache) {
        std::unique_lock lock{impl_->mutex};
        if (const auto it = impl_->pipeline_cache.find(key); it != impl_->pipeline_cache.end()) {
            ++impl_->rtpso_cache_hits;
            return it->second;
        }
    }

    // Build D3D12 state object subobjects strictly outside mutex (ADR-049).
    try {
        std::vector<D3D12_EXPORT_DESC> exports{};
        exports.reserve(desc.export_names.size());
        for (const auto& name : desc.export_names) {
            D3D12_EXPORT_DESC ed{};
            ed.Name = name.c_str();
            ed.ExportToRename = nullptr;
            ed.Flags = D3D12_EXPORT_FLAG_NONE;
            exports.push_back(ed);
        }

        D3D12_DXIL_LIBRARY_DESC lib_desc{};
        lib_desc.DXILLibrary.pShaderBytecode = desc.dxil_library_bytes.data();
        lib_desc.DXILLibrary.BytecodeLength = desc.dxil_library_bytes.size();
        lib_desc.NumExports = static_cast<UINT>(exports.size());
        lib_desc.pExports = exports.empty() ? nullptr : exports.data();

        std::vector<D3D12_HIT_GROUP_DESC> hit_groups{};
        hit_groups.reserve(desc.hit_groups.size());
        for (const auto& hg : desc.hit_groups) {
            D3D12_HIT_GROUP_DESC d{};
            d.HitGroupExport = hg.name.c_str();
            d.Type = hg.procedural ? D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE
                                   : D3D12_HIT_GROUP_TYPE_TRIANGLES;
            d.AnyHitShaderImport = hg.any_hit_export.empty() ? nullptr : hg.any_hit_export.c_str();
            d.ClosestHitShaderImport =
                hg.closest_hit_export.empty() ? nullptr : hg.closest_hit_export.c_str();
            d.IntersectionShaderImport =
                hg.intersection_export.empty() ? nullptr : hg.intersection_export.c_str();
            hit_groups.push_back(d);
        }

        D3D12_RAYTRACING_SHADER_CONFIG shader_cfg{};
        shader_cfg.MaxPayloadSizeInBytes = desc.max_payload_bytes;
        shader_cfg.MaxAttributeSizeInBytes = desc.max_attribute_bytes;

        D3D12_GLOBAL_ROOT_SIGNATURE global_rs{};
        global_rs.pGlobalRootSignature = desc.global_root_signature;

        D3D12_RAYTRACING_PIPELINE_CONFIG pipe_cfg{};
        pipe_cfg.MaxTraceRecursionDepth = desc.max_recursion_depth;

        std::vector<D3D12_STATE_SUBOBJECT> subobjects{};
        subobjects.reserve(4u + hit_groups.size());

        subobjects.push_back(D3D12_STATE_SUBOBJECT{
            .Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY,
            .pDesc = &lib_desc,
        });
        for (const auto& hg : hit_groups) {
            subobjects.push_back(D3D12_STATE_SUBOBJECT{
                .Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP,
                .pDesc = &hg,
            });
        }
        subobjects.push_back(D3D12_STATE_SUBOBJECT{
            .Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG,
            .pDesc = &shader_cfg,
        });
        subobjects.push_back(D3D12_STATE_SUBOBJECT{
            .Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE,
            .pDesc = &global_rs,
        });
        subobjects.push_back(D3D12_STATE_SUBOBJECT{
            .Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG,
            .pDesc = &pipe_cfg,
        });

        D3D12_STATE_OBJECT_DESC so_desc{};
        so_desc.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
        so_desc.NumSubobjects = static_cast<UINT>(subobjects.size());
        so_desc.pSubobjects = subobjects.data();

        ComPtr<ID3D12StateObject> state_obj{};
        const HRESULT hr = impl_->device.native_device5()->CreateStateObject(
            &so_desc, IID_PPV_ARGS(&state_obj));
        if (FAILED(hr) || !state_obj) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "ID3D12Device5::CreateStateObject failed",
                static_cast<std::uint32_t>(hr)));
        }

        ComPtr<ID3D12StateObjectProperties> props{};
        const HRESULT phr = state_obj.As(&props);
        if (FAILED(phr) || !props) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32,
                "ID3D12StateObject::QueryInterface(ID3D12StateObjectProperties) failed",
                static_cast<std::uint32_t>(phr)));
        }

        const RtPipelineHandle handle{impl_->next_rtpso_id.fetch_add(1, std::memory_order_relaxed)};
        {
            std::unique_lock lock{impl_->mutex};
            if (impl_->config.enable_rtpso_cache) {
                if (const auto it = impl_->pipeline_cache.find(key);
                    it != impl_->pipeline_cache.end()) {
                    ++impl_->rtpso_cache_hits;
                    return it->second;
                }
            }
            impl_->pipelines.emplace(
                handle.value(),
                Impl::RtPipelineRecord{
                    .handle = handle,
                    .key = key,
                    .state_object = std::move(state_obj),
                    .properties = std::move(props),
                });
            if (impl_->config.enable_rtpso_cache) {
                impl_->pipeline_cache.emplace(key, handle);
            }
            ++impl_->rtpso_cache_misses;
        }
        return handle;
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM creating RTPSO"));
    }
}

core::Result<SbtAllocation> RaytracingManager::build_shader_binding_table(
    const SbtBuildDesc& desc) noexcept {
    if (!impl_ || !desc.pipeline.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid RtPipelineHandle for SBT"));
    }
    if (desc.raygen_record.export_name.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "SBT requires non-empty raygen export name"));
    }

    // Strict 64 B table alignment and 32 B record stride validation (ADR-049, Prevention Matrix #14).
    const bool bad_table_align =
        desc.raygen_table_alignment == 0u || (desc.raygen_table_alignment % kSbtTableAlignment) != 0u ||
        desc.miss_table_alignment == 0u || (desc.miss_table_alignment % kSbtTableAlignment) != 0u ||
        desc.hit_group_table_alignment == 0u || (desc.hit_group_table_alignment % kSbtTableAlignment) != 0u;
    const bool bad_stride =
        desc.miss_record_stride < kShaderIdentifierSizeBytes ||
        (desc.miss_record_stride % kSbtRecordAlignment) != 0u ||
        desc.hit_group_record_stride < kShaderIdentifierSizeBytes ||
        (desc.hit_group_record_stride % kSbtRecordAlignment) != 0u;
    if (bad_table_align || bad_stride) {
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedGraphicsCommandOrState,
            core::ErrorCategory::AlignmentViolation,
            "pz_graphics::RaytracingManager",
            "SBT alignment violation: table bases must be 64B-aligned and record strides 32B-aligned");
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "SBT requires 64-byte table base alignment and 32-byte record stride alignment"));
    }

    for (const auto& m : desc.miss_records) {
        if (kShaderIdentifierSizeBytes + m.local_root_args.size() > desc.miss_record_stride) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "SBT miss record exceeds miss_record_stride"));
        }
    }
    for (const auto& hg : desc.hit_group_records) {
        if (kShaderIdentifierSizeBytes + hg.local_root_args.size() > desc.hit_group_record_stride) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "SBT hit-group record exceeds hit_group_record_stride"));
        }
    }

    ComPtr<ID3D12StateObjectProperties> props{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->pipelines.find(desc.pipeline.value());
        if (it == impl_->pipelines.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "RtPipelineHandle not found"));
        }
        props = it->second.properties;
    }

    const void* const rg_id = props->GetShaderIdentifier(desc.raygen_record.export_name.c_str());
    if (rg_id == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "SBT raygen export identifier not found in state object"));
    }

    std::vector<const void*> miss_ids{};
    std::vector<const void*> hg_ids{};
    try {
        miss_ids.reserve(desc.miss_records.size());
        for (const auto& m : desc.miss_records) {
            const void* id = props->GetShaderIdentifier(m.export_name.c_str());
            if (id == nullptr) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "SBT miss export identifier not found in state object"));
            }
            miss_ids.push_back(id);
        }
        hg_ids.reserve(desc.hit_group_records.size());
        for (const auto& hg : desc.hit_group_records) {
            const void* id = props->GetShaderIdentifier(hg.export_name.c_str());
            if (id == nullptr) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::InvalidArgument,
                    "SBT hit-group export identifier not found in state object"));
            }
            hg_ids.push_back(id);
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM gathering SBT shader identifiers"));
    }

    const auto rg_size_res = core::align_up(
        kShaderIdentifierSizeBytes + desc.raygen_record.local_root_args.size(),
        kSbtRecordAlignment);
    if (!rg_size_res.has_value()) {
        return std::unexpected(rg_size_res.error());
    }
    const std::uint64_t rg_size = rg_size_res.value();

    const auto miss_off_res = core::align_up(rg_size, desc.miss_table_alignment);
    if (!miss_off_res.has_value()) {
        return std::unexpected(miss_off_res.error());
    }
    const std::uint64_t miss_off = miss_off_res.value();
    const std::uint64_t miss_size =
        static_cast<std::uint64_t>(desc.miss_records.size()) * desc.miss_record_stride;

    const auto hg_off_res = core::align_up(miss_off + miss_size, desc.hit_group_table_alignment);
    if (!hg_off_res.has_value()) {
        return std::unexpected(hg_off_res.error());
    }
    const std::uint64_t hg_off = hg_off_res.value();
    const std::uint64_t hg_size =
        static_cast<std::uint64_t>(desc.hit_group_records.size()) * desc.hit_group_record_stride;

    const auto total_res = core::align_up(hg_off + hg_size, kAsByteAlignment);
    if (!total_res.has_value()) {
        return std::unexpected(total_res.error());
    }
    const std::uint64_t total_bytes = total_res.value();

    auto sbt_buf = impl_->gpu_memory.create_buffer(GpuBufferDesc{
        .size = core::ByteSize{total_bytes},
        .domain = GpuHeapDomain::Upload,
        .allow_uav = false,
        .use_placed_suballocation = false,
        .debug_name = desc.debug_name.empty() ? std::string_view{"PZ_DXR_SBT"} : std::string_view{desc.debug_name},
    });
    if (!sbt_buf.has_value()) {
        return std::unexpected(sbt_buf.error());
    }
    const auto buf_info = impl_->gpu_memory.query_resource(sbt_buf.value());
    if (!buf_info.has_value() || buf_info->mapped_cpu_ptr == nullptr ||
        (buf_info->gpu_va % kSbtTableAlignment) != 0ULL) {
        (void)impl_->gpu_memory.retire_resource(sbt_buf.value(), {});
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "SBT upload buffer GPU VA is not 64-byte aligned"));
    }

    std::memset(buf_info->mapped_cpu_ptr, 0, static_cast<std::size_t>(total_bytes));
    // Write RayGen record
    std::memcpy(buf_info->mapped_cpu_ptr, rg_id, kShaderIdentifierSizeBytes);
    if (!desc.raygen_record.local_root_args.empty()) {
        std::memcpy(
            buf_info->mapped_cpu_ptr + kShaderIdentifierSizeBytes,
            desc.raygen_record.local_root_args.data(),
            desc.raygen_record.local_root_args.size());
    }
    // Write Miss records
    for (std::size_t i = 0; i < desc.miss_records.size(); ++i) {
        std::byte* dst = buf_info->mapped_cpu_ptr + miss_off +
                         static_cast<std::uint64_t>(i) * desc.miss_record_stride;
        std::memcpy(dst, miss_ids[i], kShaderIdentifierSizeBytes);
        if (!desc.miss_records[i].local_root_args.empty()) {
            std::memcpy(
                dst + kShaderIdentifierSizeBytes,
                desc.miss_records[i].local_root_args.data(),
                desc.miss_records[i].local_root_args.size());
        }
    }
    // Write HitGroup records
    for (std::size_t i = 0; i < desc.hit_group_records.size(); ++i) {
        std::byte* dst = buf_info->mapped_cpu_ptr + hg_off +
                         static_cast<std::uint64_t>(i) * desc.hit_group_record_stride;
        std::memcpy(dst, hg_ids[i], kShaderIdentifierSizeBytes);
        if (!desc.hit_group_records[i].local_root_args.empty()) {
            std::memcpy(
                dst + kShaderIdentifierSizeBytes,
                desc.hit_group_records[i].local_root_args.data(),
                desc.hit_group_records[i].local_root_args.size());
        }
    }

    const SbtHandle handle{impl_->next_sbt_id.fetch_add(1, std::memory_order_relaxed)};
    const SbtAllocation alloc{
        .handle = handle,
        .buffer_id = sbt_buf.value(),
        .raygen_gpu_va = buf_info->gpu_va,
        .raygen_size_bytes = rg_size,
        .miss_gpu_va = (miss_size > 0) ? (buf_info->gpu_va + miss_off) : 0ULL,
        .miss_size_bytes = miss_size,
        .miss_stride_bytes = (miss_size > 0) ? desc.miss_record_stride : 0ULL,
        .hit_group_gpu_va = (hg_size > 0) ? (buf_info->gpu_va + hg_off) : 0ULL,
        .hit_group_size_bytes = hg_size,
        .hit_group_stride_bytes = (hg_size > 0) ? desc.hit_group_record_stride : 0ULL,
        .total_bytes = total_bytes,
    };

    try {
        std::unique_lock lock{impl_->mutex};
        impl_->sbts.emplace(handle.value(), Impl::SbtRecord{.alloc = alloc});
        impl_->sbt_bytes += total_bytes;
    } catch (const std::bad_alloc&) {
        (void)impl_->gpu_memory.retire_resource(sbt_buf.value(), {});
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM storing SBT allocation"));
    }
    return alloc;
}

core::Status RaytracingManager::record_dispatch_rays(
    ID3D12GraphicsCommandList* cmd_list,
    RtPipelineHandle pipeline,
    SbtHandle sbt,
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t depth) noexcept {
    if (!impl_ || !pipeline.is_valid() || !sbt.is_valid() ||
        width == 0u || height == 0u || depth == 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid pipeline, SBT, or zero dispatch dimension"));
    }
    if (const auto st = impl_->check_rt_supported(); !st.has_value()) {
        return std::unexpected(st.error());
    }
    auto cmd4_res = impl_->query_cmd4(cmd_list);
    if (!cmd4_res.has_value()) {
        return std::unexpected(cmd4_res.error());
    }

    ComPtr<ID3D12StateObject> state_obj{};
    SbtAllocation alloc{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto pit = impl_->pipelines.find(pipeline.value());
        if (pit == impl_->pipelines.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "RtPipelineHandle not found"));
        }
        const auto sit = impl_->sbts.find(sbt.value());
        if (sit == impl_->sbts.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "SbtHandle not found"));
        }
        state_obj = pit->second.state_object;
        alloc = sit->second.alloc;
    }

    const core::Timestamp t0 = core::MonotonicClock::now();

    D3D12_DISPATCH_RAYS_DESC dd{};
    dd.RayGenerationShaderRecord.StartAddress = alloc.raygen_gpu_va;
    dd.RayGenerationShaderRecord.SizeInBytes = alloc.raygen_size_bytes;
    dd.MissShaderTable.StartAddress = alloc.miss_gpu_va;
    dd.MissShaderTable.SizeInBytes = alloc.miss_size_bytes;
    dd.MissShaderTable.StrideInBytes = alloc.miss_stride_bytes;
    dd.HitGroupTable.StartAddress = alloc.hit_group_gpu_va;
    dd.HitGroupTable.SizeInBytes = alloc.hit_group_size_bytes;
    dd.HitGroupTable.StrideInBytes = alloc.hit_group_stride_bytes;
    dd.Width = width;
    dd.Height = height;
    dd.Depth = depth;

    cmd4_res->Get()->SetPipelineState1(state_obj.Get());
    cmd4_res->Get()->DispatchRays(&dd);

    const std::uint64_t dt_ns =
        core::elapsed_between(t0, core::MonotonicClock::now()).nanoseconds;
    impl_->dispatch_rays_calls.fetch_add(1, std::memory_order_relaxed);
    impl_->total_dispatch_rays_cpu_ns.fetch_add(dt_ns, std::memory_order_relaxed);
    return core::Status{};
}

core::Result<BlasInfo> RaytracingManager::query_blas(BlasHandle handle) const noexcept {
    if (!impl_ || !handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid BlasHandle"));
    }
    std::unique_lock lock{impl_->mutex};
    const auto it = impl_->blases.find(handle.value());
    if (it == impl_->blases.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "BlasHandle not found"));
    }
    const auto& r = it->second;
    return BlasInfo{
        .handle = r.handle,
        .buffer_id = r.buffer_id,
        .gpu_va = r.gpu_va,
        .size_bytes = r.size_bytes,
        .update_scratch_bytes = r.update_scratch_bytes,
        .geometry_count = r.geometry_count,
        .allow_update = r.allow_update,
        .allow_compaction = r.allow_compaction,
        .is_compacted = r.is_compacted,
    };
}

core::Result<TlasInfo> RaytracingManager::query_tlas(TlasHandle handle) const noexcept {
    if (!impl_ || !handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid TlasHandle"));
    }
    std::unique_lock lock{impl_->mutex};
    const auto it = impl_->tlases.find(handle.value());
    if (it == impl_->tlases.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "TlasHandle not found"));
    }
    const auto& r = it->second;
    return TlasInfo{
        .handle = r.handle,
        .buffer_id = r.buffer_id,
        .gpu_va = r.gpu_va,
        .size_bytes = r.size_bytes,
        .instance_count = r.instance_count,
        .max_instance_capacity = r.max_instance_capacity,
        .allow_update = r.allow_update,
    };
}

core::Result<SbtAllocation> RaytracingManager::query_sbt(SbtHandle handle) const noexcept {
    if (!impl_ || !handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid SbtHandle"));
    }
    std::unique_lock lock{impl_->mutex};
    const auto it = impl_->sbts.find(handle.value());
    if (it == impl_->sbts.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "SbtHandle not found"));
    }
    return it->second.alloc;
}

std::uint64_t RaytracingManager::get_blas_gpu_va(BlasHandle handle) const noexcept {
    const auto info = query_blas(handle);
    return info.has_value() ? info->gpu_va : 0ULL;
}

std::uint64_t RaytracingManager::get_tlas_gpu_va(TlasHandle handle) const noexcept {
    const auto info = query_tlas(handle);
    return info.has_value() ? info->gpu_va : 0ULL;
}

ID3D12StateObject* RaytracingManager::native_state_object(RtPipelineHandle handle) const noexcept {
    if (!impl_ || !handle.is_valid()) {
        return nullptr;
    }
    std::unique_lock lock{impl_->mutex};
    const auto it = impl_->pipelines.find(handle.value());
    return (it != impl_->pipelines.end()) ? it->second.state_object.Get() : nullptr;
}

core::Status RaytracingManager::create_tlas_srv(
    TlasHandle tlas,
    std::uint64_t cpu_descriptor_ptr) const noexcept {
    if (!impl_ || !tlas.is_valid() || cpu_descriptor_ptr == 0ULL) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid TlasHandle or null CPU descriptor pointer"));
    }
    const std::uint64_t va = get_tlas_gpu_va(tlas);
    if (va == 0ULL) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "TlasHandle not found"));
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_UNKNOWN;
    srv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.RaytracingAccelerationStructure.Location = va;
    const D3D12_CPU_DESCRIPTOR_HANDLE cpu_h{static_cast<SIZE_T>(cpu_descriptor_ptr)};
    impl_->device.native_device()->CreateShaderResourceView(nullptr, &srv, cpu_h);
    return core::Status{};
}

core::Status RaytracingManager::retire_blas(
    BlasHandle handle,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || !handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid BlasHandle"));
    }
    Impl::BlasRecord extracted{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->blases.find(handle.value());
        if (it == impl_->blases.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "BlasHandle not found"));
        }
        extracted = std::move(it->second);
        impl_->blases.erase(it);
        if (impl_->blas_bytes >= extracted.size_bytes) {
            impl_->blas_bytes -= extracted.size_bytes;
        } else {
            impl_->blas_bytes = 0;
        }
    }
    return impl_->gpu_memory.retire_resource(extracted.buffer_id, deps);
}

core::Status RaytracingManager::retire_tlas(
    TlasHandle handle,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || !handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid TlasHandle"));
    }
    Impl::TlasRecord extracted{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->tlases.find(handle.value());
        if (it == impl_->tlases.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "TlasHandle not found"));
        }
        extracted = std::move(it->second);
        impl_->tlases.erase(it);
        if (impl_->tlas_bytes >= extracted.size_bytes) {
            impl_->tlas_bytes -= extracted.size_bytes;
        } else {
            impl_->tlas_bytes = 0;
        }
    }
    return impl_->gpu_memory.retire_resource(extracted.buffer_id, deps);
}

core::Status RaytracingManager::retire_sbt(
    SbtHandle handle,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || !handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid SbtHandle"));
    }
    SbtAllocation extracted{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->sbts.find(handle.value());
        if (it == impl_->sbts.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "SbtHandle not found"));
        }
        extracted = it->second.alloc;
        impl_->sbts.erase(it);
        if (impl_->sbt_bytes >= extracted.total_bytes) {
            impl_->sbt_bytes -= extracted.total_bytes;
        } else {
            impl_->sbt_bytes = 0;
        }
    }
    return impl_->gpu_memory.retire_resource(extracted.buffer_id, deps);
}

core::Status RaytracingManager::retire_state_object(
    RtPipelineHandle handle,
    std::span<const memory::FenceDependency> deps) noexcept {
    if (!impl_ || !handle.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid RtPipelineHandle"));
    }
    Impl::RtPipelineRecord extracted{};
    {
        std::unique_lock lock{impl_->mutex};
        const auto it = impl_->pipelines.find(handle.value());
        if (it == impl_->pipelines.end()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "RtPipelineHandle not found"));
        }
        extracted = std::move(it->second);
        impl_->pipelines.erase(it);
        if (const auto cit = impl_->pipeline_cache.find(extracted.key);
            cit != impl_->pipeline_cache.end() && cit->second == handle) {
            impl_->pipeline_cache.erase(cit);
        }
    }
    if (deps.empty()) {
        extracted.properties.Reset();
        extracted.state_object.Reset();
        return core::Status{};
    }
    const std::uint64_t key =
        (0xA800'0000'0000'0000ULL) | impl_->next_retire_key.fetch_add(1, std::memory_order_relaxed);
    try {
        auto holder = std::make_shared<Impl::RtPipelineRecord>(std::move(extracted));
        auto r = impl_->retirement.retire(
            key,
            deps,
            [holder]() mutable noexcept {
                holder->properties.Reset();
                holder->state_object.Reset();
            });
        if (!r.has_value()) {
            return std::unexpected(r.error());
        }
        return core::Status{};
    } catch (const std::bad_alloc&) {
        extracted.properties.Reset();
        extracted.state_object.Reset();
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM enqueuing RTPSO retirement"));
    }
}

RaytracingMetrics RaytracingManager::metrics() const noexcept {
    RaytracingMetrics m{};
    if (!impl_) {
        return m;
    }
    {
        std::unique_lock lock{impl_->mutex};
        m.active_blas_count = impl_->blases.size();
        m.active_tlas_count = impl_->tlases.size();
        m.active_rtpso_count = impl_->pipelines.size();
        m.active_sbt_count = impl_->sbts.size();
        m.blas_bytes = impl_->blas_bytes;
        m.tlas_bytes = impl_->tlas_bytes;
        m.sbt_bytes = impl_->sbt_bytes;
        m.uncompacted_bytes_total = impl_->uncompacted_bytes_total;
        m.compacted_bytes_total = impl_->compacted_bytes_total;
        m.compaction_bytes_saved = impl_->compaction_bytes_saved;
        m.rtpso_cache_hits = impl_->rtpso_cache_hits;
        m.rtpso_cache_misses = impl_->rtpso_cache_misses;
    }
    m.scratch_bytes_allocated = impl_->scratch_bytes_allocated.load(std::memory_order_relaxed);
    m.scratch_bytes_in_flight = impl_->scratch_bytes_in_flight.load(std::memory_order_relaxed);
    m.blas_builds = impl_->blas_builds.load(std::memory_order_relaxed);
    m.blas_updates = impl_->blas_updates.load(std::memory_order_relaxed);
    m.blas_compactions = impl_->blas_compactions.load(std::memory_order_relaxed);
    m.blas_copies = impl_->blas_copies.load(std::memory_order_relaxed);
    m.tlas_builds = impl_->tlas_builds.load(std::memory_order_relaxed);
    m.tlas_updates = impl_->tlas_updates.load(std::memory_order_relaxed);
    m.dispatch_rays_calls = impl_->dispatch_rays_calls.load(std::memory_order_relaxed);
    m.total_as_build_cpu_ns = impl_->total_as_build_cpu_ns.load(std::memory_order_relaxed);
    m.total_dispatch_rays_cpu_ns = impl_->total_dispatch_rays_cpu_ns.load(std::memory_order_relaxed);
    m.contention = impl_->mutex.snapshot();
    return m;
}

void RaytracingManager::shutdown() noexcept {
    if (impl_) {
        impl_->shutdown_internal();
    }
}

}  // namespace pz::graphics
