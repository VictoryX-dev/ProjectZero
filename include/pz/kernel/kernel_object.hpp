// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "pz/memory/os_memory_interface.hpp"

namespace pz::kernel {

enum class KernelObjectType : std::uint8_t {
    Invalid = 0,
    Event = 1,
    Mutex = 2,
    Semaphore = 3,
    Thread = 4,
    Timer = 5,
    File = 6,
};

enum AccessRights : std::uint32_t {
    kAccessNone = 0,
    kAccessQuery = 1u << 0,
    kAccessSynchronize = 1u << 1,
    kAccessModifyState = 1u << 2,
    kAccessRead = 1u << 3,
    kAccessWrite = 1u << 4,
    kAccessAll = 0x1Fu,
};

enum class WaitStatus : std::uint8_t {
    Signaled = 0,
    Abandoned = 1,
    Timeout = 2,
    Cancelled = 3,
};

struct WaitResult {
    WaitStatus status{WaitStatus::Signaled};
    std::uint32_t satisfied_index{0};  // For wait_any (0 for wait_single / wait_all)
    bool any_abandoned{false};
};

class GuestHandleTable;

class KernelObject {
public:
    explicit KernelObject(KernelObjectType type) noexcept;
    virtual ~KernelObject() = default;

    KernelObject(const KernelObject&) = delete;
    KernelObject& operator=(const KernelObject&) = delete;

    [[nodiscard]] KernelObjectType object_type() const noexcept { return type_; }
    [[nodiscard]] std::uint64_t object_id() const noexcept { return object_id_; }

    void retain() const noexcept;
    void release() const noexcept;
    [[nodiscard]] std::uint64_t ref_count() const noexcept;

    virtual void on_all_handles_closed() noexcept {}

private:
    friend class GuestHandleTable;

    void increment_handle_count() const noexcept {
        open_handle_count_.fetch_add(1, std::memory_order_relaxed);
    }

    [[nodiscard]] bool decrement_handle_count_is_zero() const noexcept {
        return open_handle_count_.fetch_sub(1, std::memory_order_acq_rel) == 1;
    }

    KernelObjectType type_{KernelObjectType::Invalid};
    std::uint64_t object_id_{0};
    mutable std::atomic<std::uint64_t> ref_count_{1};
    mutable std::atomic<std::uint64_t> open_handle_count_{0};
};

template <typename T>
class KernelObjectRef {
public:
    using element_type = T;

    constexpr KernelObjectRef() noexcept = default;
    constexpr KernelObjectRef(std::nullptr_t) noexcept : ptr_(nullptr) {}

    // Adopts an existing reference (matches KernelObject's initial ref_count_ == 1).
    explicit KernelObjectRef(T* ptr) noexcept : ptr_(ptr) {}

    ~KernelObjectRef() noexcept { reset(); }

    KernelObjectRef(const KernelObjectRef& other) noexcept : ptr_(other.ptr_) {
        if (ptr_ != nullptr) {
            ptr_->retain();
        }
    }

    KernelObjectRef(KernelObjectRef&& other) noexcept
        : ptr_(std::exchange(other.ptr_, nullptr)) {}

    template <typename U>
        requires std::convertible_to<U*, T*>
    KernelObjectRef(const KernelObjectRef<U>& other) noexcept : ptr_(other.get()) {
        if (ptr_ != nullptr) {
            ptr_->retain();
        }
    }

    template <typename U>
        requires std::convertible_to<U*, T*>
    KernelObjectRef(KernelObjectRef<U>&& other) noexcept : ptr_(other.release()) {}

