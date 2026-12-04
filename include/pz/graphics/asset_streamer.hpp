// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "pz/core/error.hpp"
#include "pz/core/types.hpp"
#include "pz/graphics/command_submission.hpp"
#include "pz/graphics/d3d12_device.hpp"
#include "pz/graphics/descriptors.hpp"
#include "pz/graphics/gpu_memory.hpp"
#include "pz/graphics/gpu_queues.hpp"
#include "pz/graphics/graphics_types.hpp"
#include "pz/kernel/async_io.hpp"
#include "pz/kernel/handle_table.hpp"
#include "pz/memory/guest_va_manager.hpp"
#include "pz/memory/os_memory_interface.hpp"
#include "pz/memory/physical_memory.hpp"
#include "pz/memory/retirement_manager.hpp"

namespace pz::graphics {

struct StreamAssetTag {};
using StreamAssetId = core::StrongId<StreamAssetTag, std::uint64_t>;

// 10 mandatory lifecycle states (ADR-029).
// Hard invariant: shader-visible SRV is NEVER exposed prior to DescriptorPublished.
enum class StreamAssetState : std::uint8_t {
    Requested = 0,
    Reading = 1,
    CpuDataAvailable = 2,
    UploadPending = 3,
    GpuTransferSubmitted = 4,
    GpuResourceAvailable = 5,
    DescriptorPublished = 6,
    Retiring = 7,
    Reclaimed = 8,
    FailedOrCanceled = 9,
};

enum class StreamPriority : std::uint8_t {
    Low = 0,
    Normal = 1,
    High = 2,
};

struct AssetStreamerConfig {
    std::uint64_t max_staging_bytes{16ULL * 1024ULL * 1024ULL};
    std::uint32_t max_concurrent_io_reads{16};
    std::uint32_t max_uploads_per_pump{8};
    std::uint32_t fallback_texture_size{64};
};

// Multi-mip 2D texture streaming request.
// Source may be a sandboxed file read via pz::kernel::AsyncIoEngine (when file_handle.is_valid())
// OR an inline CPU payload (for deterministic synthetic tests without disk I/O),
// both walking all 10 ADR-029 states and enforcing bounded staging backpressure.
// Payload layout: tightly packed RGBA8 (or format-native) mip chain mip 0..mip_levels-1
// for each array slice 0..array_size-1.
struct StreamTextureDesc {
    std::uint32_t width{1};
    std::uint32_t height{1};
    std::uint32_t dxgi_format{28};  // DXGI_FORMAT_R8G8B8A8_UNORM = 28
    std::uint16_t mip_levels{1};
    std::uint16_t array_size{1};
    StreamPriority priority{StreamPriority::Normal};

    kernel::GuestHandle file_handle{};
    std::uint64_t file_offset{0};
    std::uint64_t byte_count{0};

    std::vector<std::byte> inline_payload{};
    std::string debug_name{};
};

struct StreamBufferDesc {
    std::uint64_t size_bytes{0};
    bool allow_uav{false};
    StreamPriority priority{StreamPriority::Normal};

    kernel::GuestHandle file_handle{};
    std::uint64_t file_offset{0};

    std::vector<std::byte> inline_payload{};
    std::string debug_name{};
};

struct StreamAssetStatus {
    StreamAssetId id{};
    StreamAssetState state{StreamAssetState::Requested};
    GpuResourceId gpu_resource{};
    CpuDescriptorHandle cpu_srv{};
    GpuDescriptorTableHandle gpu_srv{};
    std::uint64_t copy_fence_epoch{0};
    std::uint64_t staging_bytes_reserved{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint16_t mip_levels{1};
    std::uint16_t array_size{1};
    bool is_texture{true};
    core::Error last_error{};
};

struct AssetStreamerMetrics {
    std::uint64_t active_assets{0};
    std::uint64_t published_assets{0};
    std::uint64_t pending_upload_assets{0};
    std::uint64_t in_flight_io_reads{0};
    std::uint64_t total_requested{0};
    std::uint64_t total_published{0};
    std::uint64_t total_canceled{0};
    std::uint64_t total_evicted{0};
    std::uint64_t total_reclaimed{0};
    std::uint64_t total_failed{0};
    std::uint64_t staging_bytes_in_use{0};
    std::uint64_t peak_staging_bytes{0};
    std::uint64_t staging_budget_bytes{0};
    std::uint64_t staging_backpressure_events{0};
    std::uint64_t total_bytes_uploaded{0};
    memory::LockContentionSnapshot contention{};
};

class AssetStreamer {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<AssetStreamer>> create(
        D3d12DeviceContext& device,
        GpuMemoryManager& gpu_memory,
        DescriptorSystem& descriptors,
        GpuQueueContext& copy_queue,
        GpuQueueContext& direct_queue,
        CommandContextPool& command_pool,
        memory::RetirementManager& retirement,
        kernel::AsyncIoEngine* async_io = nullptr,
        memory::GuestVaManager* guest_va = nullptr,
        memory::PhysicalMemoryManager* phys_mem = nullptr,
        const AssetStreamerConfig& config = {}) noexcept;

    ~AssetStreamer() noexcept;

    AssetStreamer(const AssetStreamer&) = delete;
    AssetStreamer& operator=(const AssetStreamer&) = delete;

    [[nodiscard]] core::Result<StreamAssetId> request_texture_stream(
        StreamTextureDesc desc) noexcept;

    [[nodiscard]] core::Result<StreamAssetId> request_buffer_stream(
        StreamBufferDesc desc) noexcept;

    // Cancels an in-flight streaming request cleanly (respecting AsyncIoEngine IOCP
    // terminal completion and GPU fence epochs before reclaiming memory).
    [[nodiscard]] core::Status cancel_stream(StreamAssetId id) noexcept;

    // Evicts a published (or in-progress) asset. Immediately hides its SRV behind the
    // fallback descriptor and retires GPU resources/descriptors via RetirementManager
    // strictly after active_render_deps + copy fence complete.
    [[nodiscard]] core::Status evict_asset(
        StreamAssetId id,
        std::span<const memory::FenceDependency> active_render_deps = {}) noexcept;

    // Non-blocking progress tick: harvests I/O completions, schedules bounded priority
    // Copy-queue uploads, inserts Copy->Direct GPU waits, promotes completed transfers
    // to DescriptorPublished, and sweeps reclaimed entries.
    [[nodiscard]] core::Status pump() noexcept;

    // ADR-029 Hard Invariant: returns the asset's shader-visible SRV strictly iff
    // state == DescriptorPublished; otherwise returns the pre-published synthetic
    // checkerboard fallback SRV without blocking render threads.
    [[nodiscard]] GpuDescriptorTableHandle get_descriptor_or_fallback(
        StreamAssetId id) const noexcept;

    [[nodiscard]] CpuDescriptorHandle get_cpu_descriptor_or_fallback(
        StreamAssetId id) const noexcept;

    [[nodiscard]] GpuDescriptorTableHandle fallback_gpu_descriptor() const noexcept;
    [[nodiscard]] CpuDescriptorHandle fallback_cpu_descriptor() const noexcept;
    [[nodiscard]] GpuResourceId fallback_resource_id() const noexcept;

    [[nodiscard]] core::Result<StreamAssetStatus> query_status(
        StreamAssetId id) const noexcept;

    [[nodiscard]] AssetStreamerMetrics metrics() const noexcept;

    [[nodiscard]] core::Status shutdown() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit AssetStreamer(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
