// SPDX-License-Identifier: GPL-3.0-or-later
#include <pz/services/input_service.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <mutex>

#include "pz/core/time.hpp"

namespace pz::services {

namespace {

// Standard ABI-compatible Win32 XInput 1.4 structures (resolved dynamically via GetProcAddress
// so pz_services has zero static XInput link dependency and never fails on headless hosts).
struct XInputGamepadAbi {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};

struct XInputStateAbi {
    DWORD dwPacketNumber;
    XInputGamepadAbi Gamepad;
};

struct XInputVibrationAbi {
    WORD wLeftMotorSpeed;
    WORD wRightMotorSpeed;
};

using FnXInputGetState = DWORD(WINAPI*)(DWORD, XInputStateAbi*);
using FnXInputSetState = DWORD(WINAPI*)(DWORD, XInputVibrationAbi*);

[[nodiscard]] float clamp_unit(float v) noexcept {
    return (std::max)(0.0f, (std::min)(1.0f, v));
}

[[nodiscard]] float normalize_trigger(float raw, float deadzone) noexcept {
    const float clamped = clamp_unit(raw);
    if (clamped <= deadzone || deadzone >= 0.999f) {
        return 0.0f;
    }
    return clamp_unit((clamped - deadzone) / (1.0f - deadzone));
}

[[nodiscard]] float short_to_signed_unit(SHORT v) noexcept {
    if (v >= 0) {
        return static_cast<float>(v) / 32767.0f;
    }
    return (std::max)(-1.0f, static_cast<float>(v) / 32768.0f);
}

}  // namespace

struct InputService::Impl {
    InputServiceConfig config{};
    InputBackendMode active_backend{InputBackendMode::SyntheticScripted};

    HMODULE xinput_mod{nullptr};
    FnXInputGetState fn_get_state{nullptr};
    FnXInputSetState fn_set_state{nullptr};

    mutable std::mutex mutex{};  // Level 5.60 independent leaf
    std::array<GamepadSnapshot, kMaxGamepadPorts> ports{};
    std::array<bool, kMaxGamepadPorts> has_explicit_override{};
    std::array<VibrationState, kMaxGamepadPorts> vibrations{};

    std::uint64_t total_polls{0};
    std::uint64_t synthetic_injections{0};
    std::uint64_t vibration_updates{0};
    double synthetic_time_sec{0.0};
};

void InputService::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

InputService::InputService(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

InputService::~InputService() noexcept {
    if (impl_ && impl_->xinput_mod != nullptr) {
        FreeLibrary(impl_->xinput_mod);
        impl_->xinput_mod = nullptr;
    }
}

void InputService::normalize_radial_deadzone(
    float raw_x,
    float raw_y,
    float deadzone,
    float& out_x,
    float& out_y) noexcept {
    const float clamped_dz = (std::max)(0.0f, (std::min)(0.99f, deadzone));
    const float mag = std::sqrt(raw_x * raw_x + raw_y * raw_y);
    if (mag <= clamped_dz || mag < 1e-6f) {
        out_x = 0.0f;
        out_y = 0.0f;
        return;
    }
    const float clamped_mag = (std::min)(1.0f, mag);
    const float scaled = (clamped_mag - clamped_dz) / (1.0f - clamped_dz);
    const float factor = scaled / mag;
    out_x = (std::max)(-1.0f, (std::min)(1.0f, raw_x * factor));
    out_y = (std::max)(-1.0f, (std::min)(1.0f, raw_y * factor));
}

core::Result<std::unique_ptr<InputService>> InputService::create(
    const InputServiceConfig& config) noexcept {
    if (config.left_stick_deadzone < 0.0f || config.left_stick_deadzone >= 1.0f ||
        config.right_stick_deadzone < 0.0f || config.right_stick_deadzone >= 1.0f ||
        config.trigger_deadzone < 0.0f || config.trigger_deadzone >= 1.0f) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "InputServiceConfig deadzones must lie in [0.0, 1.0)"));
    }

    try {
        std::unique_ptr<Impl, ImplDeleter> impl(new Impl());
        impl->config = config;
        impl->active_backend = InputBackendMode::SyntheticScripted;

        if (config.backend == InputBackendMode::HostXInputDynamic) {
            HMODULE mod = LoadLibraryExW(L"XInput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (mod != nullptr) {
                auto get_fn = reinterpret_cast<FnXInputGetState>(
                    GetProcAddress(mod, "XInputGetState"));
                auto set_fn = reinterpret_cast<FnXInputSetState>(
                    GetProcAddress(mod, "XInputSetState"));
                if (get_fn != nullptr && set_fn != nullptr) {
                    impl->xinput_mod = mod;
                    impl->fn_get_state = get_fn;
                    impl->fn_set_state = set_fn;
                    impl->active_backend = InputBackendMode::HostXInputDynamic;
                } else {
                    FreeLibrary(mod);
                }
            }
        }

        if (impl->active_backend == InputBackendMode::SyntheticScripted &&
            config.enable_procedural_synthetic_curve) {
            impl->ports[0].connected = true;
            impl->ports[0].sequence = 1;
            impl->ports[0].timestamp_ns = core::MonotonicClock::now().nanoseconds;
        }

        return std::unique_ptr<InputService>(new InputService(std::move(impl)));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory creating InputService"));
    }
}

