// SPDX-License-Identifier: GPL-3.0-or-later
#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "pz/core/compatibility_diagnostics.hpp"
#include "pz/core/error.hpp"
#include "pz/services/audio_service.hpp"

namespace pz::m9::tests {
namespace {

TEST(M9SpatialAdpcmAudioTest, ImaAdpcmRoundtripXma2RejectionAndMultichannelSpatialDownmix) {
    auto& diag = core::CompatibilityDiagnostics::instance();
    diag.clear();

    // 1. Clean-room IMA-ADPCM 4:1 encode/decode round-trip
    std::vector<float> src_pcm(257u, 0.0f);
    for (std::size_t i = 0; i < src_pcm.size(); ++i) {
        src_pcm[i] = 0.5f * std::sin(static_cast<float>(i) * 0.08f);
    }
    const auto adpcm = services::encode_ima_adpcm_block(src_pcm);
    ASSERT_TRUE(adpcm.has_value()) << adpcm.error().message;
    EXPECT_LT(adpcm->size(), src_pcm.size() * sizeof(float) / 2u);

    const auto decoded = services::decode_compressed_audio_block(
        services::AudioCodecFormat::ImaAdpcm, *adpcm);
    ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
    EXPECT_EQ(decoded->size(), src_pcm.size());

    // Proprietary XMA2 must fail deterministically with UnsupportedFeature + diagnostic
    const auto xma_res = services::decode_compressed_audio_block(
        services::AudioCodecFormat::Xma2Unsupported, *adpcm);
    ASSERT_FALSE(xma_res.has_value());
    EXPECT_EQ(xma_res.error().category, core::ErrorCategory::UnsupportedFeature);

    // 2. 3D Spatial listener/emitter attenuation & panning
    services::SpatialAudioListener listener{};
    services::SpatialAudioEmitter right_near{};
    right_near.position[0] = 2.0f;
    right_near.min_distance = 1.0f;
    right_near.max_distance = 50.0f;

    services::SpatialAudioEmitter right_far = right_near;
    right_far.position[0] = 20.0f;

    const auto g_near = services::compute_spatial_voice_gains(
        listener, right_near, services::AudioChannelLayout::Surround5_1);
    const auto g_far = services::compute_spatial_voice_gains(
        listener, right_far, services::AudioChannelLayout::Surround5_1);
    EXPECT_GT(g_near.attenuated_gain, g_far.attenuated_gain);
    EXPECT_GT(g_near.speaker_gains[1], g_near.speaker_gains[0]);  // FR > FL

    // 3. AudioService 5.1/7.1 downmix + spatial + IMA-ADPCM mixing
    auto svc = *services::AudioService::create(services::AudioServiceConfig{
        .backend = services::AudioBackendMode::NullDeterministic,
        .quantum_frames = 256u,
    });

    std::vector<float> surround51(256u * 6u, 0.2f);
    ASSERT_TRUE(svc->submit_voice_multichannel_f32(
        0u, surround51, services::AudioChannelLayout::Surround5_1).has_value());
    ASSERT_TRUE(svc->submit_voice_spatial_f32(
        1u, std::span<const float>{src_pcm.data(), 256u}, listener, right_near).has_value());
    ASSERT_TRUE(svc->submit_voice_ima_adpcm(2u, *adpcm).has_value());

    std::array<float, 256u * 2u> mix_out{};
    const auto mixed = svc->mix_next_quantum(mix_out);
    ASSERT_TRUE(mixed.has_value());
    EXPECT_EQ(*mixed, 256u);

    const auto m = svc->metrics();
    EXPECT_GE(m.multichannel_submissions, 1u);
    EXPECT_GE(m.spatial_submissions, 1u);
    EXPECT_GE(m.adpcm_blocks_decoded, 1u);
    EXPECT_EQ(m.buffer_underruns, 0u);

    svc->shutdown();
}

}  // namespace
}  // namespace pz::m9::tests
