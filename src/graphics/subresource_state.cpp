// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/subresource_state.hpp"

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

#include <algorithm>
#include <cstdint>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/graphics/command_submission.hpp"

namespace pz::graphics {

namespace {

[[nodiscard]] core::Status validate_state_for_queue(
    GpuResourceState state,
    GpuQueueType queue) noexcept {
    const std::uint32_t bits = static_cast<std::uint32_t>(state);
    if (queue == GpuQueueType::Copy) {
        constexpr std::uint32_t kCopyLegalMask =
            static_cast<std::uint32_t>(GpuResourceState::CopyDest) |
            static_cast<std::uint32_t>(GpuResourceState::CopySource);
        if ((bits & ~kCopyLegalMask) != 0u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "Copy queue only allows Common, CopyDest, or CopySource resource states"));
        }
    } else if (queue == GpuQueueType::Compute) {
        constexpr std::uint32_t kComputeIllegalMask =
            static_cast<std::uint32_t>(GpuResourceState::RenderTarget) |
            static_cast<std::uint32_t>(GpuResourceState::DepthWrite) |
            static_cast<std::uint32_t>(GpuResourceState::DepthRead) |
            static_cast<std::uint32_t>(GpuResourceState::PixelShaderResource);
        if ((bits & kComputeIllegalMask) != 0u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "Compute queue disallows RenderTarget, Depth, or PixelShaderResource states"));
        }
    }
    return core::Status{};
}

}  // namespace

struct SubresourceStateTracker::Impl {
    enum class BarrierKind : std::uint8_t {
        Transition = 0,
        Uav = 1,
        Aliasing = 2,
    };

    struct QueuedBarrier {
        BarrierKind kind{BarrierKind::Transition};
        ID3D12Resource* res_a{nullptr};
        ID3D12Resource* res_b{nullptr};
        D3D12_RESOURCE_STATES before{D3D12_RESOURCE_STATE_COMMON};
        D3D12_RESOURCE_STATES after{D3D12_RESOURCE_STATE_COMMON};
        std::uint32_t subresource{D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES};
    };

    struct TrackedResource {
        std::uint32_t total_subresources{1};
        bool uniform{true};
        D3D12_RESOURCE_STATES uniform_state{D3D12_RESOURCE_STATE_COMMON};
        std::vector<D3D12_RESOURCE_STATES> sub_states{};
        bool pending_uav_hazard{false};
    };

    // Windows SDK 10.0.22621.0 baseline uses legacy D3D12 barriers (ADR-029).
    bool enhanced_barriers_active{false};
    std::unordered_map<ID3D12Resource*, TrackedResource> resources{};
    std::vector<QueuedBarrier> pending{};
    SubresourceBarrierStats stats{};
};

void SubresourceStateTracker::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

SubresourceStateTracker::SubresourceStateTracker(bool /*request_enhanced_barriers*/) noexcept
    : impl_(new (std::nothrow) Impl{}) {}

SubresourceStateTracker::~SubresourceStateTracker() noexcept = default;
SubresourceStateTracker::SubresourceStateTracker(SubresourceStateTracker&&) noexcept = default;
SubresourceStateTracker& SubresourceStateTracker::operator=(SubresourceStateTracker&&) noexcept =
    default;

core::Status SubresourceStateTracker::register_resource(
    ID3D12Resource* resource,
    GpuResourceState initial_state,
    std::uint32_t mip_levels,
    std::uint32_t array_size,
    std::uint32_t plane_count) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "SubresourceStateTracker failed to allocate"));
    }
    if (resource == nullptr || mip_levels == 0 || array_size == 0 || plane_count == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid resource or zero mip/array/plane count"));
    }
    const std::uint64_t total_u64 =
        static_cast<std::uint64_t>(mip_levels) * array_size * plane_count;
    if (total_u64 == 0 || total_u64 > 65536ULL) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "subresource count exceeds tracker bounds"));
    }

    Impl::TrackedResource tr{};
    tr.total_subresources = static_cast<std::uint32_t>(total_u64);
    tr.uniform = true;
    tr.uniform_state = static_cast<D3D12_RESOURCE_STATES>(initial_state);
    tr.pending_uav_hazard = false;

    try {
        impl_->resources[resource] = std::move(tr);
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to register tracked resource"));
    }
    return core::Status{};
}

