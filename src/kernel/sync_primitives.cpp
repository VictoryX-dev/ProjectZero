// SPDX-License-Identifier: GPL-3.0-or-later
#include "pz/kernel/sync_primitives.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <numeric>
#include <thread>
#include <utility>
#include <vector>

#include "pz/core/checked_math.hpp"
#include "pz/core/scope.hpp"
#include "pz/platform/virtual_memory.hpp"

namespace pz::kernel {

namespace detail {

struct CancellationState {
    std::atomic<bool> cancelled{false};
    std::mutex mutex{};
    std::condition_variable done_cv{};
    std::uint64_t next_id{1};
    std::vector<std::pair<std::uint64_t, std::move_only_function<void()>>> subscribers{};
    bool invoking{false};
    std::thread::id invoker_tid{};
};

}  // namespace detail

namespace {

constexpr std::uint32_t kInfiniteWaitMs = 0xFFFFFFFFu;
constexpr std::uint32_t kWin32ErrorTimeout = 1460u;  // ERROR_TIMEOUT

[[nodiscard]] std::optional<core::Timestamp> compute_deadline(
    std::optional<core::Duration> timeout) noexcept {
    if (!timeout.has_value()) {
        return std::nullopt;
    }
    const core::Timestamp now = core::MonotonicClock::now();
    const auto sum = core::checked_add(now.nanoseconds, timeout->nanoseconds);
    if (!sum.has_value()) {
        return core::Timestamp{std::numeric_limits<std::uint64_t>::max()};
    }
    return core::Timestamp{sum.value()};
}

[[nodiscard]] std::uint32_t remaining_wait_ms(std::optional<core::Timestamp> deadline) noexcept {
    if (!deadline.has_value()) {
        return kInfiniteWaitMs;
    }
    const core::Timestamp now = core::MonotonicClock::now();
    if (now >= *deadline) {
        return 0u;
    }
    const std::uint64_t rem_ns = deadline->nanoseconds - now.nanoseconds;
    const std::uint64_t rem_ms = (rem_ns + 999'999ULL) / 1'000'000ULL;
    if (rem_ms == 0) {
        return 1u;
    }
    if (rem_ms >= static_cast<std::uint64_t>(kInfiniteWaitMs)) {
        return kInfiniteWaitMs - 1u;
    }
    return static_cast<std::uint32_t>(rem_ms);
}

[[nodiscard]] bool deadline_expired(std::optional<core::Timestamp> deadline) noexcept {
    if (!deadline.has_value()) {
        return false;
    }
    return core::MonotonicClock::now() >= *deadline;
}

}  // namespace

// ---------------------------------------------------------------------------
// CancellationToken / CancellationSource
// ---------------------------------------------------------------------------

bool CancellationToken::is_cancelled() const noexcept {
    return state_ != nullptr && state_->cancelled.load(std::memory_order_acquire);
}

std::uint64_t CancellationToken::subscribe(std::move_only_function<void()> callback) const noexcept {
    if (!state_ || !callback) {
        return 0;
    }
    {
        std::unique_lock lock{state_->mutex};
        if (state_->cancelled.load(std::memory_order_acquire)) {
            lock.unlock();
            callback();
            return 0;
        }
        try {
            const std::uint64_t id = state_->next_id++;
            state_->subscribers.emplace_back(id, std::move(callback));
            return id;
        } catch (const std::bad_alloc&) {
            return 0;
        }
    }
}

void CancellationToken::unsubscribe(std::uint64_t subscription_id) const noexcept {
    if (!state_ || subscription_id == 0) {
        return;
    }
    std::unique_lock lock{state_->mutex};
    const auto it = std::find_if(
        state_->subscribers.begin(),
        state_->subscribers.end(),
        [subscription_id](const auto& entry) noexcept { return entry.first == subscription_id; });
    if (it != state_->subscribers.end()) {
        state_->subscribers.erase(it);
    }
    // Wait until any in-progress request_cancel() callback invocation finishes so
    // stack-allocated WaitRegistration objects cannot be destroyed mid-callback.
    while (state_->invoking && state_->invoker_tid != std::this_thread::get_id()) {
        state_->done_cv.wait(lock);
    }
}

CancellationSource::CancellationSource()
    : state_(std::make_shared<detail::CancellationState>()) {}

void CancellationSource::request_cancel() noexcept {
    if (!state_) {
        return;
    }
    std::vector<std::pair<std::uint64_t, std::move_only_function<void()>>> local_subs{};
    {
        std::unique_lock lock{state_->mutex};
        if (state_->cancelled.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        local_subs = std::move(state_->subscribers);
        state_->subscribers.clear();
        state_->invoking = true;
        state_->invoker_tid = std::this_thread::get_id();
    }

    for (auto& [id, cb] : local_subs) {
        (void)id;
        if (cb) {
            cb();
        }
    }

    {
        std::unique_lock lock{state_->mutex};
        state_->invoking = false;
        state_->invoker_tid = {};
    }
    state_->done_cv.notify_all();
}

bool CancellationSource::is_cancelled() const noexcept {
    return state_ != nullptr && state_->cancelled.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// KernelEvent
// ---------------------------------------------------------------------------

KernelEvent::KernelEvent(EventType type, bool initial_state) noexcept
    : WaitableObject(KernelObjectType::Event),
      event_type_(type),
      signaled_(initial_state) {}

void KernelEvent::set() noexcept {
    std::unique_lock lock{state_mutex_};
    signaled_ = true;
    notify_waiters_unlocked(event_type_ == EventType::ManualReset);
}

void KernelEvent::reset() noexcept {
    std::unique_lock lock{state_mutex_};
    signaled_ = false;
}

bool KernelEvent::is_signaled() const noexcept {
    std::unique_lock lock{state_mutex_};
    return signaled_;
}

bool KernelEvent::can_satisfy_unlocked(std::uint64_t /*waiter_thread_id*/) const noexcept {
    return signaled_;
}

bool KernelEvent::commit_satisfy_unlocked(std::uint64_t /*waiter_thread_id*/) noexcept {
    if (event_type_ == EventType::AutoReset) {
        signaled_ = false;
    }
    return false;
}

// ---------------------------------------------------------------------------
// KernelMutex
// ---------------------------------------------------------------------------

KernelMutex::KernelMutex(bool initially_owned, std::uint64_t initial_owner_tid) noexcept
    : WaitableObject(KernelObjectType::Mutex) {
    if (initially_owned) {
        owner_tid_ = (initial_owner_tid != 0) ? initial_owner_tid : detail::current_host_thread_key();
        recursion_count_ = 1;
    }
}

core::Status KernelMutex::release_mutex(std::uint64_t caller_thread_id) noexcept {
    if (caller_thread_id == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "caller_thread_id must be non-zero"));
    }
    std::unique_lock lock{state_mutex_};
    if (owner_tid_ == 0 || owner_tid_ != caller_thread_id) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::PermissionDenied, "caller does not own mutex"));
    }
    --recursion_count_;
    if (recursion_count_ == 0) {
        owner_tid_ = 0;
        notify_waiters_unlocked(false);
    }
    return core::Status{};
}

