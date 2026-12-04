// SPDX-License-Identifier: GPL-3.0-or-later
#include <pz/services/audio_service.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <objbase.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/scope.hpp"

namespace pz::services {

namespace {

using Microsoft::WRL::ComPtr;

constexpr float kInvSqrt2 = 0.7071067811865475244f;

// Standard publicly documented IMA DVI-ADPCM step and index adjustment tables (ADR-046).
constexpr std::array<int, 89> kImaStepTable = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,
    25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,
    88,    97,    107,   118,   130,   143,   157,   173,   190,   209,   230,   253,   279,
    307,   337,   371,   408,   449,   494,   544,   598,   658,   724,   796,   876,   963,
    1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,  2272,  2499,  2749,  3024,  3327,
    3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,  9493,  10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

constexpr std::array<int, 16> kImaIndexTable = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
};

[[nodiscard]] std::int16_t decode_ima_nibble(
    std::uint8_t nibble,
    int& predictor,
    int& step_index) noexcept {
    const int step = kImaStepTable[static_cast<std::size_t>(step_index)];
    int diff = step >> 3;
    if ((nibble & 1u) != 0u) diff += (step >> 2);
    if ((nibble & 2u) != 0u) diff += (step >> 1);
    if ((nibble & 4u) != 0u) diff += step;
    if ((nibble & 8u) != 0u) {
        predictor -= diff;
    } else {
        predictor += diff;
    }
    predictor = (std::max)(-32768, (std::min)(32767, predictor));
    step_index += kImaIndexTable[nibble & 0x0Fu];
    step_index = (std::max)(0, (std::min)(88, step_index));
    return static_cast<std::int16_t>(predictor);
}

[[nodiscard]] std::uint8_t encode_ima_nibble(
    int sample_i16,
    int& predictor,
    int& step_index) noexcept {
    const int step = kImaStepTable[static_cast<std::size_t>(step_index)];
    int diff = sample_i16 - predictor;
    std::uint8_t nibble = 0u;
    if (diff < 0) {
        nibble = 8u;
        diff = -diff;
    }
    int temp_step = step;
    if (diff >= temp_step) {
        nibble |= 4u;
        diff -= temp_step;
    }
    temp_step >>= 1;
    if (diff >= temp_step) {
        nibble |= 2u;
        diff -= temp_step;
    }
    temp_step >>= 1;
    if (diff >= temp_step) {
        nibble |= 1u;
    }
    (void)decode_ima_nibble(nibble, predictor, step_index);
    return nibble;
}

void downmix_frame_to_stereo(
    const float* frame,
    AudioChannelLayout layout,
    float lfe_gain,
    float& out_l,
    float& out_r) noexcept {
    switch (layout) {
        case AudioChannelLayout::Mono:
            out_l = frame[0];
            out_r = frame[0];
            return;
        case AudioChannelLayout::Stereo:
            out_l = frame[0];
            out_r = frame[1];
            return;
        case AudioChannelLayout::Surround5_1: {
            // Order: FL(0), FR(1), FC(2), LFE(3), BL(4), BR(5) — ITU-R BS.775 downmix.
            const float center = frame[2] * kInvSqrt2;
            const float lfe = frame[3] * lfe_gain;
            out_l = frame[0] + center + lfe + frame[4] * kInvSqrt2;
            out_r = frame[1] + center + lfe + frame[5] * kInvSqrt2;
            return;
        }
        case AudioChannelLayout::Surround7_1: {
            // Order: FL(0), FR(1), FC(2), LFE(3), BL(4), BR(5), SL(6), SR(7) — ITU-R BS.775.
            const float center = frame[2] * kInvSqrt2;
            const float lfe = frame[3] * lfe_gain;
            out_l = frame[0] + center + lfe + (frame[4] + frame[6]) * kInvSqrt2;
            out_r = frame[1] + center + lfe + (frame[5] + frame[7]) * kInvSqrt2;
            return;
        }
    }
    out_l = 0.0f;
    out_r = 0.0f;
}

struct VoiceSlot {
    std::vector<float> ring{};  // capacity = voice_ring_frames * kAudioChannels
    std::uint32_t capacity_frames{0};
    std::uint32_t read_frame{0};
    std::uint32_t write_frame{0};
    std::uint32_t available_frames{0};
    bool has_been_fed{false};
    AudioVoiceParams params{};
};

[[nodiscard]] float clamp_sample(float v) noexcept {
    if (!std::isfinite(v)) {
        return 0.0f;
    }
    return (std::max)(-1.0f, (std::min)(1.0f, v));
}

}  // namespace

