// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "pz/core/error.hpp"
#include "pz/graphics/graphics_types.hpp"

namespace pz::graphics {

class ICommandRecorder;

inline constexpr std::uint32_t kAllSubresources = 0xFFFFFFFFu;

struct SubresourceBarrierStats {
    std::uint64_t transition_barriers_emitted{0};
    std::uint64_t uav_barriers_emitted{0};
    std::uint64_t aliasing_barriers_emitted{0};
    std::uint64_t subresource_splits{0};
    std::uint64_t uniform_remerges{0};
};

// Tracks per-(mip, array_slice, plane) D3D12 resource states, RAW/WAR/WAW UAV hazards,
// placed-resource Aliasing barriers, INDIRECT_ARGUMENT transitions, and Copy-queue state rules
// (ADR-029). Legacy D3D12 barriers are the verified baseline; Enhanced Barriers remain a
// capability-gated opt-in seam bounded by the Windows SDK 10.0.22621.0 header level.
class SubresourceStateTracker {
public:
    explicit SubresourceStateTracker(bool request_enhanced_barriers = false) noexcept;
    ~SubresourceStateTracker() noexcept;

    SubresourceStateTracker(const SubresourceStateTracker&) = delete;
    SubresourceStateTracker& operator=(const SubresourceStateTracker&) = delete;
    SubresourceStateTracker(SubresourceStateTracker&&) noexcept;
    SubresourceStateTracker& operator=(SubresourceStateTracker&&) noexcept;

    [[nodiscard]] static constexpr std::uint32_t calc_subresource(
        std::uint32_t mip_slice,
        std::uint32_t array_slice,
        std::uint32_t plane_slice,
        std::uint32_t mip_levels,
        std::uint32_t array_size) noexcept {
        return mip_slice + (array_slice * mip_levels) + (plane_slice * mip_levels * array_size);
    }

    [[nodiscard]] core::Status register_resource(
        ID3D12Resource* resource,
        GpuResourceState initial_state = GpuResourceState::Common,
        std::uint32_t mip_levels = 1,
        std::uint32_t array_size = 1,
        std::uint32_t plane_count = 1) noexcept;

    void unregister_resource(ID3D12Resource* resource) noexcept;

    // Requests transitioning `subresource` (or kAllSubresources) to `target_state` on `queue`.
    // Rejects illegal Copy-queue transitions (states outside Common / CopyDest / CopySource)
    // and illegal Compute-queue transitions (RenderTarget / Depth / PixelShaderResource).
    [[nodiscard]] core::Status require_state(
        ID3D12Resource* resource,
        GpuResourceState target_state,
        GpuQueueType queue,
        std::uint32_t subresource = kAllSubresources) noexcept;

    // Records a UAV write so an explicit UAV barrier is emitted before the next UAV or read access.
    [[nodiscard]] core::Status record_uav_write(ID3D12Resource* resource) noexcept;

    // Queues an explicit D3D12 Aliasing barrier between two resources sharing placed heap memory.
    [[nodiscard]] core::Status record_aliasing(
        ID3D12Resource* before_resource,
        ID3D12Resource* after_resource) noexcept;

    // Emits all queued Transition, UAV, and Aliasing barriers onto `recorder` and flushes them.
    std::uint64_t emit_barriers(ICommandRecorder& recorder) noexcept;

    [[nodiscard]] core::Result<GpuResourceState> query_state(
        ID3D12Resource* resource,
        std::uint32_t subresource = 0) const noexcept;

    [[nodiscard]] bool is_uniform(ID3D12Resource* resource) const noexcept;
    [[nodiscard]] bool enhanced_barriers_active() const noexcept;
    [[nodiscard]] SubresourceBarrierStats stats() const noexcept;

    void clear() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::graphics