void KernelMutex::abandon_by_owner(std::uint64_t dead_thread_id) noexcept {
    if (dead_thread_id == 0) {
        return;
    }
    std::unique_lock lock{state_mutex_};
    if (owner_tid_ == dead_thread_id) {
        owner_tid_ = 0;
        recursion_count_ = 0;
        abandoned_ = true;
        notify_waiters_unlocked(true);
    }
}

std::uint32_t KernelMutex::recursion_count() const noexcept {
    std::unique_lock lock{state_mutex_};
    return recursion_count_;
}

bool KernelMutex::is_abandoned() const noexcept {
    std::unique_lock lock{state_mutex_};
    return abandoned_;
}

std::uint64_t KernelMutex::owner_thread_id() const noexcept {
    std::unique_lock lock{state_mutex_};
    return owner_tid_;
}

bool KernelMutex::can_satisfy_unlocked(std::uint64_t waiter_thread_id) const noexcept {
    return owner_tid_ == 0 || owner_tid_ == waiter_thread_id;
}

bool KernelMutex::commit_satisfy_unlocked(std::uint64_t waiter_thread_id) noexcept {
    if (owner_tid_ == waiter_thread_id) {
        ++recursion_count_;
        return false;
    }
    const bool was_abandoned = abandoned_;
    abandoned_ = false;
    owner_tid_ = waiter_thread_id;
    recursion_count_ = 1;
    return was_abandoned;
}

// ---------------------------------------------------------------------------
// KernelSemaphore
// ---------------------------------------------------------------------------

KernelSemaphore::KernelSemaphore(std::uint32_t initial_count, std::uint32_t max_count) noexcept
    : WaitableObject(KernelObjectType::Semaphore),
      count_(0),
      max_count_(max_count == 0 ? 1u : max_count) {
    count_ = std::min(initial_count, max_count_);
}