core::Result<GamepadSnapshot> InputService::poll_port(std::uint32_t port) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "InputService is not initialized"));
    }
    if (port >= kMaxGamepadPorts) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "gamepad port out of bounds [0..3]"));
    }

    // Dynamic host XInput path (called outside internal mutex!)
    if (impl_->active_backend == InputBackendMode::HostXInputDynamic &&
        impl_->fn_get_state != nullptr) {
        XInputStateAbi xs{};
        const DWORD res = impl_->fn_get_state(port, &xs);
        const std::uint64_t now_ns = core::MonotonicClock::now().nanoseconds;

        GamepadSnapshot snap{};
        snap.timestamp_ns = now_ns;
        if (res == ERROR_SUCCESS) {
            snap.connected = true;
            snap.sequence = xs.dwPacketNumber;
            snap.buttons_mask = xs.Gamepad.wButtons;
            snap.left_trigger = normalize_trigger(
                static_cast<float>(xs.Gamepad.bLeftTrigger) / 255.0f,
                impl_->config.trigger_deadzone);
            snap.right_trigger = normalize_trigger(
                static_cast<float>(xs.Gamepad.bRightTrigger) / 255.0f,
                impl_->config.trigger_deadzone);
            normalize_radial_deadzone(
                short_to_signed_unit(xs.Gamepad.sThumbLX),
                short_to_signed_unit(xs.Gamepad.sThumbLY),
                impl_->config.left_stick_deadzone,
                snap.thumb_lx,
                snap.thumb_ly);
            normalize_radial_deadzone(
                short_to_signed_unit(xs.Gamepad.sThumbRX),
                short_to_signed_unit(xs.Gamepad.sThumbRY),
                impl_->config.right_stick_deadzone,
                snap.thumb_rx,
                snap.thumb_ry);
        }

        std::lock_guard lock(impl_->mutex);
        ++impl_->total_polls;
        impl_->ports[port] = snap;
        return snap;
    }

    std::lock_guard lock(impl_->mutex);
    ++impl_->total_polls;
    return impl_->ports[port];
}

core::Status InputService::inject_synthetic_state(
    std::uint32_t port,
    const GamepadSnapshot& state) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "InputService is not initialized"));
    }
    if (port >= kMaxGamepadPorts) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "gamepad port out of bounds [0..3]"));
    }

    GamepadSnapshot norm = state;
    norm.timestamp_ns = (state.timestamp_ns != 0)
                            ? state.timestamp_ns
                            : core::MonotonicClock::now().nanoseconds;
    norm.left_trigger = normalize_trigger(state.left_trigger, impl_->config.trigger_deadzone);
    norm.right_trigger = normalize_trigger(state.right_trigger, impl_->config.trigger_deadzone);
    normalize_radial_deadzone(
        state.thumb_lx, state.thumb_ly, impl_->config.left_stick_deadzone,
        norm.thumb_lx, norm.thumb_ly);
    normalize_radial_deadzone(
        state.thumb_rx, state.thumb_ry, impl_->config.right_stick_deadzone,
        norm.thumb_rx, norm.thumb_ry);

    std::lock_guard lock(impl_->mutex);
    norm.sequence = impl_->ports[port].sequence + 1u;
    impl_->ports[port] = norm;
    impl_->has_explicit_override[port] = true;
    ++impl_->synthetic_injections;
    return {};
}

