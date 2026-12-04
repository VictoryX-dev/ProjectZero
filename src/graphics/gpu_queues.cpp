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

#include <pz/core/scope.hpp>
#include <pz/graphics/gpu_queues.hpp>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <mutex>
#include <vector>

namespace pz::graphics {

namespace {

using Microsoft::WRL::ComPtr;

[[nodiscard]] D3D12_COMMAND_LIST_TYPE to_d3d12_list_type(GpuQueueType type) noexcept {
    switch (type) {
        case GpuQueueType::Direct: return D3D12_COMMAND_LIST_TYPE_DIRECT;
        case GpuQueueType::Compute: return D3D12_COMMAND_LIST_TYPE_COMPUTE;
        case GpuQueueType::Copy: return D3D12_COMMAND_LIST_TYPE_COPY;
        case GpuQueueType::Count: break;
    }
    return D3D12_COMMAND_LIST_TYPE_DIRECT;
}

[[nodiscard]] memory::CompletionDomainId to_domain_id(
    const kernel::MultiDomainTimelineHost& timelines,
    GpuQueueType type) noexcept {
    switch (type) {
        case GpuQueueType::Direct: return timelines.graphics_domain();
        case GpuQueueType::Compute: return timelines.compute_domain();
        case GpuQueueType::Copy: return timelines.copy_domain();
        case GpuQueueType::Count: break;
    }
    return timelines.graphics_domain();
}

}  // namespace

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct GpuQueueContext::Impl {
    Impl(
        D3d12DeviceContext& dev,
        kernel::MultiDomainTimelineHost& tl,
        GpuQueueType qtype,
        memory::CompletionDomainId dom,
        ComPtr<ID3D12CommandQueue> q,
        ComPtr<ID3D12Fence> f) noexcept
        : device(dev),
          timelines(tl),
          queue_type(qtype),
          domain_id(dom),
          queue(std::move(q)),
          fence(std::move(f)) {}

    ~Impl() noexcept {
        close_events();
    }

    void close_events() noexcept {
        std::lock_guard lk(event_pool_mutex);
        for (HANDLE h : free_events) {
            if (h != nullptr) {
                CloseHandle(h);
            }
        }
        free_events.clear();
    }

    [[nodiscard]] HANDLE acquire_event() noexcept {
        {
            std::lock_guard lk(event_pool_mutex);
            if (!free_events.empty()) {
                HANDLE h = free_events.back();
                free_events.pop_back();
                return h;
            }
        }
        return CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    void release_event(HANDLE h) noexcept {
        if (h == nullptr) {
            return;
        }
        std::lock_guard lk(event_pool_mutex);
        if (shutting_down.load(std::memory_order_acquire) || free_events.size() >= 64) {
            CloseHandle(h);
            return;
        }
        try {
            free_events.push_back(h);
        } catch (...) {
            CloseHandle(h);
        }
    }

    D3d12DeviceContext& device;
    kernel::MultiDomainTimelineHost& timelines;
    GpuQueueType queue_type{GpuQueueType::Direct};
    memory::CompletionDomainId domain_id{};

    ComPtr<ID3D12CommandQueue> queue{};
    ComPtr<ID3D12Fence> fence{};

    // Level 0.6 submission lock (ADR-023): ordered Direct (0) < Compute (1) < Copy (2).
    mutable memory::ContentionMutex submit_mutex{};
    std::uint64_t next_epoch{1};

    std::atomic<std::uint64_t> last_submitted_epoch{0};
    std::atomic<std::uint64_t> last_completed_epoch{0};
    std::atomic<std::uint64_t> total_submissions{0};
    std::atomic<std::uint64_t> total_command_lists_submitted{0};
    std::atomic<std::uint64_t> total_gpu_waits_inserted{0};
    std::atomic<std::uint64_t> total_cpu_waits{0};
    std::atomic<bool> shutting_down{false};

    std::mutex event_pool_mutex{};
    std::vector<HANDLE> free_events{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

void GpuQueueContext::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

GpuQueueContext::GpuQueueContext(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

GpuQueueContext::~GpuQueueContext() noexcept {
    shutdown();
}

core::Result<std::unique_ptr<GpuQueueContext>> GpuQueueContext::create(
    D3d12DeviceContext& device,
    kernel::MultiDomainTimelineHost& timelines,
    GpuQueueType queue_type) noexcept {
    if (queue_type >= GpuQueueType::Count || device.native_device() == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid GpuQueueType or null D3D12 device"));
    }

    D3D12_COMMAND_QUEUE_DESC qdesc{};
    qdesc.Type = to_d3d12_list_type(queue_type);
    qdesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    qdesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    qdesc.NodeMask = 0;

    ComPtr<ID3D12CommandQueue> queue;
    HRESULT hr = device.native_device()->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&queue));
    if (FAILED(hr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Device::CreateCommandQueue failed",
            static_cast<std::uint32_t>(hr)));
    }

    ComPtr<ID3D12Fence> fence;
    hr = device.native_device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (FAILED(hr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Device::CreateFence failed",
            static_cast<std::uint32_t>(hr)));
    }

    try {
        std::unique_ptr<Impl, ImplDeleter> impl(new Impl(
            device,
            timelines,
            queue_type,
            to_domain_id(timelines, queue_type),
            std::move(queue),
            std::move(fence)));
        return std::unique_ptr<GpuQueueContext>(new GpuQueueContext(std::move(impl)));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate GpuQueueContext"));
    }
}

core::Result<std::uint64_t> GpuQueueContext::submit_command_lists(
    std::span<ID3D12CommandList* const> lists) noexcept {
    if (!impl_ || !impl_->queue || !impl_->fence) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "GpuQueueContext is shut down"));
    }
    if (impl_->device.is_device_lost()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "D3D12 device is lost; refusing queue submission"));
    }
    if (lists.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "submit_command_lists requires at least one command list"));
    }
    for (ID3D12CommandList* cl : lists) {
        if (cl == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "submit_command_lists received null ID3D12CommandList*"));
        }
    }

    std::lock_guard lock(impl_->submit_mutex);  // Level 0.6
    if (impl_->fence->GetCompletedValue() == (std::numeric_limits<UINT64>::max)()) {
        const auto health = impl_->device.check_device_health();
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "ID3D12Fence::GetCompletedValue returned UINT64_MAX before ExecuteCommandLists (device removed)",
            health.removed_reason_hresult));
    }

    impl_->queue->ExecuteCommandLists(
        static_cast<UINT>(lists.size()),
        lists.data());

    const std::uint64_t signaled = impl_->next_epoch;
    const HRESULT hr = impl_->fence->GetCompletedValue() == (std::numeric_limits<UINT64>::max)()
                           ? DXGI_ERROR_DEVICE_REMOVED
                           : impl_->queue->Signal(impl_->fence.Get(), signaled);
    if (FAILED(hr)) {
        (void)impl_->device.check_device_health();
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12CommandQueue::Signal failed",
            static_cast<std::uint32_t>(hr)));
    }

    ++impl_->next_epoch;
    impl_->last_submitted_epoch.store(signaled, std::memory_order_release);
    impl_->total_submissions.fetch_add(1, std::memory_order_relaxed);
    impl_->total_command_lists_submitted.fetch_add(lists.size(), std::memory_order_relaxed);
    return signaled;
}