core::Result<std::uint32_t> KernelSemaphore::release_semaphore(std::uint32_t count) noexcept {
    if (count == 0) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "release count must be greater than zero"));
    }
    std::unique_lock lock{state_mutex_};
    const std::uint64_t next = static_cast<std::uint64_t>(count_) + count;
    if (next > static_cast<std::uint64_t>(max_count_)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "semaphore release exceeds max_count"));
    }
    const std::uint32_t prev = count_;
    count_ = static_cast<std::uint32_t>(next);
    notify_waiters_unlocked(count > 1u);
    return prev;
}

std::uint32_t KernelSemaphore::current_count() const noexcept {
    std::unique_lock lock{state_mutex_};
    return count_;
}

bool KernelSemaphore::can_satisfy_unlocked(std::uint64_t /*waiter_thread_id*/) const noexcept {
    return count_ > 0;
}

bool KernelSemaphore::commit_satisfy_unlocked(std::uint64_t /*waiter_thread_id*/) noexcept {
    --count_;
    return false;
}

// ---------------------------------------------------------------------------
// WaitService
// ---------------------------------------------------------------------------

core::Result<WaitResult> WaitService::wait_single(
    WaitableObject& obj,
    std::uint64_t waiter_tid,
    std::optional<core::Duration> timeout,
    const CancellationToken* cancel) noexcept {
    const std::uint64_t effective_tid =
        (waiter_tid != 0) ? waiter_tid : detail::current_host_thread_key();

    // Fast path: check immediate satisfaction without subscribing to cancel or allocating.
    {
        std::unique_lock lock{obj.state_mutex()};
        if (obj.can_satisfy_unlocked(effective_tid)) {
            const bool abandoned = obj.commit_satisfy_unlocked(effective_tid);
            return WaitResult{
                .status = abandoned ? WaitStatus::Abandoned : WaitStatus::Signaled,
                .satisfied_index = 0,
                .any_abandoned = abandoned,
            };
        }
        if (cancel != nullptr && cancel->is_cancelled()) {
            return WaitResult{WaitStatus::Cancelled, 0, false};
        }
        if (timeout.has_value() && timeout->nanoseconds == 0) {
            return WaitResult{WaitStatus::Timeout, 0, false};
        }
    }

    const std::optional<core::Timestamp> deadline = compute_deadline(timeout);

    WaitRegistration reg{};
    reg.waiter_thread_id = effective_tid;
    reg.is_wait_all = false;

    std::uint64_t cancel_sub_id = 0;
    if (cancel != nullptr && cancel->valid()) {
        cancel_sub_id = cancel->subscribe([&reg]() noexcept { reg.wake(); });
    }
    const auto cancel_guard = core::make_scope_exit([cancel, cancel_sub_id]() noexcept {
        if (cancel != nullptr && cancel_sub_id != 0) {
            cancel->unsubscribe(cancel_sub_id);
        }
    });

    bool attached = false;
    for (;;) {
        std::uint32_t sleep_epoch = 0;
        std::uint32_t wait_ms = kInfiniteWaitMs;
        {
            std::unique_lock lock{obj.state_mutex()};
            if (attached) {
                obj.detach_waiter_unlocked(&reg);
                attached = false;
            }

            if (obj.can_satisfy_unlocked(effective_tid)) {
                const bool abandoned = obj.commit_satisfy_unlocked(effective_tid);
                return WaitResult{
                    .status = abandoned ? WaitStatus::Abandoned : WaitStatus::Signaled,
                    .satisfied_index = 0,
                    .any_abandoned = abandoned,
                };
            }

            // Capture epoch BEFORE observing cancel state so a concurrent request_cancel()
            // that runs right after our check increments wake_epoch beyond sleep_epoch.
            sleep_epoch = reg.wake_epoch.load(std::memory_order_acquire);
            if (cancel != nullptr && cancel->is_cancelled()) {
                return WaitResult{WaitStatus::Cancelled, 0, false};
            }

            if (deadline_expired(deadline)) {
                return WaitResult{WaitStatus::Timeout, 0, false};
            }
            wait_ms = remaining_wait_ms(deadline);

            try {
                obj.attach_waiter_unlocked(&reg);
                attached = true;
            } catch (const std::bad_alloc&) {
                return std::unexpected(core::Error::make(
                    core::ErrorCategory::OutOfMemory, "failed to attach waiter registration"));
            }
        }

        std::uint32_t os_err = 0;
        (void)detail::wait_on_address_raw(
            &reg.wake_epoch, &sleep_epoch, sizeof(sleep_epoch), wait_ms, os_err);
    }
}