struct AudioService::Impl {
    AudioServiceConfig config{};
    AudioBackendMode active_backend{AudioBackendMode::NullDeterministic};

    mutable std::mutex mutex{};  // Level 5.60 independent leaf
    float master_gain{1.0f};
    std::array<VoiceSlot, kMaxAudioVoices> voices{};

    std::uint64_t quanta_mixed{0};
    std::uint64_t frames_mixed{0};
    std::uint64_t voice_submissions{0};
    std::uint64_t multichannel_submissions{0};
    std::uint64_t spatial_submissions{0};
    std::uint64_t adpcm_blocks_decoded{0};
    std::uint64_t buffer_underruns{0};
    std::uint64_t buffer_overruns{0};
    float peak_abs_sample{0.0f};

    std::atomic<bool> stop_wasapi{false};
    std::thread wasapi_thread{};

    ~Impl() noexcept {
        stop_wasapi.store(true, std::memory_order_release);
        if (wasapi_thread.joinable()) {
            wasapi_thread.join();
        }
    }

    std::uint32_t mix_frames_unlocked(std::span<float> out_stereo) noexcept {
        const std::uint32_t req_frames = static_cast<std::uint32_t>(out_stereo.size() / kAudioChannels);
        if (req_frames == 0) {
            return 0;
        }
        std::fill_n(out_stereo.data(), static_cast<std::size_t>(req_frames) * kAudioChannels, 0.0f);

        for (auto& v : voices) {
            if (!v.has_been_fed) {
                continue;
            }
            if (v.available_frames == 0) {
                ++buffer_underruns;
                v.has_been_fed = false;  // Only count once per drain episode until re-fed
                continue;
            }
            const std::uint32_t to_mix = (std::min)(req_frames, v.available_frames);
            if (to_mix < req_frames) {
                ++buffer_underruns;
                v.has_been_fed = false;
            }

            const float gain = (std::max)(0.0f, v.params.gain) * master_gain;
            const float pan = (std::max)(-1.0f, (std::min)(1.0f, v.params.pan));
            const float gain_l = gain * (pan <= 0.0f ? 1.0f : (1.0f - pan));
            const float gain_r = gain * (pan >= 0.0f ? 1.0f : (1.0f + pan));

            for (std::uint32_t f = 0; f < to_mix; ++f) {
                const std::size_t src_idx = static_cast<std::size_t>(v.read_frame) * kAudioChannels;
                const std::size_t dst_idx = static_cast<std::size_t>(f) * kAudioChannels;
                out_stereo[dst_idx + 0u] += v.ring[src_idx + 0u] * gain_l;
                out_stereo[dst_idx + 1u] += v.ring[src_idx + 1u] * gain_r;
                v.read_frame = (v.read_frame + 1u) % v.capacity_frames;
            }
            v.available_frames -= to_mix;
        }

        float local_peak = 0.0f;
        const std::size_t total_samples = static_cast<std::size_t>(req_frames) * kAudioChannels;
        for (std::size_t i = 0; i < total_samples; ++i) {
            const float clamped = clamp_sample(out_stereo[i]);
            out_stereo[i] = clamped;
            const float abs_v = std::fabs(clamped);
            if (abs_v > local_peak) {
                local_peak = abs_v;
            }
        }
        if (local_peak > peak_abs_sample) {
            peak_abs_sample = local_peak;
        }
        ++quanta_mixed;
        frames_mixed += req_frames;
        return req_frames;
    }
};

void AudioService::ImplDeleter::operator()(Impl* p) const noexcept {
    delete p;
}

AudioService::AudioService(std::unique_ptr<Impl, ImplDeleter> impl) noexcept
    : impl_(std::move(impl)) {}

AudioService::~AudioService() noexcept {
    shutdown();
}

