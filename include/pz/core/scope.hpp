// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <concepts>
#include <type_traits>
#include <utility>

namespace pz::core {

template <typename F>
class ScopeExit {
public:
    constexpr explicit ScopeExit(F&& fn) noexcept(std::is_nothrow_move_constructible_v<F>)
        : fn_(std::move(fn)), active_(true) {}

    constexpr explicit ScopeExit(const F& fn) noexcept(std::is_nothrow_copy_constructible_v<F>)
        requires std::copy_constructible<F>
        : fn_(fn), active_(true) {}

    constexpr ScopeExit(ScopeExit&& other) noexcept(std::is_nothrow_move_constructible_v<F>)
        : fn_(std::move(other.fn_)), active_(std::exchange(other.active_, false)) {}

    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;
    ScopeExit& operator=(ScopeExit&&) = delete;

    constexpr ~ScopeExit() noexcept {
        if (active_) {
            fn_();
        }
    }

    constexpr void release() noexcept { active_ = false; }

    [[nodiscard]] constexpr bool active() const noexcept { return active_; }

private:
    F fn_;
    bool active_{false};
};

template <typename F>
ScopeExit(F) -> ScopeExit<F>;

template <typename F>
[[nodiscard]] constexpr ScopeExit<std::decay_t<F>> make_scope_exit(F&& fn) noexcept(
    std::is_nothrow_constructible_v<std::decay_t<F>, F&&>) {
    return ScopeExit<std::decay_t<F>>(std::forward<F>(fn));
}

template <typename Handle, typename Deleter, Handle InvalidValue = Handle{}>
class UniqueResource {
public:
    constexpr UniqueResource() noexcept(std::is_nothrow_default_constructible_v<Deleter>) = default;

    constexpr explicit UniqueResource(Handle handle) noexcept(
        std::is_nothrow_default_constructible_v<Deleter>)
        : handle_(handle) {}

    constexpr UniqueResource(Handle handle, Deleter deleter) noexcept(
        std::is_nothrow_move_constructible_v<Deleter>)
        : handle_(handle), deleter_(std::move(deleter)) {}

    constexpr UniqueResource(UniqueResource&& other) noexcept(
        std::is_nothrow_move_constructible_v<Deleter>)
        : handle_(std::exchange(other.handle_, InvalidValue)),
          deleter_(std::move(other.deleter_)) {}

    constexpr UniqueResource& operator=(UniqueResource&& other) noexcept(
        std::is_nothrow_move_assignable_v<Deleter>) {
        if (this != &other) {
            reset();
            handle_ = std::exchange(other.handle_, InvalidValue);
            deleter_ = std::move(other.deleter_);
        }
        return *this;
    }

    UniqueResource(const UniqueResource&) = delete;
    UniqueResource& operator=(const UniqueResource&) = delete;

    constexpr ~UniqueResource() noexcept { reset(); }

    [[nodiscard]] constexpr Handle get() const noexcept { return handle_; }

    [[nodiscard]] constexpr bool valid() const noexcept { return handle_ != InvalidValue; }

    [[nodiscard]] constexpr explicit operator bool() const noexcept { return valid(); }

    [[nodiscard]] constexpr Handle release() noexcept {
        return std::exchange(handle_, InvalidValue);
    }

    constexpr void reset(Handle new_handle = InvalidValue) noexcept {
        const Handle old = std::exchange(handle_, new_handle);
        if (old != InvalidValue) {
            deleter_(old);
        }
    }

    [[nodiscard]] constexpr Deleter& get_deleter() noexcept { return deleter_; }
    [[nodiscard]] constexpr const Deleter& get_deleter() const noexcept { return deleter_; }

private:
    Handle handle_{InvalidValue};
    Deleter deleter_{};
};

}  // namespace pz::core