core::Result<WaitResult> WaitService::wait_multiple(
    std::span<WaitableObject* const> objects,
    bool wait_all,
    std::uint64_t waiter_tid,
    std::optional<core::Duration> timeout,
    const CancellationToken* cancel) noexcept {
    if (objects.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "wait_multiple requires at least one object"));
    }

    const std::size_t n = objects.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (objects[i] == nullptr) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument, "wait_multiple received null object"));
        }
    }

    if (n == 1) {
        return wait_single(*objects[0], waiter_tid, timeout, cancel);
    }

    std::vector<std::size_t> lock_order{};
    try {
        lock_order.resize(n);
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate wait lock ordering"));
    }
    std::iota(lock_order.begin(), lock_order.end(), 0u);
    std::sort(lock_order.begin(), lock_order.end(), [&](std::size_t a, std::size_t b) noexcept {
        return objects[a]->object_id() < objects[b]->object_id();
    });

    // Reject duplicate objects (identical object_id would deadlock or break wait_all atomicity).
    for (std::size_t i = 1; i < n; ++i) {
        if (objects[lock_order[i - 1]]->object_id() == objects[lock_order[i]]->object_id()) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "wait_multiple rejects duplicate kernel objects"));
        }
    }

    const std::uint64_t effective_tid =
        (waiter_tid != 0) ? waiter_tid : detail::current_host_thread_key();
    const std::optional<core::Timestamp> deadline = compute_deadline(timeout);

    WaitRegistration reg{};
    reg.waiter_thread_id = effective_tid;
    reg.is_wait_all = wait_all;

    std::uint64_t cancel_sub_id = 0;
    if (cancel != nullptr && cancel->valid()) {
        cancel_sub_id = cancel->subscribe([&reg]() noexcept { reg.wake(); });
    }
    const auto cancel_guard = core::make_scope_exit([cancel, cancel_sub_id]() noexcept {
        if (cancel != nullptr && cancel_sub_id != 0) {
            cancel->unsubscribe(cancel_sub_id);
        }
    });

    std::vector<std::unique_lock<memory::ContentionMutex>> locks{};
    try {
        locks.reserve(n);
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to reserve wait lock array"));
    }

    bool attached = false;
    bool woke_once = false;

    for (;;) {
        std::uint32_t sleep_epoch = 0;
        std::uint32_t wait_ms = kInfiniteWaitMs;

        // Acquire all object state mutexes in strictly ascending immutable object_id() order.
        locks.clear();
        for (const std::size_t idx : lock_order) {
            locks.emplace_back(objects[idx]->state_mutex());
        }

        if (attached) {
            for (const std::size_t idx : lock_order) {
                objects[idx]->detach_waiter_unlocked(&reg);
            }
            attached = false;
        }

        if (!wait_all) {
            for (std::size_t i = 0; i < n; ++i) {
                if (objects[i]->can_satisfy_unlocked(effective_tid)) {
                    const bool abandoned = objects[i]->commit_satisfy_unlocked(effective_tid);
                    // Relay wakeup to any other already-satisfiable object whose single-waiter
                    // notification may have stopped at our WaitRegistration.
                    for (std::size_t j = 0; j < n; ++j) {
                        if (j != i && objects[j]->can_satisfy_unlocked(effective_tid)) {
                            objects[j]->notify_waiters_unlocked(false);
                        }
                    }
                    locks.clear();
                    return WaitResult{
                        .status = abandoned ? WaitStatus::Abandoned : WaitStatus::Signaled,
                        .satisfied_index = static_cast<std::uint32_t>(i),
                        .any_abandoned = abandoned,
                    };
                }
            }
        } else {
            bool all_ready = true;
            for (std::size_t i = 0; i < n; ++i) {
                if (!objects[i]->can_satisfy_unlocked(effective_tid)) {
                    all_ready = false;
                    break;
                }
            }
            if (all_ready) {
                bool any_abandoned = false;
                for (std::size_t i = 0; i < n; ++i) {
                    if (objects[i]->commit_satisfy_unlocked(effective_tid)) {
                        any_abandoned = true;
                    }
                }
                locks.clear();
                return WaitResult{
                    .status = any_abandoned ? WaitStatus::Abandoned : WaitStatus::Signaled,
                    .satisfied_index = 0,
                    .any_abandoned = any_abandoned,
                };
            }

            // Cannot satisfy all targets: re-notify other waiters on any already-signaled object
            // (preserving auto-reset signals for single/any waiters) while reg is detached.
            if (woke_once) {
                for (std::size_t i = 0; i < n; ++i) {
                    if (objects[i]->can_satisfy_unlocked(effective_tid)) {
                        objects[i]->notify_waiters_unlocked(false);
                    }
                }
            }
        }

        sleep_epoch = reg.wake_epoch.load(std::memory_order_acquire);
        if (cancel != nullptr && cancel->is_cancelled()) {
            locks.clear();
            return WaitResult{WaitStatus::Cancelled, 0, false};
        }

        if (deadline_expired(deadline)) {
            locks.clear();
            return WaitResult{WaitStatus::Timeout, 0, false};
        }
        wait_ms = remaining_wait_ms(deadline);

        std::size_t attached_count = 0;
        try {
            for (const std::size_t idx : lock_order) {
                objects[idx]->attach_waiter_unlocked(&reg);
                ++attached_count;
            }
            attached = true;
        } catch (const std::bad_alloc&) {
            for (std::size_t j = 0; j < attached_count; ++j) {
                objects[lock_order[j]]->detach_waiter_unlocked(&reg);
            }
            locks.clear();
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "failed to attach multi-wait registration"));
        }

        // Release all object locks before blocking in the OS.
        locks.clear();

        std::uint32_t os_err = 0;
        (void)detail::wait_on_address_raw(
            &reg.wake_epoch, &sleep_epoch, sizeof(sleep_epoch), wait_ms, os_err);
        woke_once = true;
    }
}