core::Result<std::unique_ptr<AudioService>> AudioService::create(
    const AudioServiceConfig& config) noexcept {
    if (config.quantum_frames == 0 || config.quantum_frames > 4800 ||
        config.voice_ring_frames < config.quantum_frames) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "AudioServiceConfig invalid quantum_frames or voice_ring_frames"));
    }

    try {
        std::unique_ptr<Impl, ImplDeleter> impl(new Impl());
        impl->config = config;
        impl->master_gain = (std::max)(0.0f, config.master_gain);
        impl->active_backend = AudioBackendMode::NullDeterministic;

        for (auto& v : impl->voices) {
            v.capacity_frames = config.voice_ring_frames;
            v.ring.assign(static_cast<std::size_t>(config.voice_ring_frames) * kAudioChannels, 0.0f);
        }

        if (config.backend == AudioBackendMode::WasapiSharedOptional) {
            // Probe default WASAPI endpoint safely; fall back cleanly to NullDeterministic
            // if running headless or without an active host render endpoint.
            std::atomic<bool> probe_done{false};
            std::atomic<bool> wasapi_ok{false};
            Impl* raw_impl = impl.get();

            impl->wasapi_thread = std::thread([raw_impl, &probe_done, &wasapi_ok]() noexcept {
                const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                const bool should_uninit = SUCCEEDED(co_hr);
                auto uninit = core::make_scope_exit([should_uninit]() noexcept {
                    if (should_uninit) {
                        CoUninitialize();
                    }
                });

                ComPtr<IMMDeviceEnumerator> enumerator;
                ComPtr<IMMDevice> endpoint;
                ComPtr<IAudioClient> client;
                ComPtr<IAudioRenderClient> render_client;
                WAVEFORMATEX* mix_fmt = nullptr;
                HANDLE event_handle = nullptr;

                auto cleanup_fmt = core::make_scope_exit([&]() noexcept {
                    if (mix_fmt != nullptr) {
                        CoTaskMemFree(mix_fmt);
                        mix_fmt = nullptr;
                    }
                    if (event_handle != nullptr) {
                        CloseHandle(event_handle);
                        event_handle = nullptr;
                    }
                });

                auto is_ieee_float32_format = [](const WAVEFORMATEX* fmt) noexcept -> bool {
                    if (fmt == nullptr || fmt->wBitsPerSample != 32) {
                        return false;
                    }
                    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
                        return true;
                    }
                    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                        fmt->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
                        static constexpr GUID kSubformatIeeeFloat = {
                            0x00000003u, 0x0000u, 0x0010u,
                            {0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u}};
                        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
                        return IsEqualGUID(ext->SubFormat, kSubformatIeeeFloat) != 0;
                    }
                    return false;
                };

                bool ready = false;
                UINT32 buf_frames = 0;
                if ((SUCCEEDED(co_hr) || co_hr == RPC_E_CHANGED_MODE) &&
                    SUCCEEDED(CoCreateInstance(
                        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) &&
                    SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &endpoint)) &&
                    SUCCEEDED(endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                                 reinterpret_cast<void**>(client.GetAddressOf()))) &&
                    SUCCEEDED(client->GetMixFormat(&mix_fmt)) &&
                    mix_fmt != nullptr &&
                    mix_fmt->nSamplesPerSec == kAudioSampleRateHz &&
                    mix_fmt->nChannels >= kAudioChannels &&
                    is_ieee_float32_format(mix_fmt)) {
                    event_handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    const REFERENCE_TIME hns_duration = 200'000;  // 20 ms
                    if (event_handle != nullptr &&
                        SUCCEEDED(client->Initialize(
                            AUDCLNT_SHAREMODE_SHARED,
                            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                            hns_duration,
                            0,
                            mix_fmt,
                            nullptr)) &&
                        SUCCEEDED(client->SetEventHandle(event_handle)) &&
                        SUCCEEDED(client->GetBufferSize(&buf_frames)) &&
                        SUCCEEDED(client->GetService(IID_PPV_ARGS(&render_client))) &&
                        SUCCEEDED(client->Start())) {
                        ready = true;
                    }
                }

                wasapi_ok.store(ready, std::memory_order_release);
                probe_done.store(true, std::memory_order_release);
                if (!ready) {
                    return;
                }

                std::vector<float> scratch;
                try {
                    scratch.resize(static_cast<std::size_t>(buf_frames) * kAudioChannels, 0.0f);
                } catch (...) {
                    (void)client->Stop();
                    return;
                }

                while (!raw_impl->stop_wasapi.load(std::memory_order_acquire)) {
                    const DWORD w = WaitForSingleObject(event_handle, 15);
                    if (raw_impl->stop_wasapi.load(std::memory_order_acquire)) {
                        break;
                    }
                    if (w != WAIT_OBJECT_0 && w != WAIT_TIMEOUT) {
                        break;
                    }
                    UINT32 padding = 0;
                    if (FAILED(client->GetCurrentPadding(&padding)) || padding >= buf_frames) {
                        continue;
                    }
                    const UINT32 avail = buf_frames - padding;
                    const UINT32 chunk = (std::min)(avail, raw_impl->config.quantum_frames);
                    if (chunk == 0) {
                        continue;
                    }

                    BYTE* dst_bytes = nullptr;
                    if (FAILED(render_client->GetBuffer(chunk, &dst_bytes)) || dst_bytes == nullptr) {
                        continue;
                    }

                    {
                        std::lock_guard lock(raw_impl->mutex);
                        (void)raw_impl->mix_frames_unlocked(
                            std::span<float>{scratch.data(), static_cast<std::size_t>(chunk) * kAudioChannels});
                    }

                    auto* dst_f32 = reinterpret_cast<float*>(dst_bytes);
                    const UINT32 out_ch = mix_fmt->nChannels;
                    if (out_ch == kAudioChannels) {
                        std::memcpy(dst_f32, scratch.data(), static_cast<std::size_t>(chunk) * kAudioChannels * sizeof(float));
                    } else {
                        std::memset(dst_f32, 0, static_cast<std::size_t>(chunk) * out_ch * sizeof(float));
                        for (UINT32 f = 0; f < chunk; ++f) {
                            dst_f32[f * out_ch + 0u] = scratch[f * 2u + 0u];
                            dst_f32[f * out_ch + 1u] = scratch[f * 2u + 1u];
                        }
                    }
                    (void)render_client->ReleaseBuffer(chunk, 0);
                }
                (void)client->Stop();
            });

            while (!probe_done.load(std::memory_order_acquire)) {
                Sleep(1);
            }
            if (wasapi_ok.load(std::memory_order_acquire)) {
                impl->active_backend = AudioBackendMode::WasapiSharedOptional;
            } else {
                if (impl->wasapi_thread.joinable()) {
                    impl->wasapi_thread.join();
                }
                impl->active_backend = AudioBackendMode::NullDeterministic;
            }
        }

        return std::unique_ptr<AudioService>(new AudioService(std::move(impl)));
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory,
            "out of memory creating AudioService"));
    }
}