core::Result<CommandSubmissionTicket> GpuQueueContext::submit_ticket(
    std::span<ID3D12CommandList* const> lists) noexcept {
    auto ep = submit_command_lists(lists);
    if (!ep.has_value()) {
        return std::unexpected(ep.error());
    }
    return CommandSubmissionTicket{impl_->queue_type, *ep};
}

core::Result<std::uint64_t> GpuQueueContext::signal_epoch() noexcept {
    if (!impl_ || !impl_->queue || !impl_->fence) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "GpuQueueContext is shut down"));
    }
    if (impl_->device.is_device_lost()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "D3D12 device is lost"));
    }

    std::lock_guard lock(impl_->submit_mutex);
    if (impl_->fence->GetCompletedValue() == (std::numeric_limits<UINT64>::max)()) {
        const auto health = impl_->device.check_device_health();
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "ID3D12Fence::GetCompletedValue returned UINT64_MAX before Signal (device removed)",
            health.removed_reason_hresult));
    }
    const std::uint64_t signaled = impl_->next_epoch;
    const HRESULT hr = impl_->queue->Signal(impl_->fence.Get(), signaled);
    if (FAILED(hr)) {
        (void)impl_->device.check_device_health();
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12CommandQueue::Signal failed",
            static_cast<std::uint32_t>(hr)));
    }
    ++impl_->next_epoch;
    impl_->last_submitted_epoch.store(signaled, std::memory_order_release);
    return signaled;
}