    KernelObjectRef& operator=(std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    KernelObjectRef& operator=(const KernelObjectRef& other) noexcept {
        if (this != &other) {
            if (other.ptr_ != nullptr) {
                other.ptr_->retain();
            }
            T* const old = std::exchange(ptr_, other.ptr_);
            if (old != nullptr) {
                old->release();
            }
        }
        return *this;
    }

    KernelObjectRef& operator=(KernelObjectRef&& other) noexcept {
        if (this != &other) {
            T* const old = std::exchange(ptr_, std::exchange(other.ptr_, nullptr));
            if (old != nullptr) {
                old->release();
            }
        }
        return *this;
    }

    template <typename U>
        requires std::convertible_to<U*, T*>
    KernelObjectRef& operator=(const KernelObjectRef<U>& other) noexcept {
        T* const next = other.get();
        if (next != nullptr) {
            next->retain();
        }
        T* const old = std::exchange(ptr_, next);
        if (old != nullptr) {
            old->release();
        }
        return *this;
    }

    template <typename U>
        requires std::convertible_to<U*, T*>
    KernelObjectRef& operator=(KernelObjectRef<U>&& other) noexcept {
        T* const old = std::exchange(ptr_, other.release());
        if (old != nullptr) {
            old->release();
        }
        return *this;
    }

    [[nodiscard]] static KernelObjectRef adopt(T* ptr) noexcept {
        return KernelObjectRef{ptr};
    }

    [[nodiscard]] static KernelObjectRef retain_raw(T* ptr) noexcept {
        if (ptr != nullptr) {
            ptr->retain();
        }
        return KernelObjectRef{ptr};
    }

    [[nodiscard]] T* get() const noexcept { return ptr_; }
    [[nodiscard]] T* operator->() const noexcept { return ptr_; }
    [[nodiscard]] T& operator*() const noexcept { return *ptr_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }

    void reset(T* ptr = nullptr) noexcept {
        T* const old = std::exchange(ptr_, ptr);
        if (old != nullptr) {
            old->release();
        }
    }

    [[nodiscard]] T* release() noexcept { return std::exchange(ptr_, nullptr); }

    void swap(KernelObjectRef& other) noexcept { std::swap(ptr_, other.ptr_); }

    template <typename U>
    [[nodiscard]] bool operator==(const KernelObjectRef<U>& other) const noexcept {
        return ptr_ == other.get();
    }

    [[nodiscard]] bool operator==(std::nullptr_t) const noexcept { return ptr_ == nullptr; }

private:
    template <typename U>
    friend class KernelObjectRef;

    T* ptr_{nullptr};
};

struct WaitRegistration {
    std::atomic<std::uint32_t> wake_epoch{0};
    std::uint64_t waiter_thread_id{0};
    bool is_wait_all{false};

    void wake() noexcept;
};

class WaitService;

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

class WaitableObject : public KernelObject {
public:
    explicit WaitableObject(KernelObjectType type) noexcept;
    ~WaitableObject() override = default;

    [[nodiscard]] memory::ContentionMutex& state_mutex() const noexcept { return state_mutex_; }

    // Called ONLY while holding state_mutex_!
    [[nodiscard]] virtual bool can_satisfy_unlocked(
        std::uint64_t waiter_thread_id) const noexcept = 0;

    // Returns true if acquisition was abandoned (for Mutex), false for normal Signaled.
    [[nodiscard]] virtual bool commit_satisfy_unlocked(
        std::uint64_t waiter_thread_id) noexcept = 0;

    void attach_waiter_unlocked(WaitRegistration* reg);
    void detach_waiter_unlocked(WaitRegistration* reg) noexcept;

protected:
    friend class WaitService;

    void notify_waiters_unlocked(bool wake_all) noexcept;

    // Level 0.95 lock (ADR-018): acquired in strictly ascending object_id() order;
    // never held across blocking OS waits.
    mutable memory::ContentionMutex state_mutex_{};
    std::vector<WaitRegistration*> waiters_{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace detail {

[[nodiscard]] bool wait_on_address_raw(
    volatile void* address,
    void* compare_address,
    std::size_t address_size,
    std::uint32_t timeout_ms,
    std::uint32_t& out_os_error) noexcept;

void wake_by_address_single_raw(void* address) noexcept;
void wake_by_address_all_raw(void* address) noexcept;

[[nodiscard]] std::uint64_t current_host_thread_key() noexcept;

}  // namespace detail

}  // namespace pz::kernel