core::Result<std::uint32_t> AudioService::submit_voice_f32(
    std::uint32_t voice_id,
    std::span<const float> interleaved_stereo_samples,
    const AudioVoiceParams& params) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AudioService is not initialized"));
    }
    if (voice_id >= kMaxAudioVoices) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "audio voice_id out of bounds [0..31]"));
    }
    if ((interleaved_stereo_samples.size() % kAudioChannels) != 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "interleaved stereo sample span must have an even number of floats"));
    }

    const std::uint32_t req_frames =
        static_cast<std::uint32_t>(interleaved_stereo_samples.size() / kAudioChannels);

    std::lock_guard lock(impl_->mutex);
    auto& v = impl_->voices[voice_id];
    v.params = params;
    ++impl_->voice_submissions;
    if (req_frames == 0) {
        return 0u;
    }

    const std::uint32_t free_frames = v.capacity_frames - v.available_frames;
    const std::uint32_t accept = (std::min)(req_frames, free_frames);
    if (accept < req_frames) {
        ++impl_->buffer_overruns;
    }
    for (std::uint32_t f = 0; f < accept; ++f) {
        const std::size_t dst_idx = static_cast<std::size_t>(v.write_frame) * kAudioChannels;
        const std::size_t src_idx = static_cast<std::size_t>(f) * kAudioChannels;
        v.ring[dst_idx + 0u] = interleaved_stereo_samples[src_idx + 0u];
        v.ring[dst_idx + 1u] = interleaved_stereo_samples[src_idx + 1u];
        v.write_frame = (v.write_frame + 1u) % v.capacity_frames;
    }
    v.available_frames += accept;
    if (v.available_frames > 0) {
        v.has_been_fed = true;
    }
    return accept;
}