core::Status GpuQueueContext::insert_gpu_wait(
    const GpuQueueContext& producer_queue,
    std::uint64_t producer_epoch) noexcept {
    if (!impl_ || !impl_->queue || !producer_queue.impl_ || !producer_queue.impl_->fence) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "GpuQueueContext is shut down"));
    }
    if (impl_->device.is_device_lost()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "D3D12 device is lost"));
    }
    if (producer_epoch == 0) {
        return {};
    }

    // Locks ONLY this->submit_mutex; producer_queue.fence is immutable after creation
    // so cross-queue waits in any direction can NEVER invert lock order!
    std::lock_guard lock(impl_->submit_mutex);
    const HRESULT hr = impl_->queue->Wait(producer_queue.impl_->fence.Get(), producer_epoch);
    if (FAILED(hr)) {
        (void)impl_->device.check_device_health();
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12CommandQueue::Wait failed",
            static_cast<std::uint32_t>(hr)));
    }
    impl_->total_gpu_waits_inserted.fetch_add(1, std::memory_order_relaxed);
    return {};
}

core::Result<std::uint64_t> GpuQueueContext::poll_completed_epoch() noexcept {
    if (!impl_ || !impl_->fence) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "GpuQueueContext is shut down"));
    }

    const UINT64 val = impl_->fence->GetCompletedValue();
    // Mandatory ADR-023 device-loss guard: NEVER advance timelines to UINT64_MAX!
    if (val == (std::numeric_limits<UINT64>::max)()) {
        const auto health = impl_->device.check_device_health();
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "ID3D12Fence::GetCompletedValue returned UINT64_MAX (device removed); timeline halted",
            health.removed_reason_hresult));
    }

    std::uint64_t prev = impl_->last_completed_epoch.load(std::memory_order_acquire);
    while (val > prev &&
           !impl_->last_completed_epoch.compare_exchange_weak(
               prev, val, std::memory_order_acq_rel, std::memory_order_acquire)) {}

    if (val > 0) {
        (void)impl_->timelines.advance_domain(impl_->domain_id, val);
    }
    return val;
}

core::Status GpuQueueContext::wait_for_epoch_cpu(
    std::uint64_t target_epoch,
    std::optional<core::Duration> timeout) noexcept {
    if (!impl_ || !impl_->fence) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "GpuQueueContext is shut down"));
    }
    if (target_epoch == 0) {
        return {};
    }

    auto polled = poll_completed_epoch();
    if (!polled.has_value()) {
        return std::unexpected(polled.error());
    }
    if (*polled >= target_epoch) {
        return {};
    }

    HANDLE ev = impl_->acquire_event();
    if (ev == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "CreateEventW failed for GPU fence CPU wait",
            static_cast<std::uint32_t>(GetLastError())));
    }
    bool can_recycle_event = true;
    auto return_ev = core::make_scope_exit([this, ev, &can_recycle_event]() noexcept {
        if (can_recycle_event) {
            impl_->release_event(ev);
        } else {
            // Fence may still hold an armed SetEventOnCompletion callback on ev;
            // close our handle without recycling so no subsequent waiter can see a
            // spurious wakeup (the kernel retains a reference until completion).
            CloseHandle(ev);
        }
    });

    (void)ResetEvent(ev);
    const HRESULT hr = impl_->fence->SetEventOnCompletion(target_epoch, ev);
    if (FAILED(hr)) {
        (void)impl_->device.check_device_health();
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Fence::SetEventOnCompletion failed",
            static_cast<std::uint32_t>(hr)));
    }
    // Event is now armed on the D3D12 fence; only recycle once confirmed signaled.
    can_recycle_event = false;

    impl_->total_cpu_waits.fetch_add(1, std::memory_order_relaxed);

    DWORD wait_ms = INFINITE;
    if (timeout.has_value()) {
        const std::uint64_t ms = (timeout->nanoseconds + 999'999ULL) / 1'000'000ULL;
        wait_ms = (ms >= static_cast<std::uint64_t>(INFINITE))
                      ? (INFINITE - 1u)
                      : static_cast<DWORD>(ms);
    }

    // Strictly outside all locks!
    const DWORD wait_res = WaitForSingleObject(ev, wait_ms);
    if (wait_res == WAIT_OBJECT_0) {
        can_recycle_event = true;
    }

    auto after = poll_completed_epoch();
    if (!after.has_value()) {
        return std::unexpected(after.error());
    }
    if (*after >= target_epoch) {
        if (!can_recycle_event && WaitForSingleObject(ev, 0) == WAIT_OBJECT_0) {
            can_recycle_event = true;
        }
        return {};
    }
    if (wait_res == WAIT_TIMEOUT) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "timed out waiting for GPU fence epoch"));
    }
    return std::unexpected(core::Error::make(
        core::ErrorCategory::PlatformWin32,
        "WaitForSingleObject failed on GPU fence event",
        static_cast<std::uint32_t>(GetLastError())));
}