void SubresourceStateTracker::unregister_resource(ID3D12Resource* resource) noexcept {
    if (!impl_ || resource == nullptr) {
        return;
    }
    impl_->resources.erase(resource);
}

core::Status SubresourceStateTracker::require_state(
    ID3D12Resource* resource,
    GpuResourceState target_state,
    GpuQueueType queue,
    std::uint32_t subresource) noexcept {
    if (!impl_ || resource == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "null resource in require_state"));
    }
    if (const auto qv = validate_state_for_queue(target_state, queue); !qv.has_value()) {
        return qv;
    }

    const auto it = impl_->resources.find(resource);
    if (it == impl_->resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "resource is not registered in state tracker"));
    }

    Impl::TrackedResource& tr = it->second;
    const auto d3d_target = static_cast<D3D12_RESOURCE_STATES>(target_state);

    try {
        if (subresource == kAllSubresources) {
            if (tr.uniform) {
                if (tr.uniform_state != d3d_target) {
                    impl_->pending.push_back(Impl::QueuedBarrier{
                        .kind = Impl::BarrierKind::Transition,
                        .res_a = resource,
                        .before = tr.uniform_state,
                        .after = d3d_target,
                        .subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    });
                    tr.uniform_state = d3d_target;
                    tr.pending_uav_hazard = false;
                } else if (tr.pending_uav_hazard && d3d_target == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                    impl_->pending.push_back(Impl::QueuedBarrier{
                        .kind = Impl::BarrierKind::Uav,
                        .res_a = resource,
                    });
                    tr.pending_uav_hazard = false;
                }
            } else {
                bool had_already_uav = false;
                for (std::uint32_t s = 0; s < tr.total_subresources; ++s) {
                    if (tr.sub_states[s] != d3d_target) {
                        impl_->pending.push_back(Impl::QueuedBarrier{
                            .kind = Impl::BarrierKind::Transition,
                            .res_a = resource,
                            .before = tr.sub_states[s],
                            .after = d3d_target,
                            .subresource = s,
                        });
                    } else if (d3d_target == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                        had_already_uav = true;
                    }
                }
                if (tr.pending_uav_hazard && had_already_uav) {
                    impl_->pending.push_back(Impl::QueuedBarrier{
                        .kind = Impl::BarrierKind::Uav,
                        .res_a = resource,
                    });
                }
                tr.sub_states.clear();
                tr.uniform = true;
                tr.uniform_state = d3d_target;
                tr.pending_uav_hazard = false;
                ++impl_->stats.uniform_remerges;
            }
            return core::Status{};
        }

        if (subresource >= tr.total_subresources) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfBounds, "subresource index out of bounds"));
        }

        if (tr.uniform) {
            if (tr.uniform_state == d3d_target) {
                if (tr.pending_uav_hazard && d3d_target == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                    impl_->pending.push_back(Impl::QueuedBarrier{
                        .kind = Impl::BarrierKind::Uav,
                        .res_a = resource,
                    });
                    tr.pending_uav_hazard = false;
                }
                return core::Status{};
            }
            if (tr.total_subresources == 1) {
                impl_->pending.push_back(Impl::QueuedBarrier{
                    .kind = Impl::BarrierKind::Transition,
                    .res_a = resource,
                    .before = tr.uniform_state,
                    .after = d3d_target,
                    .subresource = 0u,
                });
                tr.uniform_state = d3d_target;
                tr.pending_uav_hazard = false;
                return core::Status{};
            }
            tr.sub_states.assign(tr.total_subresources, tr.uniform_state);
            tr.uniform = false;
            ++impl_->stats.subresource_splits;
        }

        if (tr.sub_states[subresource] != d3d_target) {
            impl_->pending.push_back(Impl::QueuedBarrier{
                .kind = Impl::BarrierKind::Transition,
                .res_a = resource,
                .before = tr.sub_states[subresource],
                .after = d3d_target,
                .subresource = subresource,
            });
            tr.sub_states[subresource] = d3d_target;
            tr.pending_uav_hazard = false;

            const bool all_match = std::all_of(
                tr.sub_states.begin(),
                tr.sub_states.end(),
                [d3d_target](D3D12_RESOURCE_STATES st) noexcept { return st == d3d_target; });
            if (all_match) {
                tr.sub_states.clear();
                tr.uniform = true;
                tr.uniform_state = d3d_target;
                ++impl_->stats.uniform_remerges;
            }
        } else if (tr.pending_uav_hazard && d3d_target == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            impl_->pending.push_back(Impl::QueuedBarrier{
                .kind = Impl::BarrierKind::Uav,
                .res_a = resource,
            });
            tr.pending_uav_hazard = false;
        }
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to queue subresource transition barrier"));
    }

    return core::Status{};
}

