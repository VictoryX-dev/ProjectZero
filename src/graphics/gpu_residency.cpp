// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/graphics/gpu_residency.hpp"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <mutex>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pz/core/time.hpp"

namespace pz::graphics {

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct GpuResidencyManager::Impl {
    struct HeapRecord {
        GpuHeapId id{};
        std::uint64_t size_bytes{0};
        ResidencyPriority priority{ResidencyPriority::Normal};
        ResidencyState state{ResidencyState::Resident};
        std::uint64_t last_touched_frame{0};
        std::array<std::uint64_t, 3> last_queue_epoch{0, 0, 0};
        bool has_been_touched{false};
        bool transitioning{false};
    };

    D3d12DeviceContext& device;
    GpuMemoryManager& gpu_memory;
    memory::ITimelineProvider& timelines;
    std::array<memory::CompletionDomainId, 3> queue_domains{
        memory::CompletionDomainId{0},
        memory::CompletionDomainId{0},
        memory::CompletionDomainId{0},
    };

    // Level 0.71 lock (ADR-033): released BEFORE slow OS MakeResident / Evict calls.
    mutable memory::ContentionMutex mutex{};
    std::condition_variable_any transition_cv{};
    std::uint64_t soft_budget_bytes{0};
    std::unordered_map<std::uint64_t, HeapRecord> heaps{};

    std::uint64_t resident_heap_bytes{0};
    std::uint64_t evicted_heap_bytes{0};
    std::uint32_t resident_heap_count{0};
    std::uint32_t evicted_heap_count{0};
    std::uint64_t eviction_count{0};
    std::uint64_t bytes_evicted{0};
    std::uint64_t evict_time_ns{0};
    std::uint64_t make_resident_count{0};
    std::uint64_t bytes_made_resident{0};
    std::uint64_t make_resident_time_ns{0};
    std::uint64_t in_flight_eviction_skips{0};

    // Frame-delta baseline
    std::uint64_t last_make_resident_ns{0};
    std::uint64_t last_evict_ns{0};
    std::uint64_t last_make_resident_ops{0};
    std::uint64_t last_evict_ops{0};

    Impl(
        D3d12DeviceContext& dev,
        GpuMemoryManager& mem,
        memory::ITimelineProvider& tl,
        std::array<memory::CompletionDomainId, 3> domains,
        std::uint64_t budget) noexcept
        : device(dev),
          gpu_memory(mem),
          timelines(tl),
          queue_domains(domains),
          soft_budget_bytes(budget) {}

    [[nodiscard]] bool is_heap_gpu_idle_unlocked(const HeapRecord& rec) const noexcept {
        for (std::size_t q = 0; q < 3; ++q) {
            if (rec.last_queue_epoch[q] == 0) {
                continue;
            }
            const auto dom = queue_domains[q];
            if (!dom.is_valid()) {
                return false;
            }
            const auto completed = timelines.completed_epoch(dom);
            if (!completed.has_value() || completed.value() < rec.last_queue_epoch[q]) {
                return false;
            }
        }
        return true;
    }
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void GpuResidencyManager::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

GpuResidencyManager::GpuResidencyManager(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

GpuResidencyManager::~GpuResidencyManager() noexcept = default;

core::Result<std::unique_ptr<GpuResidencyManager>> GpuResidencyManager::create(
    D3d12DeviceContext& device,
    GpuMemoryManager& gpu_memory,
    memory::ITimelineProvider& timelines,
    std::array<memory::CompletionDomainId, 3> queue_domains,
    const GpuResidencyConfig& config) noexcept {
    if (device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuResidencyManager requires initialized device"));
    }

    std::uint64_t budget = config.soft_residency_budget_bytes;
    if (budget == 0) {
        const auto dxgi = device.query_dxgi_memory_budget();
        if (dxgi.has_value() && dxgi->local_budget_bytes > 0) {
            budget = (dxgi->local_budget_bytes * 85ULL) / 100ULL;
        } else {
            budget = 4ULL * 1024ULL * 1024ULL * 1024ULL;
        }
    }

    std::unique_ptr<Impl, ImplDeleter> impl(
        new (std::nothrow) Impl(device, gpu_memory, timelines, queue_domains, budget));
    if (!impl) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate GpuResidencyManager::Impl"));
    }

    try {
        return std::unique_ptr<GpuResidencyManager>(new GpuResidencyManager(std::move(impl)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate GpuResidencyManager"));
    }
}

core::Result<std::unique_ptr<GpuResidencyManager>> GpuResidencyManager::create(
    D3d12DeviceContext& device,
    GpuMemoryManager& gpu_memory,
    const kernel::MultiDomainTimelineHost& timelines,
    const GpuResidencyConfig& config) noexcept {
    std::array<memory::CompletionDomainId, 3> domains{
        timelines.graphics_domain(),
        timelines.compute_domain(),
        timelines.copy_domain(),
    };
    return create(
        device,
        gpu_memory,
        const_cast<kernel::MultiDomainTimelineHost&>(timelines),
        domains,
        config);
}

core::Status GpuResidencyManager::register_heap(
    GpuHeapId heap_id,
    std::uint64_t size_bytes,
    ResidencyPriority priority) noexcept {
    if (!impl_ || !heap_id.is_valid() || size_bytes == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid heap_id or zero size_bytes"));
    }

    const bool currently_resident = impl_->gpu_memory.is_heap_resident(heap_id);
    std::unique_lock lock{impl_->mutex};
    if (impl_->heaps.contains(heap_id.value())) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "heap_id already registered in GpuResidencyManager"));
    }

    Impl::HeapRecord rec{};
    rec.id = heap_id;
    rec.size_bytes = size_bytes;
    rec.priority = priority;
    rec.state = currently_resident ? ResidencyState::Resident : ResidencyState::Evicted;

    try {
        impl_->heaps.emplace(heap_id.value(), rec);
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to register heap in GpuResidencyManager"));
    }

    if (currently_resident) {
        impl_->resident_heap_bytes += size_bytes;
        ++impl_->resident_heap_count;
    } else {
        impl_->evicted_heap_bytes += size_bytes;
        ++impl_->evicted_heap_count;
    }
    return core::Status{};
}

void GpuResidencyManager::unregister_heap(GpuHeapId heap_id) noexcept {
    if (!impl_ || !heap_id.is_valid()) {
        return;
    }
    std::unique_lock lock{impl_->mutex};
    const auto it = impl_->heaps.find(heap_id.value());
    if (it == impl_->heaps.end()) {
        return;
    }
    if (it->second.state == ResidencyState::Resident) {
        impl_->resident_heap_bytes =
            (impl_->resident_heap_bytes >= it->second.size_bytes)
                ? (impl_->resident_heap_bytes - it->second.size_bytes)
                : 0ULL;
        if (impl_->resident_heap_count > 0) {
            --impl_->resident_heap_count;
        }
    } else {
        impl_->evicted_heap_bytes =
            (impl_->evicted_heap_bytes >= it->second.size_bytes)
                ? (impl_->evicted_heap_bytes - it->second.size_bytes)
                : 0ULL;
        if (impl_->evicted_heap_count > 0) {
            --impl_->evicted_heap_count;
        }
    }
    impl_->heaps.erase(it);
    lock.unlock();
    impl_->transition_cv.notify_all();
}

core::Status GpuResidencyManager::set_heap_priority(
    GpuHeapId heap_id,
    ResidencyPriority priority) noexcept {
    if (!impl_ || !heap_id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid heap_id"));
    }
    std::unique_lock lock{impl_->mutex};
    const auto it = impl_->heaps.find(heap_id.value());
    if (it == impl_->heaps.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "heap_id not registered"));
    }
    it->second.priority = priority;
    return core::Status{};
}

