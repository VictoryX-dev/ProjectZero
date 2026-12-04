// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "pz/core/error.hpp"

namespace pz::services {

inline constexpr std::uint32_t kAudioSampleRateHz = 48000;
inline constexpr std::uint32_t kAudioChannels = 2;
inline constexpr std::uint32_t kMaxAudioVoices = 32;

enum class AudioBackendMode : std::uint8_t {
    NullDeterministic = 0,
    WasapiSharedOptional = 1,
};

enum class AudioChannelLayout : std::uint8_t {
    Mono = 1,
    Stereo = 2,
    Surround5_1 = 6,
    Surround7_1 = 8,
};

enum class AudioCodecFormat : std::uint8_t {
    PcmFloat32 = 0,
    ImaAdpcm = 1,
    Xma2Unsupported = 2,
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

struct SpatialAudioListener {
    float position[3]{0.0f, 0.0f, 0.0f};
    float forward[3]{0.0f, 0.0f, 1.0f};
    float up[3]{0.0f, 1.0f, 0.0f};
};

struct SpatialAudioEmitter {
    float position[3]{0.0f, 0.0f, 0.0f};
    float min_distance{1.0f};
    float max_distance{100.0f};
    float rolloff_factor{1.0f};
    float gain{1.0f};
};

struct SpatialGainResult {
    float distance{0.0f};
    float attenuated_gain{1.0f};
    float stereo_pan{0.0f};
    // Speaker order: FL(0), FR(1), FC(2), LFE(3), BL(4), BR(5), SL(6), SR(7)
    std::array<float, 8> speaker_gains{};
};

struct AudioServiceMetrics {
    std::uint64_t quanta_mixed{0};
    std::uint64_t frames_mixed{0};
    std::uint64_t voice_submissions{0};
    std::uint64_t multichannel_submissions{0};
    std::uint64_t spatial_submissions{0};
    std::uint64_t adpcm_blocks_decoded{0};
    std::uint64_t buffer_underruns{0};
    std::uint64_t buffer_overruns{0};
    float peak_abs_sample{0.0f};
    std::uint32_t active_voices{0};
    AudioBackendMode active_backend{AudioBackendMode::NullDeterministic};
};

// Clean-room 3D spatial distance attenuation & stereo/5.1/7.1 speaker panning (ADR-046).
[[nodiscard]] SpatialGainResult compute_spatial_voice_gains(
    const SpatialAudioListener& listener,
    const SpatialAudioEmitter& emitter,
    AudioChannelLayout layout = AudioChannelLayout::Surround5_1) noexcept;

// Clean-room documented IMA-ADPCM 4:1 mono block encoder/decoder (4-byte header + nibble stream).
[[nodiscard]] core::Result<std::vector<std::byte>> encode_ima_adpcm_block(
    std::span<const float> mono_pcm_samples) noexcept;

[[nodiscard]] core::Result<std::vector<float>> decode_ima_adpcm_block(
    std::span<const std::byte> block_bytes) noexcept;

// Codec gate: decodes PcmFloat32 / ImaAdpcm and deterministically rejects proprietary Xma2Unsupported
// with ErrorCategory::UnsupportedFeature + CompatibilityDiagnostics record.
[[nodiscard]] core::Result<std::vector<float>> decode_compressed_audio_block(
    AudioCodecFormat codec,
    std::span<const std::byte> block_bytes) noexcept;

// Lock Level 5.60 independent leaf audio mixer (ADR-036, ADR-046):
// Fixed 48 kHz float32, up to 32 voices, bounded pre-allocated rings (zero hot-path allocations),
// ITU-R BS.775 5.1/7.1 downmixing, IMA-ADPCM decoding, 3D spatial panning, deterministic [-1, +1]
// clamping, and optional non-blocking WASAPI shared pull thread.
class AudioService {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<AudioService>> create(
        const AudioServiceConfig& config = {}) noexcept;

    ~AudioService() noexcept;

    AudioService(const AudioService&) = delete;
    AudioService& operator=(const AudioService&) = delete;

    // Appends interleaved stereo float32 samples into voice [0..31]'s bounded ring buffer.
    [[nodiscard]] core::Result<std::uint32_t> submit_voice_f32(
        std::uint32_t voice_id,
        std::span<const float> interleaved_stereo_samples,
        const AudioVoiceParams& params = {}) noexcept;

    // Appends Mono / Stereo / Surround5_1 (6ch) / Surround7_1 (8ch) interleaved float32 samples,
    // applying deterministic ITU-R BS.775 downmix into the voice's bounded stereo ring (zero heap allocs).
    [[nodiscard]] core::Result<std::uint32_t> submit_voice_multichannel_f32(
        std::uint32_t voice_id,
        std::span<const float> interleaved_samples,
        AudioChannelLayout src_layout,
        const AudioVoiceParams& params = {},
        float lfe_mix_gain = 0.5f) noexcept;

    // Spatializes mono PCM through 3D listener/emitter attenuation + multi-speaker panning
    // and ITU-R BS.775 downmix into voice [0..31]'s bounded ring (zero heap allocs).
    [[nodiscard]] core::Result<std::uint32_t> submit_voice_spatial_f32(
        std::uint32_t voice_id,
        std::span<const float> mono_samples,
        const SpatialAudioListener& listener,
        const SpatialAudioEmitter& emitter,
        AudioChannelLayout spatial_layout = AudioChannelLayout::Surround5_1) noexcept;

    // Decodes a documented IMA-ADPCM mono block directly into voice [0..31]'s bounded ring.
    [[nodiscard]] core::Result<std::uint32_t> submit_voice_ima_adpcm(
        std::uint32_t voice_id,
        std::span<const std::byte> adpcm_block,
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