SpatialGainResult compute_spatial_voice_gains(
    const SpatialAudioListener& listener,
    const SpatialAudioEmitter& emitter,
    AudioChannelLayout layout) noexcept {
    SpatialGainResult out{};
    const float dx = emitter.position[0] - listener.position[0];
    const float dy = emitter.position[1] - listener.position[1];
    const float dz = emitter.position[2] - listener.position[2];
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    out.distance = dist;

    const float min_d = (std::max)(0.01f, emitter.min_distance);
    const float max_d = (std::max)(min_d, emitter.max_distance);
    const float rolloff = (std::max)(0.0f, emitter.rolloff_factor);
    const float clamped_d = (std::min)(max_d, (std::max)(min_d, dist));
    const float atten =
        (dist >= max_d && max_d > min_d)
            ? 0.0f
            : (min_d / (min_d + rolloff * (clamped_d - min_d)));
    const float gain = (std::max)(0.0f, emitter.gain) * atten;
    out.attenuated_gain = gain;

    // Build orthonormal listener basis (right = cross(up, forward) in left-handed D3D coords).
    auto normalize3 = [](float& x, float& y, float& z, float fx, float fy, float fz) noexcept {
        const float len = std::sqrt(x * x + y * y + z * z);
        if (len > 1e-6f) {
            x /= len;
            y /= len;
            z /= len;
        } else {
            x = fx;
            y = fy;
            z = fz;
        }
    };
    float fwd_x = listener.forward[0];
    float fwd_y = listener.forward[1];
    float fwd_z = listener.forward[2];
    normalize3(fwd_x, fwd_y, fwd_z, 0.0f, 0.0f, 1.0f);

    float up_x = listener.up[0];
    float up_y = listener.up[1];
    float up_z = listener.up[2];
    normalize3(up_x, up_y, up_z, 0.0f, 1.0f, 0.0f);

    float right_x = up_y * fwd_z - up_z * fwd_y;
    float right_y = up_z * fwd_x - up_x * fwd_z;
    float right_z = up_x * fwd_y - up_y * fwd_x;
    normalize3(right_x, right_y, right_z, 1.0f, 0.0f, 0.0f);

    float dir_right = 0.0f;
    float dir_fwd = 1.0f;
    if (dist > 1e-5f) {
        const float nx = dx / dist;
        const float ny = dy / dist;
        const float nz = dz / dist;
        dir_right = (std::max)(-1.0f, (std::min)(1.0f, nx * right_x + ny * right_y + nz * right_z));
        dir_fwd = (std::max)(-1.0f, (std::min)(1.0f, nx * fwd_x + ny * fwd_y + nz * fwd_z));
    }
    out.stereo_pan = dir_right;

    const float left_w = 0.5f * (1.0f - dir_right);
    const float right_w = 0.5f * (1.0f + dir_right);
    const float front_w = 0.5f * (1.0f + dir_fwd);
    const float back_w = 0.5f * (1.0f - dir_fwd);

    if (layout == AudioChannelLayout::Mono) {
        out.speaker_gains[0] = gain;
    } else if (layout == AudioChannelLayout::Stereo) {
        out.speaker_gains[0] = gain * std::sqrt((std::max)(0.0f, left_w));
        out.speaker_gains[1] = gain * std::sqrt((std::max)(0.0f, right_w));
    } else if (layout == AudioChannelLayout::Surround5_1) {
        const float center_w = front_w * (1.0f - std::fabs(dir_right));
        out.speaker_gains[0] = gain * front_w * left_w;   // FL
        out.speaker_gains[1] = gain * front_w * right_w;  // FR
        out.speaker_gains[2] = gain * center_w * 0.5f;    // FC
        out.speaker_gains[3] = gain * 0.15f;              // LFE
        out.speaker_gains[4] = gain * back_w * left_w;    // BL
        out.speaker_gains[5] = gain * back_w * right_w;   // BR
    } else {
        // Surround7_1: FL, FR, FC, LFE, BL, BR, SL, SR
        const float side_w = 1.0f - std::fabs(dir_fwd);
        const float center_w = front_w * (1.0f - std::fabs(dir_right));
        out.speaker_gains[0] = gain * front_w * left_w;
        out.speaker_gains[1] = gain * front_w * right_w;
        out.speaker_gains[2] = gain * center_w * 0.5f;
        out.speaker_gains[3] = gain * 0.15f;
        out.speaker_gains[4] = gain * back_w * left_w * 0.7f;
        out.speaker_gains[5] = gain * back_w * right_w * 0.7f;
        out.speaker_gains[6] = gain * side_w * left_w * 0.7f;
        out.speaker_gains[7] = gain * side_w * right_w * 0.7f;
    }
    return out;
}

core::Result<std::vector<std::byte>> encode_ima_adpcm_block(
    std::span<const float> mono_pcm_samples) noexcept {
    if (mono_pcm_samples.empty()) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "IMA-ADPCM encoder requires >= 1 sample"));
    }
    auto to_i16 = [](float s) noexcept -> int {
        const float c = clamp_sample(s);
        return static_cast<int>(std::lround(c * 32767.0f));
    };

    const std::size_t n = mono_pcm_samples.size();
    const std::size_t remaining = n - 1u;
    const std::size_t nibble_bytes = (remaining + 1u) / 2u;

    std::vector<std::byte> out{};
    try {
        out.resize(4u + nibble_bytes, std::byte{0});
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM allocating IMA-ADPCM block"));
    }

    int predictor = to_i16(mono_pcm_samples[0]);
    int step_index = 0;
    const std::int16_t init_pred = static_cast<std::int16_t>(predictor);
    std::memcpy(out.data(), &init_pred, sizeof(init_pred));
    out[2] = static_cast<std::byte>(step_index);
    out[3] = std::byte{0};

    for (std::size_t i = 0; i < remaining; ++i) {
        const int s = to_i16(mono_pcm_samples[i + 1u]);
        const std::uint8_t nib = encode_ima_nibble(s, predictor, step_index);
        const std::size_t byte_idx = 4u + (i / 2u);
        if ((i & 1u) == 0u) {
            out[byte_idx] = static_cast<std::byte>(nib & 0x0Fu);
        } else {
            out[byte_idx] = static_cast<std::byte>(
                static_cast<std::uint8_t>(out[byte_idx]) | static_cast<std::uint8_t>((nib & 0x0Fu) << 4u));
        }
    }
    return out;
}