core::Status GpuQueueContext::wait_for_idle_cpu(
    std::optional<core::Duration> timeout) noexcept {
    if (!impl_ || !impl_->queue || !impl_->fence) {
        return {};
    }
    const std::uint64_t target = impl_->last_submitted_epoch.load(std::memory_order_acquire);
    if (target == 0) {
        return {};
    }
    return wait_for_epoch_cpu(target, timeout);
}

GpuQueueType GpuQueueContext::queue_type() const noexcept {
    return impl_ ? impl_->queue_type : GpuQueueType::Direct;
}

memory::CompletionDomainId GpuQueueContext::domain_id() const noexcept {
    return impl_ ? impl_->domain_id : memory::CompletionDomainId{};
}

std::uint64_t GpuQueueContext::last_submitted_epoch() const noexcept {
    return impl_ ? impl_->last_submitted_epoch.load(std::memory_order_acquire) : 0ULL;
}

std::uint64_t GpuQueueContext::last_completed_epoch() const noexcept {
    return impl_ ? impl_->last_completed_epoch.load(std::memory_order_acquire) : 0ULL;
}

GpuQueueMetrics GpuQueueContext::metrics() const noexcept {
    GpuQueueMetrics m{};
    if (!impl_) {
        return m;
    }
    m.total_submissions = impl_->total_submissions.load(std::memory_order_relaxed);
    m.total_command_lists_submitted = impl_->total_command_lists_submitted.load(std::memory_order_relaxed);
    m.total_gpu_waits_inserted = impl_->total_gpu_waits_inserted.load(std::memory_order_relaxed);
    m.total_cpu_waits = impl_->total_cpu_waits.load(std::memory_order_relaxed);
    m.last_submitted_epoch = impl_->last_submitted_epoch.load(std::memory_order_acquire);
    m.last_completed_epoch = impl_->last_completed_epoch.load(std::memory_order_acquire);
    m.contention = impl_->submit_mutex.snapshot();
    return m;
}

ID3D12CommandQueue* GpuQueueContext::native_queue() const noexcept {
    return impl_ ? impl_->queue.Get() : nullptr;
}

ID3D12Fence* GpuQueueContext::native_fence() const noexcept {
    return impl_ ? impl_->fence.Get() : nullptr;
}

void GpuQueueContext::shutdown() noexcept {
    if (!impl_) {
        return;
    }
    impl_->shutting_down.store(true, std::memory_order_release);
    impl_->close_events();
    impl_->fence.Reset();
    impl_->queue.Reset();
}

// =============================================================================
// GpuTimestampProfiler
// =============================================================================

struct GpuTimestampProfiler::Impl {
    ComPtr<ID3D12QueryHeap> query_heap{};
    ComPtr<ID3D12Resource> readback_buffer{};
    std::uint64_t frequency_hz{0};
    std::uint32_t max_queries{0};
};

void GpuTimestampProfiler::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

GpuTimestampProfiler::GpuTimestampProfiler(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

GpuTimestampProfiler::~GpuTimestampProfiler() noexcept = default;

core::Result<std::unique_ptr<GpuTimestampProfiler>> GpuTimestampProfiler::create(
    D3d12DeviceContext& device,
    const GpuQueueContext& queue,
    std::uint32_t max_queries) noexcept {
    if (device.native_device() == nullptr || queue.native_queue() == nullptr || max_queries == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "GpuTimestampProfiler requires valid device, queue, and max_queries > 0"));
    }

    UINT64 freq = 0;
    HRESULT hr = queue.native_queue()->GetTimestampFrequency(&freq);
    if (FAILED(hr) || freq == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "ID3D12CommandQueue::GetTimestampFrequency failed or returned 0",
            static_cast<std::uint32_t>(hr)));
    }

    D3D12_QUERY_HEAP_DESC qh_desc{};
    qh_desc.Type = (queue.queue_type() == GpuQueueType::Copy)
                       ? D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP
                       : D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qh_desc.Count = max_queries;
    qh_desc.NodeMask = 0;

    ComPtr<ID3D12QueryHeap> query_heap;
    hr = device.native_device()->CreateQueryHeap(&qh_desc, IID_PPV_ARGS(&query_heap));
    if (FAILED(hr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "ID3D12Device::CreateQueryHeap(TIMESTAMP) failed",
            static_cast<std::uint32_t>(hr)));
    }

    D3D12_HEAP_PROPERTIES rb_heap{};
    rb_heap.Type = D3D12_HEAP_TYPE_READBACK;

    D3D12_RESOURCE_DESC rb_desc{};
    rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rb_desc.Alignment = 0;
    rb_desc.Width = static_cast<UINT64>(max_queries) * sizeof(std::uint64_t);
    rb_desc.Height = 1;
    rb_desc.DepthOrArraySize = 1;
    rb_desc.MipLevels = 1;
    rb_desc.Format = DXGI_FORMAT_UNKNOWN;
    rb_desc.SampleDesc.Count = 1;
    rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ComPtr<ID3D12Resource> rb_buf;
    hr = device.native_device()->CreateCommittedResource(
        &rb_heap,
        D3D12_HEAP_FLAG_NONE,
        &rb_desc,
        D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr,
        IID_PPV_ARGS(&rb_buf));
    if (FAILED(hr)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "CreateCommittedResource failed for timestamp readback buffer",
            static_cast<std::uint32_t>(hr)));
    }

    try {
        std::unique_ptr<Impl, ImplDeleter> impl(new Impl());
        impl->query_heap = std::move(query_heap);
        impl->readback_buffer = std::move(rb_buf);
        impl->frequency_hz = freq;
        impl->max_queries = max_queries;
        return std::unique_ptr<GpuTimestampProfiler>(new GpuTimestampProfiler(std::move(impl)));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "failed to allocate GpuTimestampProfiler"));
    }
}