void GpuResidencyManager::touch_heap(GpuHeapId heap_id, std::uint64_t frame_index) noexcept {
    if (!impl_ || !heap_id.is_valid()) {
        return;
    }
    std::unique_lock lock{impl_->mutex};
    if (const auto it = impl_->heaps.find(heap_id.value()); it != impl_->heaps.end()) {
        if (!it->second.has_been_touched || frame_index > it->second.last_touched_frame) {
            it->second.last_touched_frame = frame_index;
        }
        it->second.has_been_touched = true;
    }
}

void GpuResidencyManager::record_queue_submission(
    std::span<const GpuHeapId> referenced_heaps,
    GpuQueueType queue,
    std::uint64_t signaled_epoch) noexcept {
    if (!impl_ || queue >= GpuQueueType::Count || signaled_epoch == 0) {
        return;
    }
    const std::size_t q_idx = static_cast<std::size_t>(queue);
    std::unique_lock lock{impl_->mutex};
    for (const GpuHeapId hid : referenced_heaps) {
        if (!hid.is_valid()) {
            continue;
        }
        if (const auto it = impl_->heaps.find(hid.value()); it != impl_->heaps.end()) {
            it->second.last_queue_epoch[q_idx] =
                (std::max)(it->second.last_queue_epoch[q_idx], signaled_epoch);
        }
    }
}

