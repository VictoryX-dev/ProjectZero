// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <memory>

#include "pz/core/error.hpp"

namespace pz::services {

inline constexpr std::uint32_t kMaxGamepadPorts = 4;

inline constexpr std::uint32_t kGamepadButtonDpadUp = 1u << 0u;
inline constexpr std::uint32_t kGamepadButtonDpadDown = 1u << 1u;
inline constexpr std::uint32_t kGamepadButtonDpadLeft = 1u << 2u;
inline constexpr std::uint32_t kGamepadButtonDpadRight = 1u << 3u;
inline constexpr std::uint32_t kGamepadButtonStart = 1u << 4u;
inline constexpr std::uint32_t kGamepadButtonBack = 1u << 5u;
inline constexpr std::uint32_t kGamepadButtonLeftThumb = 1u << 6u;
inline constexpr std::uint32_t kGamepadButtonRightThumb = 1u << 7u;
inline constexpr std::uint32_t kGamepadButtonLeftShoulder = 1u << 8u;
inline constexpr std::uint32_t kGamepadButtonRightShoulder = 1u << 9u;
inline constexpr std::uint32_t kGamepadButtonA = 1u << 12u;
inline constexpr std::uint32_t kGamepadButtonB = 1u << 13u;
inline constexpr std::uint32_t kGamepadButtonX = 1u << 14u;
inline constexpr std::uint32_t kGamepadButtonY = 1u << 15u;

enum class InputBackendMode : std::uint8_t {
    SyntheticScripted = 0,
    HostXInputDynamic = 1,
};

struct GamepadSnapshot {
    std::uint64_t sequence{0};
    std::uint64_t timestamp_ns{0};
    bool connected{false};
    std::uint32_t buttons_mask{0};
    float left_trigger{0.0f};
    float right_trigger{0.0f};
    float thumb_lx{0.0f};
    float thumb_ly{0.0f};
    float thumb_rx{0.0f};
    float thumb_ry{0.0f};
};

struct VibrationState {
    float low_freq_motor{0.0f};
    float high_freq_motor{0.0f};
};

struct InputServiceConfig {
    InputBackendMode backend{InputBackendMode::SyntheticScripted};
    float left_stick_deadzone{0.20f};
    float right_stick_deadzone{0.20f};
    float trigger_deadzone{0.05f};
    bool enable_procedural_synthetic_curve{true};
};

struct InputServiceMetrics {
    std::uint64_t total_polls{0};
    std::uint64_t synthetic_injections{0};
    std::uint64_t vibration_updates{0};
    std::uint32_t connected_ports{0};
    bool xinput_dll_loaded{false};
    InputBackendMode active_backend{InputBackendMode::SyntheticScripted};
};

// Lock Level 5.60 independent leaf service (ADR-036):
// Never acquires locks in pz_exec, pz_kernel, or pz_graphics; zero hot-path allocations.
class InputService {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<InputService>> create(
        const InputServiceConfig& config = {}) noexcept;

    ~InputService() noexcept;

    InputService(const InputService&) = delete;
    InputService& operator=(const InputService&) = delete;

    // Polls port [0..3], returning a radial-deadzone-normalized GamepadSnapshot.
    [[nodiscard]] core::Result<GamepadSnapshot> poll_port(std::uint32_t port) noexcept;

    // Injects an explicit synthetic state on port [0..3] (applies deadzone normalization).
    [[nodiscard]] core::Status inject_synthetic_state(
        std::uint32_t port,
        const GamepadSnapshot& state) noexcept;

    // Advances the deterministic procedural synthetic camera/action curve on port 0.
    void advance_synthetic_clock(double elapsed_sec) noexcept;

    [[nodiscard]] core::Status set_vibration(
        std::uint32_t port,
        VibrationState vibration) noexcept;

    [[nodiscard]] core::Result<VibrationState> query_vibration(
        std::uint32_t port) const noexcept;

    // Pure radial deadzone normalization mapping magnitude [deadzone..1] -> [0..1].
    static void normalize_radial_deadzone(
        float raw_x,
        float raw_y,
        float deadzone,
        float& out_x,
        float& out_y) noexcept;

    [[nodiscard]] InputServiceMetrics metrics() const noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit InputService(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::services