core::Status GpuTimestampProfiler::write_timestamp(
    ID3D12GraphicsCommandList* cmd_list,
    std::uint32_t query_index) noexcept {
    if (!impl_ || cmd_list == nullptr || query_index >= impl_->max_queries) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "invalid command list or query_index in write_timestamp"));
    }
    cmd_list->EndQuery(impl_->query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, query_index);
    return {};
}

core::Status GpuTimestampProfiler::resolve_queries(
    ID3D12GraphicsCommandList* cmd_list,
    std::uint32_t first_query,
    std::uint32_t query_count) noexcept {
    if (!impl_ || cmd_list == nullptr || query_count == 0 ||
        first_query >= impl_->max_queries || query_count > impl_->max_queries - first_query) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "invalid query range in resolve_queries"));
    }
    cmd_list->ResolveQueryData(
        impl_->query_heap.Get(),
        D3D12_QUERY_TYPE_TIMESTAMP,
        first_query,
        query_count,
        impl_->readback_buffer.Get(),
        static_cast<UINT64>(first_query) * sizeof(std::uint64_t));
    return {};
}

core::Result<double> GpuTimestampProfiler::read_elapsed_ns(
    std::uint32_t start_query,
    std::uint32_t end_query) const noexcept {
    if (!impl_ || start_query >= impl_->max_queries || end_query >= impl_->max_queries) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "timestamp query index out of bounds"));
    }

    const std::uint32_t lo = (std::min)(start_query, end_query);
    const std::uint32_t hi = (std::max)(start_query, end_query);
    D3D12_RANGE read_range{
        static_cast<SIZE_T>(lo) * sizeof(std::uint64_t),
        static_cast<SIZE_T>(hi + 1u) * sizeof(std::uint64_t),
    };

    void* mapped = nullptr;
    const HRESULT hr = impl_->readback_buffer->Map(0, &read_range, &mapped);
    if (FAILED(hr) || mapped == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PlatformWin32,
            "failed to map timestamp readback buffer",
            static_cast<std::uint32_t>(hr)));
    }

    const auto* ticks = static_cast<const std::uint64_t*>(mapped);
    const std::uint64_t t0 = ticks[start_query];
    const std::uint64_t t1 = ticks[end_query];

    D3D12_RANGE written_range{0, 0};
    impl_->readback_buffer->Unmap(0, &written_range);

    if (t1 <= t0) {
        return 0.0;
    }
    const std::uint64_t delta = t1 - t0;
    const std::uint64_t freq = impl_->frequency_hz;
    const double whole_ns = static_cast<double>(delta / freq) * 1e9;
    const double rem_ns = (static_cast<double>(delta % freq) * 1e9) / static_cast<double>(freq);
    return whole_ns + rem_ns;
}

std::uint64_t GpuTimestampProfiler::timestamp_frequency_hz() const noexcept {
    return impl_ ? impl_->frequency_hz : 0ULL;
}

std::uint32_t GpuTimestampProfiler::max_queries() const noexcept {
    return impl_ ? impl_->max_queries : 0u;
}

}  // namespace pz::graphics