core::Result<WaitResult> WaitService::wait_handle(
    const GuestHandleTable& handles,
    GuestHandle handle,
    std::uint64_t waiter_tid,
    std::optional<core::Duration> timeout,
    const CancellationToken* cancel) noexcept {
    auto obj = handles.resolve_as<WaitableObject>(
        handle, KernelObjectType::Invalid, kAccessSynchronize);
    if (!obj.has_value()) {
        return std::unexpected(obj.error());
    }
    return wait_single(*obj.value(), waiter_tid, timeout, cancel);
}

core::Result<WaitResult> WaitService::wait_handles(
    const GuestHandleTable& handles,
    std::span<const GuestHandle> object_handles,
    bool wait_all,
    std::uint64_t waiter_tid,
    std::optional<core::Duration> timeout,
    const CancellationToken* cancel) noexcept {
    if (object_handles.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "wait_handles requires at least one handle"));
    }

    std::vector<KernelObjectRef<WaitableObject>> refs{};
    std::vector<WaitableObject*> ptrs{};
    try {
        refs.reserve(object_handles.size());
        ptrs.reserve(object_handles.size());
    } catch (const std::bad_alloc&) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "failed to allocate handle wait list"));
    }

    for (const GuestHandle h : object_handles) {
        auto resolved = handles.resolve_as<WaitableObject>(
            h, KernelObjectType::Invalid, kAccessSynchronize);
        if (!resolved.has_value()) {
            return std::unexpected(resolved.error());
        }
        ptrs.push_back(resolved.value().get());
        refs.push_back(std::move(resolved.value()));
    }

    // refs remain alive across the entire blocking wait even if handles are closed concurrently.
    return wait_multiple(ptrs, wait_all, waiter_tid, timeout, cancel);
}

// ---------------------------------------------------------------------------
// AddressWaitService
// ---------------------------------------------------------------------------