core::Result<std::vector<float>> decode_ima_adpcm_block(
    std::span<const std::byte> block_bytes) noexcept {
    if (block_bytes.size() < 4u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "IMA-ADPCM block smaller than 4-byte header"));
    }
    std::int16_t init_pred = 0;
    std::memcpy(&init_pred, block_bytes.data(), sizeof(init_pred));
    const auto init_step = static_cast<std::uint8_t>(block_bytes[2]);
    if (init_step > 88u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "IMA-ADPCM header step_index > 88"));
    }

    const std::size_t nibble_bytes = block_bytes.size() - 4u;
    const std::size_t sample_count = 1u + nibble_bytes * 2u;
    std::vector<float> out{};
    try {
        out.resize(sample_count);
    } catch (...) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfMemory, "OOM allocating decoded IMA-ADPCM samples"));
    }

    int predictor = static_cast<int>(init_pred);
    int step_index = static_cast<int>(init_step);
    out[0] = static_cast<float>(predictor) / 32768.0f;

    std::size_t cursor = 1u;
    for (std::size_t i = 0; i < nibble_bytes; ++i) {
        const auto byte_val = static_cast<std::uint8_t>(block_bytes[4u + i]);
        const std::int16_t s0 = decode_ima_nibble(byte_val & 0x0Fu, predictor, step_index);
        const std::int16_t s1 = decode_ima_nibble((byte_val >> 4u) & 0x0Fu, predictor, step_index);
        out[cursor++] = static_cast<float>(s0) / 32768.0f;
        out[cursor++] = static_cast<float>(s1) / 32768.0f;
    }
    return out;
}

core::Result<std::vector<float>> decode_compressed_audio_block(
    AudioCodecFormat codec,
    std::span<const std::byte> block_bytes) noexcept {
    if (codec == AudioCodecFormat::Xma2Unsupported) {
        core::CompatibilityDiagnostics::instance().record(
            core::DiagnosticCategory::UnsupportedResourceFormatOrLayout,
            core::ErrorCategory::UnsupportedFeature,
            "pz_services::AudioService",
            "proprietary hardware XMA2 audio codec is unsupported (ADR-046)",
            static_cast<std::uint64_t>(codec));
        return std::unexpected(core::Error::make(
            core::ErrorCategory::UnsupportedFeature,
            "XMA2 proprietary audio codec is unsupported; use PCM float32 or IMA-ADPCM (ADR-046)"));
    }
    if (codec == AudioCodecFormat::ImaAdpcm) {
        return decode_ima_adpcm_block(block_bytes);
    }
    if (codec == AudioCodecFormat::PcmFloat32) {
        if ((block_bytes.size() % sizeof(float)) != 0u) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::InvalidArgument,
                "PcmFloat32 audio block byte size must be a multiple of 4"));
        }
        std::vector<float> out{};
        try {
            out.resize(block_bytes.size() / sizeof(float));
            if (!out.empty()) {
                std::memcpy(out.data(), block_bytes.data(), block_bytes.size());
            }
        } catch (...) {
            return std::unexpected(core::Error::make(
                core::ErrorCategory::OutOfMemory, "OOM copying PcmFloat32 audio block"));
        }
        return out;
    }
    return std::unexpected(core::Error::make(
        core::ErrorCategory::UnsupportedFeature, "unknown AudioCodecFormat"));
}