core::Status GpuResidencyManager::ensure_resident(
    std::span<const GpuHeapId> required_heaps,
    std::uint64_t frame_index) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuResidencyManager not initialized"));
    }

    std::vector<std::pair<GpuHeapId, std::uint64_t>> to_make_resident{};
    {
        std::unique_lock lock{impl_->mutex};

        // Wait until no required heap is currently mid-transition (evicting or paging in)
        // so callers can never observe OK while a required heap is still Evicted or mid-Evict.
        impl_->transition_cv.wait(lock, [&]() noexcept {
            for (const GpuHeapId hid : required_heaps) {
                if (!hid.is_valid()) {
                    continue;
                }
                if (const auto it = impl_->heaps.find(hid.value());
                    it != impl_->heaps.end() && it->second.transitioning) {
                    return false;
                }
            }
            return true;
        });

        for (const GpuHeapId hid : required_heaps) {
            if (!hid.is_valid()) {
                continue;
            }
            const auto it = impl_->heaps.find(hid.value());
            if (it == impl_->heaps.end()) {
                continue;
            }
            if (!it->second.has_been_touched || frame_index > it->second.last_touched_frame) {
                it->second.last_touched_frame = frame_index;
            }
            it->second.has_been_touched = true;
            if (it->second.state == ResidencyState::Evicted && !it->second.transitioning) {
                try {
                    to_make_resident.emplace_back(hid, it->second.size_bytes);
                    it->second.transitioning = true;
                } catch (const std::bad_alloc&) {
                    for (const auto& [prev_id, prev_sz] : to_make_resident) {
                        (void)prev_sz;
                        if (const auto pit = impl_->heaps.find(prev_id.value());
                            pit != impl_->heaps.end()) {
                            pit->second.transitioning = false;
                        }
                    }
                    lock.unlock();
                    impl_->transition_cv.notify_all();
                    return std::unexpected(core::Error::make(
                        core::ErrorCategory::OutOfMemory,
                        "failed to allocate MakeResident heap batch"));
                }
            }
        }
    }

    // Invoke OS MakeResident strictly OUTSIDE Lock Level 0.71 (ADR-033).
    core::Status first_err{};
    for (const auto& [hid, sz] : to_make_resident) {
        const core::Timestamp t0 = core::MonotonicClock::now();
        const auto st = impl_->gpu_memory.make_heap_resident(hid);
        const core::Duration dur = core::elapsed_between(t0, core::MonotonicClock::now());

        {
            std::unique_lock lock{impl_->mutex};
            const auto it = impl_->heaps.find(hid.value());
            if (it != impl_->heaps.end()) {
                it->second.transitioning = false;
                if (st.has_value()) {
                    if (it->second.state == ResidencyState::Evicted) {
                        it->second.state = ResidencyState::Resident;
                        impl_->resident_heap_bytes += sz;
                        ++impl_->resident_heap_count;
                        impl_->evicted_heap_bytes =
                            (impl_->evicted_heap_bytes >= sz) ? (impl_->evicted_heap_bytes - sz) : 0ULL;
                        if (impl_->evicted_heap_count > 0) {
                            --impl_->evicted_heap_count;
                        }
                    }
                    ++impl_->make_resident_count;
                    impl_->bytes_made_resident += sz;
                    impl_->make_resident_time_ns += dur.nanoseconds;
                } else if (first_err.has_value()) {
                    first_err = st;
                }
            }
        }
        impl_->transition_cv.notify_all();
    }

    if (!first_err.has_value()) {
        return first_err;
    }

    // Trim LRU idle heaps if active resident VRAM now exceeds soft budget.
    bool needs_trim = false;
    {
        std::unique_lock lock{impl_->mutex};
        needs_trim = (impl_->resident_heap_bytes > impl_->soft_budget_bytes);
    }
    if (needs_trim) {
        (void)trim_to_budget(frame_index);
    }
    return core::Status{};
}

