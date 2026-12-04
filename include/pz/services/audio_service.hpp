// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <memory>
#include <span>

#include "pz/core/error.hpp"

namespace pz::services {

inline constexpr std::uint32_t kAudioSampleRateHz = 48000;
inline constexpr std::uint32_t kAudioChannels = 2;
inline constexpr std::uint32_t kMaxAudioVoices = 32;

enum class AudioBackendMode : std::uint8_t {
    NullDeterministic = 0,
    WasapiSharedOptional = 1,
};

struct AudioServiceConfig {
    AudioBackendMode backend{AudioBackendMode::NullDeterministic};
    std::uint32_t quantum_frames{480};      // 256 or 480 frames (10 ms @ 48 kHz)
    std::uint32_t voice_ring_frames{4800};  // Pre-allocated bounded ring per voice (100 ms)
    float master_gain{1.0f};
};

struct AudioVoiceParams {
    float gain{1.0f};
    float pan{0.0f};  // [-1.0 = full left, 0.0 = center, +1.0 = full right]
};

struct AudioServiceMetrics {
    std::uint64_t quanta_mixed{0};
    std::uint64_t frames_mixed{0};
    std::uint64_t voice_submissions{0};
    std::uint64_t buffer_underruns{0};
    std::uint64_t buffer_overruns{0};
    float peak_abs_sample{0.0f};
    std::uint32_t active_voices{0};
    AudioBackendMode active_backend{AudioBackendMode::NullDeterministic};
};

// Lock Level 5.60 independent leaf audio mixer (ADR-036):
// Fixed 48 kHz stereo float32, up to 32 voices, bounded pre-allocated rings (zero hot-path
// allocations), deterministic [-1, +1] clamping, and optional non-blocking WASAPI shared pull
// thread falling back cleanly to NullDeterministic when headless / no endpoint exists.
class AudioService {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<AudioService>> create(
        const AudioServiceConfig& config = {}) noexcept;

    ~AudioService() noexcept;

    AudioService(const AudioService&) = delete;
    AudioService& operator=(const AudioService&) = delete;

    // Appends interleaved stereo float32 samples into voice [0..31]'s bounded ring buffer.
    // Returns the number of stereo frames accepted (increments buffer_overruns if truncated).
    [[nodiscard]] core::Result<std::uint32_t> submit_voice_f32(
        std::uint32_t voice_id,
        std::span<const float> interleaved_stereo_samples,
        const AudioVoiceParams& params = {}) noexcept;

    [[nodiscard]] core::Status set_voice_params(
        std::uint32_t voice_id,
        const AudioVoiceParams& params) noexcept;

    [[nodiscard]] core::Status clear_voice(std::uint32_t voice_id) noexcept;

    void set_master_gain(float gain) noexcept;

    // Deterministically mixes the next audio quantum (up to out_interleaved_stereo.size() / 2
    // frames) across all active voices with gain/pan and [-1.0, +1.0] clamping.
    [[nodiscard]] core::Result<std::uint32_t> mix_next_quantum(
        std::span<float> out_interleaved_stereo) noexcept;

    [[nodiscard]] std::uint32_t quantum_frames() const noexcept;
    [[nodiscard]] AudioServiceMetrics metrics() const noexcept;

    void shutdown() noexcept;

private:
    struct Impl;
    struct ImplDeleter {
        void operator()(Impl* p) const noexcept;
    };

    explicit AudioService(std::unique_ptr<Impl, ImplDeleter> impl) noexcept;

    std::unique_ptr<Impl, ImplDeleter> impl_{nullptr};
};

}  // namespace pz::services