core::Result<std::uint32_t> AudioService::submit_voice_multichannel_f32(
    std::uint32_t voice_id,
    std::span<const float> interleaved_samples,
    AudioChannelLayout src_layout,
    const AudioVoiceParams& params,
    float lfe_mix_gain) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "AudioService is not initialized"));
    }
    if (voice_id >= kMaxAudioVoices) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "audio voice_id out of bounds [0..31]"));
    }
    const std::uint32_t ch = static_cast<std::uint32_t>(src_layout);
    if (ch == 0u || (interleaved_samples.size() % ch) != 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "multichannel audio sample count must be a multiple of channel layout count"));
    }

    const std::uint32_t req_frames = static_cast<std::uint32_t>(interleaved_samples.size() / ch);
    const float clamped_lfe = (std::max)(0.0f, (std::min)(1.0f, lfe_mix_gain));

    std::lock_guard lock(impl_->mutex);
    auto& v = impl_->voices[voice_id];
    v.params = params;
    ++impl_->voice_submissions;
    ++impl_->multichannel_submissions;
    if (req_frames == 0u) {
        return 0u;
    }

    const std::uint32_t free_frames = v.capacity_frames - v.available_frames;
    const std::uint32_t accept = (std::min)(req_frames, free_frames);
    if (accept < req_frames) {
        ++impl_->buffer_overruns;
    }
    for (std::uint32_t f = 0; f < accept; ++f) {
        float l = 0.0f;
        float r = 0.0f;
        downmix_frame_to_stereo(
            interleaved_samples.data() + static_cast<std::size_t>(f) * ch,
            src_layout,
            clamped_lfe,
            l,
            r);
        const std::size_t dst_idx = static_cast<std::size_t>(v.write_frame) * kAudioChannels;
        v.ring[dst_idx + 0u] = l;
        v.ring[dst_idx + 1u] = r;
        v.write_frame = (v.write_frame + 1u) % v.capacity_frames;
    }
    v.available_frames += accept;
    if (v.available_frames > 0u) {
        v.has_been_fed = true;
    }
    return accept;
}

core::Result<std::uint32_t> AudioService::submit_voice_spatial_f32(
    std::uint32_t voice_id,
    std::span<const float> mono_samples,
    const SpatialAudioListener& listener,
    const SpatialAudioEmitter& emitter,
    AudioChannelLayout spatial_layout) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "AudioService is not initialized"));
    }
    if (voice_id >= kMaxAudioVoices) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "audio voice_id out of bounds [0..31]"));
    }

    const SpatialGainResult sg = compute_spatial_voice_gains(listener, emitter, spatial_layout);
    float gain_l = 0.0f;
    float gain_r = 0.0f;
    downmix_frame_to_stereo(sg.speaker_gains.data(), spatial_layout, 0.5f, gain_l, gain_r);

    const std::uint32_t req_frames = static_cast<std::uint32_t>(mono_samples.size());
    std::lock_guard lock(impl_->mutex);
    auto& v = impl_->voices[voice_id];
    v.params = AudioVoiceParams{.gain = 1.0f, .pan = 0.0f};
    ++impl_->voice_submissions;
    ++impl_->spatial_submissions;
    if (req_frames == 0u) {
        return 0u;
    }

    const std::uint32_t free_frames = v.capacity_frames - v.available_frames;
    const std::uint32_t accept = (std::min)(req_frames, free_frames);
    if (accept < req_frames) {
        ++impl_->buffer_overruns;
    }
    for (std::uint32_t f = 0; f < accept; ++f) {
        const float s = mono_samples[f];
        const std::size_t dst_idx = static_cast<std::size_t>(v.write_frame) * kAudioChannels;
        v.ring[dst_idx + 0u] = s * gain_l;
        v.ring[dst_idx + 1u] = s * gain_r;
        v.write_frame = (v.write_frame + 1u) % v.capacity_frames;
    }
    v.available_frames += accept;
    if (v.available_frames > 0u) {
        v.has_been_fed = true;
    }
    return accept;
}