core::Result<std::uint32_t> GpuResidencyManager::trim_to_budget(
    std::uint64_t frame_index) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "GpuResidencyManager not initialized"));
    }

    struct VictimCandidate {
        GpuHeapId id{};
        std::uint64_t size_bytes{0};
        ResidencyPriority priority{ResidencyPriority::Normal};
        std::uint64_t last_touched_frame{0};
    };

    std::uint32_t evicted_this_call = 0;

    for (;;) {
        VictimCandidate chosen{};
        bool found = false;

        {
            std::unique_lock lock{impl_->mutex};
            if (impl_->resident_heap_bytes <= impl_->soft_budget_bytes) {
                break;
            }

            for (auto& [k, rec] : impl_->heaps) {
                (void)k;
                if (rec.state != ResidencyState::Resident || rec.transitioning) {
                    continue;
                }
                if (rec.priority == ResidencyPriority::CriticalPinned) {
                    continue;
                }
                if (rec.has_been_touched && rec.last_touched_frame >= frame_index) {
                    continue;
                }
                // HARD INVARIANT (ADR-033): NEVER evict a heap referenced by any in-flight GPU queue!
                if (!impl_->is_heap_gpu_idle_unlocked(rec)) {
                    ++impl_->in_flight_eviction_skips;
                    continue;
                }

                const bool better =
                    !found ||
                    (static_cast<std::uint8_t>(rec.priority) <
                     static_cast<std::uint8_t>(chosen.priority)) ||
                    (rec.priority == chosen.priority &&
                     rec.last_touched_frame < chosen.last_touched_frame);
                if (better) {
                    chosen = VictimCandidate{
                        .id = rec.id,
                        .size_bytes = rec.size_bytes,
                        .priority = rec.priority,
                        .last_touched_frame = rec.last_touched_frame,
                    };
                    found = true;
                }
            }

            if (!found) {
                break;
            }
            impl_->heaps[chosen.id.value()].transitioning = true;
        }

        // Perform OS Evict strictly OUTSIDE Lock Level 0.71.
        const core::Timestamp t0 = core::MonotonicClock::now();
        const auto ev_st = impl_->gpu_memory.evict_heap(chosen.id);
        const core::Duration dur = core::elapsed_between(t0, core::MonotonicClock::now());

        bool should_break = false;
        {
            std::unique_lock lock{impl_->mutex};
            const auto it = impl_->heaps.find(chosen.id.value());
            if (it != impl_->heaps.end()) {
                it->second.transitioning = false;
                if (ev_st.has_value()) {
                    if (it->second.state == ResidencyState::Resident) {
                        it->second.state = ResidencyState::Evicted;
                        impl_->resident_heap_bytes =
                            (impl_->resident_heap_bytes >= chosen.size_bytes)
                                ? (impl_->resident_heap_bytes - chosen.size_bytes)
                                : 0ULL;
                        if (impl_->resident_heap_count > 0) {
                            --impl_->resident_heap_count;
                        }
                        impl_->evicted_heap_bytes += chosen.size_bytes;
                        ++impl_->evicted_heap_count;
                    }
                    ++impl_->eviction_count;
                    impl_->bytes_evicted += chosen.size_bytes;
                    impl_->evict_time_ns += dur.nanoseconds;
                    ++evicted_this_call;
                } else {
                    should_break = true;
                }
            }
        }
        impl_->transition_cv.notify_all();
        if (should_break) {
            break;
        }
    }

    return evicted_this_call;
}