core::Status SubresourceStateTracker::record_uav_write(ID3D12Resource* resource) noexcept {
    if (!impl_ || resource == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "null resource in record_uav_write"));
    }
    const auto it = impl_->resources.find(resource);
    if (it != impl_->resources.end()) {
        it->second.pending_uav_hazard = false;
    }
    try {
        impl_->pending.push_back(Impl::QueuedBarrier{
            .kind = Impl::BarrierKind::Uav,
            .res_a = resource,
        });
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to queue UAV barrier"));
    }
    return core::Status{};
}

core::Status SubresourceStateTracker::record_aliasing(
    ID3D12Resource* before_resource,
    ID3D12Resource* after_resource) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "SubresourceStateTracker not initialized"));
    }
    if (before_resource == nullptr && after_resource == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "aliasing barrier requires at least one non-null resource"));
    }
    try {
        impl_->pending.push_back(Impl::QueuedBarrier{
            .kind = Impl::BarrierKind::Aliasing,
            .res_a = before_resource,
            .res_b = after_resource,
        });
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to queue aliasing barrier"));
    }
    return core::Status{};
}

std::uint64_t SubresourceStateTracker::emit_barriers(ICommandRecorder& recorder) noexcept {
    if (!impl_ || impl_->pending.empty()) {
        return 0;
    }
    std::uint64_t emitted = 0;
    for (const auto& b : impl_->pending) {
        switch (b.kind) {
            case Impl::BarrierKind::Transition:
                recorder.transition_resource(b.res_a, b.before, b.after, b.subresource);
                ++impl_->stats.transition_barriers_emitted;
                ++emitted;
                break;
            case Impl::BarrierKind::Uav:
                recorder.uav_barrier(b.res_a);
                ++impl_->stats.uav_barriers_emitted;
                ++emitted;
                break;
            case Impl::BarrierKind::Aliasing:
                recorder.aliasing_barrier(b.res_a, b.res_b);
                ++impl_->stats.aliasing_barriers_emitted;
                ++emitted;
                break;
        }
    }
    impl_->pending.clear();
    if (emitted > 0) {
        recorder.flush_barriers();
    }
    return emitted;
}

core::Result<GpuResourceState> SubresourceStateTracker::query_state(
    ID3D12Resource* resource,
    std::uint32_t subresource) const noexcept {
    if (!impl_ || resource == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid resource in query_state"));
    }
    const auto it = impl_->resources.find(resource);
    if (it == impl_->resources.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "resource not registered in state tracker"));
    }
    const Impl::TrackedResource& tr = it->second;
    if (subresource >= tr.total_subresources) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "subresource index out of bounds"));
    }
    const D3D12_RESOURCE_STATES st = tr.uniform ? tr.uniform_state : tr.sub_states[subresource];
    return static_cast<GpuResourceState>(st);
}

bool SubresourceStateTracker::is_uniform(ID3D12Resource* resource) const noexcept {
    if (!impl_ || resource == nullptr) {
        return true;
    }
    const auto it = impl_->resources.find(resource);
    return it == impl_->resources.end() ? true : it->second.uniform;
}

bool SubresourceStateTracker::enhanced_barriers_active() const noexcept {
    return impl_ != nullptr && impl_->enhanced_barriers_active;
}

SubresourceBarrierStats SubresourceStateTracker::stats() const noexcept {
    return impl_ ? impl_->stats : SubresourceBarrierStats{};
}

void SubresourceStateTracker::clear() noexcept {
    if (!impl_) {
        return;
    }
    impl_->resources.clear();
    impl_->pending.clear();
}

}  // namespace pz::graphics