core::Result<std::uint32_t> AudioService::submit_voice_ima_adpcm(
    std::uint32_t voice_id,
    std::span<const std::byte> adpcm_block,
    const AudioVoiceParams& params) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState, "AudioService is not initialized"));
    }
    if (voice_id >= kMaxAudioVoices) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds, "audio voice_id out of bounds [0..31]"));
    }
    if (adpcm_block.size() < 4u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "IMA-ADPCM block smaller than 4-byte header"));
    }
    std::int16_t init_pred = 0;
    std::memcpy(&init_pred, adpcm_block.data(), sizeof(init_pred));
    const auto init_step = static_cast<std::uint8_t>(adpcm_block[2]);
    if (init_step > 88u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument, "IMA-ADPCM header step_index > 88"));
    }

    const std::size_t nibble_bytes = adpcm_block.size() - 4u;
    const std::uint32_t req_frames = static_cast<std::uint32_t>(1u + nibble_bytes * 2u);

    std::lock_guard lock(impl_->mutex);
    auto& v = impl_->voices[voice_id];
    v.params = params;
    ++impl_->voice_submissions;
    ++impl_->adpcm_blocks_decoded;

    const std::uint32_t free_frames = v.capacity_frames - v.available_frames;
    const std::uint32_t accept = (std::min)(req_frames, free_frames);
    if (accept < req_frames) {
        ++impl_->buffer_overruns;
    }
    if (accept == 0u) {
        return 0u;
    }

    int predictor = static_cast<int>(init_pred);
    int step_index = static_cast<int>(init_step);
    auto push_mono = [&](float sample) noexcept {
        const std::size_t dst_idx = static_cast<std::size_t>(v.write_frame) * kAudioChannels;
        v.ring[dst_idx + 0u] = sample;
        v.ring[dst_idx + 1u] = sample;
        v.write_frame = (v.write_frame + 1u) % v.capacity_frames;
    };

    std::uint32_t written = 0u;
    push_mono(static_cast<float>(predictor) / 32768.0f);
    ++written;

    for (std::size_t i = 0; i < nibble_bytes && written < accept; ++i) {
        const auto byte_val = static_cast<std::uint8_t>(adpcm_block[4u + i]);
        const std::int16_t s0 = decode_ima_nibble(byte_val & 0x0Fu, predictor, step_index);
        push_mono(static_cast<float>(s0) / 32768.0f);
        ++written;
        if (written < accept) {
            const std::int16_t s1 = decode_ima_nibble((byte_val >> 4u) & 0x0Fu, predictor, step_index);
            push_mono(static_cast<float>(s1) / 32768.0f);
            ++written;
        }
    }
    v.available_frames += written;
    if (v.available_frames > 0u) {
        v.has_been_fed = true;
    }
    return written;
}

core::Status AudioService::set_voice_params(
    std::uint32_t voice_id,
    const AudioVoiceParams& params) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AudioService is not initialized"));
    }
    if (voice_id >= kMaxAudioVoices) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "audio voice_id out of bounds [0..31]"));
    }
    std::lock_guard lock(impl_->mutex);
    impl_->voices[voice_id].params = params;
    return {};
}

core::Status AudioService::clear_voice(std::uint32_t voice_id) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AudioService is not initialized"));
    }
    if (voice_id >= kMaxAudioVoices) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::OutOfBounds,
            "audio voice_id out of bounds [0..31]"));
    }
    std::lock_guard lock(impl_->mutex);
    auto& v = impl_->voices[voice_id];
    v.read_frame = 0;
    v.write_frame = 0;
    v.available_frames = 0;
    v.has_been_fed = false;
    return {};
}

void AudioService::set_master_gain(float gain) noexcept {
    if (!impl_) {
        return;
    }
    std::lock_guard lock(impl_->mutex);
    impl_->master_gain = (std::max)(0.0f, gain);
}

core::Result<std::uint32_t> AudioService::mix_next_quantum(
    std::span<float> out_interleaved_stereo) noexcept {
    if (!impl_) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidState,
            "AudioService is not initialized"));
    }
    if ((out_interleaved_stereo.size() % kAudioChannels) != 0u) {
        return std::unexpected(core::Error::make(
            core::ErrorCategory::InvalidArgument,
            "mix_next_quantum output span must have an even number of floats"));
    }
    std::lock_guard lock(impl_->mutex);
    return impl_->mix_frames_unlocked(out_interleaved_stereo);
}

std::uint32_t AudioService::quantum_frames() const noexcept {
    return impl_ ? impl_->config.quantum_frames : 0u;
}

AudioServiceMetrics AudioService::metrics() const noexcept {
    AudioServiceMetrics m{};
    if (!impl_) {
        return m;
    }
    std::lock_guard lock(impl_->mutex);
    m.quanta_mixed = impl_->quanta_mixed;
    m.frames_mixed = impl_->frames_mixed;
    m.voice_submissions = impl_->voice_submissions;
    m.multichannel_submissions = impl_->multichannel_submissions;
    m.spatial_submissions = impl_->spatial_submissions;
    m.adpcm_blocks_decoded = impl_->adpcm_blocks_decoded;
    m.buffer_underruns = impl_->buffer_underruns;
    m.buffer_overruns = impl_->buffer_overruns;
    m.peak_abs_sample = impl_->peak_abs_sample;
    m.active_backend = impl_->active_backend;
    for (const auto& v : impl_->voices) {
        if (v.available_frames > 0) {
            ++m.active_voices;
        }
    }
    return m;
}

void AudioService::shutdown() noexcept {
    if (!impl_) {
        return;
    }
    impl_->stop_wasapi.store(true, std::memory_order_release);
    if (impl_->wasapi_thread.joinable()) {
        impl_->wasapi_thread.join();
    }
}

}  // namespace pz::services