core::Result<ResidencyState> GpuResidencyManager::query_heap_state(
    GpuHeapId heap_id) const noexcept {
    if (!impl_ || !heap_id.is_valid()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "invalid heap_id"));
    }
    std::unique_lock lock{impl_->mutex};
    const auto it = impl_->heaps.find(heap_id.value());
    if (it == impl_->heaps.end()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "heap_id not registered"));
    }
    return it->second.state;
}

void GpuResidencyManager::set_soft_budget_bytes(std::uint64_t budget_bytes) noexcept {
    if (!impl_) {
        return;
    }
    std::unique_lock lock{impl_->mutex};
    impl_->soft_budget_bytes = budget_bytes;
}

std::uint64_t GpuResidencyManager::soft_budget_bytes() const noexcept {
    if (!impl_) {
        return 0;
    }
    std::unique_lock lock{impl_->mutex};
    return impl_->soft_budget_bytes;
}

GpuResidencyMetrics GpuResidencyManager::metrics() const noexcept {
    GpuResidencyMetrics m{};
    if (!impl_) {
        return m;
    }
    std::unique_lock lock{impl_->mutex};
    m.soft_budget_bytes = impl_->soft_budget_bytes;
    m.resident_heap_bytes = impl_->resident_heap_bytes;
    m.evicted_heap_bytes = impl_->evicted_heap_bytes;
    m.resident_heap_count = impl_->resident_heap_count;
    m.evicted_heap_count = impl_->evicted_heap_count;
    m.eviction_count = impl_->eviction_count;
    m.bytes_evicted = impl_->bytes_evicted;
    m.evict_time_ns = impl_->evict_time_ns;
    m.make_resident_count = impl_->make_resident_count;
    m.bytes_made_resident = impl_->bytes_made_resident;
    m.make_resident_time_ns = impl_->make_resident_time_ns;
    m.in_flight_eviction_skips = impl_->in_flight_eviction_skips;
    m.contention = impl_->mutex.snapshot();
    return m;
}

ResidencyFrameDeltas GpuResidencyManager::consume_frame_deltas() noexcept {
    ResidencyFrameDeltas d{};
    if (!impl_) {
        return d;
    }
    std::unique_lock lock{impl_->mutex};
    d.make_resident_ns = impl_->make_resident_time_ns - impl_->last_make_resident_ns;
    d.evict_ns = impl_->evict_time_ns - impl_->last_evict_ns;
    d.make_resident_ops =
        static_cast<std::uint32_t>(impl_->make_resident_count - impl_->last_make_resident_ops);
    d.evict_ops = static_cast<std::uint32_t>(impl_->eviction_count - impl_->last_evict_ops);
    d.resident_heap_bytes = impl_->resident_heap_bytes;
    d.evicted_heap_bytes = impl_->evicted_heap_bytes;

    impl_->last_make_resident_ns = impl_->make_resident_time_ns;
    impl_->last_evict_ns = impl_->evict_time_ns;
    impl_->last_make_resident_ops = impl_->make_resident_count;
    impl_->last_evict_ops = impl_->eviction_count;
    return d;
}

ResidencyOverheadBreakdown GpuResidencyManager::residency_overhead_breakdown() const noexcept {
    if (!impl_) {
        return {};
    }
    std::uint64_t logical_resident = 0;
    {
        std::unique_lock lock{impl_->mutex};
        logical_resident = impl_->resident_heap_bytes;
    }
    return impl_->gpu_memory.residency_overhead_breakdown(logical_resident);
}

}  // namespace pz::graphics
