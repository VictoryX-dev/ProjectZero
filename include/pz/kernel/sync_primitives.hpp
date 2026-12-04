// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>

#include "pz/core/error.hpp"
#include "pz/core/time.hpp"
#include "pz/core/types.hpp"
#include "pz/kernel/handle_table.hpp"
#include "pz/kernel/kernel_object.hpp"
#include "pz/memory/guest_va_manager.hpp"

namespace pz::kernel {

class CancellationSource;

namespace detail {
struct CancellationState;
}

class CancellationToken {
public:
    CancellationToken() noexcept = default;
    CancellationToken(const CancellationToken&) noexcept = default;
    CancellationToken(CancellationToken&&) noexcept = default;
    CancellationToken& operator=(const CancellationToken&) noexcept = default;
    CancellationToken& operator=(CancellationToken&&) noexcept = default;
    ~CancellationToken() noexcept = default;

    [[nodiscard]] bool is_cancelled() const noexcept;
    [[nodiscard]] bool valid() const noexcept { return state_ != nullptr; }

    [[nodiscard]] std::uint64_t subscribe(std::move_only_function<void()> callback) const noexcept;
    void unsubscribe(std::uint64_t subscription_id) const noexcept;

private:
    friend class CancellationSource;
    explicit CancellationToken(std::shared_ptr<detail::CancellationState> state) noexcept
        : state_(std::move(state)) {}

    std::shared_ptr<detail::CancellationState> state_{};
};

class CancellationSource {
public:
    CancellationSource();
    ~CancellationSource() noexcept = default;

    CancellationSource(const CancellationSource&) = delete;
    CancellationSource& operator=(const CancellationSource&) = delete;
    CancellationSource(CancellationSource&&) noexcept = default;
    CancellationSource& operator=(CancellationSource&&) noexcept = default;

    [[nodiscard]] CancellationToken token() const noexcept { return CancellationToken{state_}; }
    void request_cancel() noexcept;
    [[nodiscard]] bool is_cancelled() const noexcept;

private:
    std::shared_ptr<detail::CancellationState> state_{};
};

enum class EventType : std::uint8_t {
    ManualReset = 0,
    AutoReset = 1,
};

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class KernelEvent final : public WaitableObject {
public:
    explicit KernelEvent(EventType type, bool initial_state = false) noexcept;
    ~KernelEvent() override = default;

    [[nodiscard]] EventType event_type() const noexcept { return event_type_; }

    void set() noexcept;
    void reset() noexcept;
    [[nodiscard]] bool is_signaled() const noexcept;

    [[nodiscard]] bool can_satisfy_unlocked(std::uint64_t waiter_thread_id) const noexcept override;
    [[nodiscard]] bool commit_satisfy_unlocked(std::uint64_t waiter_thread_id) noexcept override;

private:
    EventType event_type_{EventType::ManualReset};
    bool signaled_{false};
};

class KernelMutex final : public WaitableObject {
public:
    explicit KernelMutex(
        bool initially_owned = false,
        std::uint64_t initial_owner_tid = 0) noexcept;
    ~KernelMutex() override = default;

    [[nodiscard]] core::Status release_mutex(std::uint64_t caller_thread_id) noexcept;
    void abandon_by_owner(std::uint64_t dead_thread_id) noexcept;

    [[nodiscard]] std::uint32_t recursion_count() const noexcept;
    [[nodiscard]] bool is_abandoned() const noexcept;
    [[nodiscard]] std::uint64_t owner_thread_id() const noexcept;

    [[nodiscard]] bool can_satisfy_unlocked(std::uint64_t waiter_thread_id) const noexcept override;
    [[nodiscard]] bool commit_satisfy_unlocked(std::uint64_t waiter_thread_id) noexcept override;

private:
    std::uint64_t owner_tid_{0};
    std::uint32_t recursion_count_{0};
    bool abandoned_{false};
};

class KernelSemaphore final : public WaitableObject {
public:
    KernelSemaphore(std::uint32_t initial_count, std::uint32_t max_count) noexcept;
    ~KernelSemaphore() override = default;

    [[nodiscard]] core::Result<std::uint32_t> release_semaphore(std::uint32_t count = 1) noexcept;

    [[nodiscard]] std::uint32_t current_count() const noexcept;
    [[nodiscard]] std::uint32_t max_count() const noexcept { return max_count_; }

    [[nodiscard]] bool can_satisfy_unlocked(std::uint64_t waiter_thread_id) const noexcept override;
    [[nodiscard]] bool commit_satisfy_unlocked(std::uint64_t waiter_thread_id) noexcept override;

private:
    std::uint32_t count_{0};
    std::uint32_t max_count_{1};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

class WaitService {
public:
    [[nodiscard]] static core::Result<WaitResult> wait_single(
        WaitableObject& obj,
        std::uint64_t waiter_tid,
        std::optional<core::Duration> timeout = std::nullopt,
        const CancellationToken* cancel = nullptr) noexcept;

    [[nodiscard]] static core::Result<WaitResult> wait_multiple(
        std::span<WaitableObject* const> objects,
        bool wait_all,
        std::uint64_t waiter_tid,
        std::optional<core::Duration> timeout = std::nullopt,
        const CancellationToken* cancel = nullptr) noexcept;

    [[nodiscard]] static core::Result<WaitResult> wait_handle(
        const GuestHandleTable& handles,
        GuestHandle handle,
        std::uint64_t waiter_tid,
        std::optional<core::Duration> timeout = std::nullopt,
        const CancellationToken* cancel = nullptr) noexcept;

    [[nodiscard]] static core::Result<WaitResult> wait_handles(
        const GuestHandleTable& handles,
        std::span<const GuestHandle> object_handles,
        bool wait_all,
        std::uint64_t waiter_tid,
        std::optional<core::Duration> timeout = std::nullopt,
        const CancellationToken* cancel = nullptr) noexcept;
};

class AddressWaitService {
public:
    [[nodiscard]] static core::Result<WaitStatus> wait_on_guest_address(
        memory::GuestVaManager& va_mgr,
        memory::VaHandle alloc_handle,
        core::GuestVirtAddr guest_addr,
        const void* compare_value,
        std::size_t value_size,
        std::optional<core::Duration> timeout = std::nullopt,
        const CancellationToken* cancel = nullptr) noexcept;

    [[nodiscard]] static core::Status wake_guest_address_single(
        memory::GuestVaManager& va_mgr,
        core::GuestVirtAddr guest_addr) noexcept;

    [[nodiscard]] static core::Status wake_guest_address_all(
        memory::GuestVaManager& va_mgr,
        core::GuestVirtAddr guest_addr) noexcept;
};

}  // namespace pz::kernel