void InputService::advance_synthetic_clock(double elapsed_sec) noexcept {
    if (!impl_ || impl_->active_backend != InputBackendMode::SyntheticScripted ||
        !impl_->config.enable_procedural_synthetic_curve) {
        return;
    }
    const std::uint64_t now_ns = core::MonotonicClock::now().nanoseconds;
    std::lock_guard lock(impl_->mutex);
    impl_->synthetic_time_sec = elapsed_sec;
    if (impl_->has_explicit_override[0]) {
        return;
    }

    auto& p0 = impl_->ports[0];
    p0.connected = true;
    ++p0.sequence;
    p0.timestamp_ns = now_ns;
    const float raw_lx = static_cast<float>(std::sin(elapsed_sec * 0.75) * 0.85);
    const float raw_ly = static_cast<float>(std::cos(elapsed_sec * 0.50) * 0.65);
    const float raw_rx = static_cast<float>(std::cos(elapsed_sec * 0.35) * 0.70);
    const float raw_ry = static_cast<float>(std::sin(elapsed_sec * 0.40) * 0.45);
    normalize_radial_deadzone(raw_lx, raw_ly, impl_->config.left_stick_deadzone, p0.thumb_lx, p0.thumb_ly);
    normalize_radial_deadzone(raw_rx, raw_ry, impl_->config.right_stick_deadzone, p0.thumb_rx, p0.thumb_ry);
    p0.left_trigger = normalize_trigger(
        static_cast<float>(0.5 + 0.5 * std::sin(elapsed_sec * 1.1)), impl_->config.trigger_deadzone);
    p0.right_trigger = normalize_trigger(
        static_cast<float>(0.5 + 0.5 * std::cos(elapsed_sec * 0.9)), impl_->config.trigger_deadzone);
    const auto phase = static_cast<std::uint64_t>(elapsed_sec * 2.0) & 3ULL;
    p0.buttons_mask = (phase == 0)   ? kGamepadButtonA
                      : (phase == 1) ? kGamepadButtonB
                      : (phase == 2) ? kGamepadButtonX
                                     : kGamepadButtonY;
}

core::Status InputService::set_vibration(
    std::uint32_t port,
    VibrationState vibration) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "InputService is not initialized"));
    }
    if (port >= kMaxGamepadPorts) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "gamepad port out of bounds [0..3]"));
    }

    VibrationState clamped{};
    clamped.low_freq_motor = clamp_unit(vibration.low_freq_motor);
    clamped.high_freq_motor = clamp_unit(vibration.high_freq_motor);

    {
        std::lock_guard lock(impl_->mutex);
        impl_->vibrations[port] = clamped;
        ++impl_->vibration_updates;
    }

    if (impl_->active_backend == InputBackendMode::HostXInputDynamic &&
        impl_->fn_set_state != nullptr) {
        XInputVibrationAbi xv{};
        xv.wLeftMotorSpeed = static_cast<WORD>(clamped.low_freq_motor * 65535.0f);
        xv.wRightMotorSpeed = static_cast<WORD>(clamped.high_freq_motor * 65535.0f);
        (void)impl_->fn_set_state(port, &xv);
    }
    return {};
}

core::Result<VibrationState> InputService::query_vibration(
    std::uint32_t port) const noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "InputService is not initialized"));
    }
    if (port >= kMaxGamepadPorts) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "gamepad port out of bounds [0..3]"));
    }
    std::lock_guard lock(impl_->mutex);
    return impl_->vibrations[port];
}

InputServiceMetrics InputService::metrics() const noexcept {
    InputServiceMetrics m{};
    if (!impl_) {
        return m;
    }
    std::lock_guard lock(impl_->mutex);
    m.total_polls = impl_->total_polls;
    m.synthetic_injections = impl_->synthetic_injections;
    m.vibration_updates = impl_->vibration_updates;
    m.xinput_dll_loaded = (impl_->xinput_mod != nullptr);
    m.active_backend = impl_->active_backend;
    for (const auto& p : impl_->ports) {
        if (p.connected) {
            ++m.connected_ports;
        }
    }
    return m;
}

}  // namespace pz::services
