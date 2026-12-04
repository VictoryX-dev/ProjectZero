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

#include "pz/core/scope.hpp"

namespace pz::services {

namespace {

using Microsoft::WRL::ComPtr;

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