core::Result<WaitStatus> AddressWaitService::wait_on_guest_address(
    memory::GuestVaManager& va_mgr,
    memory::VaHandle alloc_handle,
    core::GuestVirtAddr guest_addr,
    const void* compare_value,
    std::size_t value_size,
    std::optional<core::Duration> timeout,
    const CancellationToken* cancel) noexcept {
    if (compare_value == nullptr) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "compare_value must not be null"));
    }
    if (value_size != 1 && value_size != 2 && value_size != 4 && value_size != 8) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "wait_on_guest_address value_size must be 1, 2, 4, or 8 bytes"));
    }
    if (!core::is_aligned(guest_addr.value(), value_size)) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::AlignmentViolation,
            "wait_on_guest_address guest_addr must be naturally aligned to value_size"));
    }

    // Pin allocation for the entire duration of the blocking wait.
    auto pin_res = va_mgr.pin_allocation(alloc_handle);
    if (!pin_res.has_value()) {
        return std::unexpected(pin_res.error());
    }
    memory::VaPinGuard pin_guard = std::move(pin_res.value());

    const auto alloc_info = va_mgr.query_allocation(alloc_handle);
    if (!alloc_info.has_value()) {
        return std::unexpected(alloc_info.error());
    }
    if (guest_addr.value() < alloc_info->guest_base.value()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "guest_addr precedes pinned allocation"));
    }
    const std::uint64_t offset = guest_addr.value() - alloc_info->guest_base.value();
    const auto bounds = core::validate_subrange(alloc_info->size.value(), offset, value_size);
    if (!bounds.has_value()) {
        return std::unexpected(bounds.error());
    }

    const auto host_res = va_mgr.translate(
        guest_addr, core::ByteSize{value_size}, platform::vm::PageAccess::ReadOnly);
    if (!host_res.has_value()) {
        return std::unexpected(host_res.error());
    }
    void* const host_ptr = host_res.value().as_ptr();

    // Snapshot compare bytes into local aligned buffer for WaitOnAddress.
    alignas(8) std::byte compare_buf[8]{};
    std::memcpy(compare_buf, compare_value, value_size);

    std::uint64_t cancel_sub_id = 0;
    if (cancel != nullptr && cancel->valid()) {
        cancel_sub_id = cancel->subscribe([host_ptr]() noexcept {
            detail::wake_by_address_all_raw(host_ptr);
        });
    }
    const auto cancel_guard = core::make_scope_exit([cancel, cancel_sub_id]() noexcept {
        if (cancel != nullptr && cancel_sub_id != 0) {
            cancel->unsubscribe(cancel_sub_id);
        }
    });

    const bool has_cancel = (cancel != nullptr && cancel->valid());
    const std::optional<core::Timestamp> deadline = compute_deadline(timeout);

    for (;;) {
        if (cancel != nullptr && cancel->is_cancelled()) {
            return WaitStatus::Cancelled;
        }
        if (std::memcmp(host_ptr, compare_buf, value_size) != 0) {
            return WaitStatus::Signaled;
        }
        if (deadline_expired(deadline)) {
            return WaitStatus::Timeout;
        }

        // Because request_cancel() cannot mutate guest memory, bound each WaitOnAddress
        // slice when a CancellationToken is active so a cancel racing between the check above
        // and parking cannot sleep indefinitely (while WakeByAddressAll wakes immediately
        // when already parked). Keep INFINITE unsliced when no cancel token is supplied.
        constexpr std::uint32_t kCancelWaitSliceMs = 5u;
        std::uint32_t wait_ms = remaining_wait_ms(deadline);
        if (has_cancel) {
            wait_ms = std::min<std::uint32_t>(wait_ms, kCancelWaitSliceMs);
        }
        std::uint32_t os_err = 0;
        const bool ok = detail::wait_on_address_raw(
            host_ptr, compare_buf, value_size, wait_ms, os_err);

        if (!ok && os_err != kWin32ErrorTimeout) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::PlatformWin32, "WaitOnAddress failed", os_err));
        }

        if (cancel != nullptr && cancel->is_cancelled()) {
            return WaitStatus::Cancelled;
        }
        if (std::memcmp(host_ptr, compare_buf, value_size) != 0) {
            return WaitStatus::Signaled;
        }
        if (!ok && os_err == kWin32ErrorTimeout && deadline_expired(deadline)) {
            return WaitStatus::Timeout;
        }
    }
}

core::Status AddressWaitService::wake_guest_address_single(
    memory::GuestVaManager& va_mgr,
    core::GuestVirtAddr guest_addr) noexcept {
    const auto host_res = va_mgr.translate(
        guest_addr, core::ByteSize{1}, platform::vm::PageAccess::ReadOnly);
    if (!host_res.has_value()) {
        return std::unexpected(host_res.error());
    }
    detail::wake_by_address_single_raw(host_res.value().as_ptr());
    return core::Status{};
}

core::Status AddressWaitService::wake_guest_address_all(
    memory::GuestVaManager& va_mgr,
    core::GuestVirtAddr guest_addr) noexcept {
    const auto host_res = va_mgr.translate(
        guest_addr, core::ByteSize{1}, platform::vm::PageAccess::ReadOnly);
    if (!host_res.has_value()) {
        return std::unexpected(host_res.error());
    }
    detail::wake_by_address_all_raw(host_res.value().as_ptr());
    return core::Status{};
}

}  // namespace pz::kernel
