#include <cmath>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "codec/opus_audio_encoder.hpp"
#include "core/audio_types.hpp"

namespace {

using llgss::codec::OpusAudioEncoder;
using llgss::core::AudioFrame;
using llgss::core::EncodedAudioPacket;

AudioFrame MakeToneFrame(uint32_t sample_rate, uint16_t channels, uint32_t num_samples, uint64_t pts_us) {
    AudioFrame frame{};
    frame.sample_rate = sample_rate;
    frame.channels = channels;
    frame.num_samples = num_samples;
    frame.pts_us = pts_us;
    frame.pcm_s16.resize(static_cast<std::size_t>(num_samples) * channels);

    constexpr double kPi = 3.14159265358979323846;
    for (uint32_t i = 0; i < num_samples; ++i) {
        const double s = 0.5 * std::sin(2.0 * kPi * 440.0 * static_cast<double>(i) /
                                        static_cast<double>(sample_rate));
        const auto pcm = static_cast<int16_t>(s * 32767.0);
        for (uint16_t ch = 0; ch < channels; ++ch) {
            frame.pcm_s16[static_cast<std::size_t>(i) * channels + ch] = pcm;
        }
    }
    return frame;
}

TEST(OpusAudioEncoderTest, RejectsInvalidInitParameters) {
    OpusAudioEncoder enc;
    EXPECT_FALSE(enc.is_initialized());

    EXPECT_FALSE(enc.Initialize(44100, 2, 128));
    EXPECT_FALSE(enc.Initialize(0, 2, 128));
    EXPECT_FALSE(enc.Initialize(48000, 0, 128));
    EXPECT_FALSE(enc.Initialize(48000, 3, 128));
    EXPECT_FALSE(enc.Initialize(48000, 2, 2));
    EXPECT_FALSE(enc.Initialize(48000, 2, 600));
    EXPECT_FALSE(enc.is_initialized());
}

TEST(OpusAudioEncoderTest, RejectsEncodeWhenUninitializedOrInvalidFrame) {
    OpusAudioEncoder enc;
    EncodedAudioPacket pkt{};
    const AudioFrame valid_10ms = MakeToneFrame(48000, 2, 480, 1000);
    EXPECT_FALSE(enc.Encode(valid_10ms, pkt));

    ASSERT_TRUE(enc.Initialize(48000, 2, 128));

    // Wrong sample rate
    AudioFrame bad_rate = valid_10ms;
    bad_rate.sample_rate = 24000;
    EXPECT_FALSE(enc.Encode(bad_rate, pkt));

    // Wrong channels
    AudioFrame bad_ch = valid_10ms;
    bad_ch.channels = 1;
    EXPECT_FALSE(enc.Encode(bad_ch, pkt));

    // Invalid frame duration (300 samples at 48 kHz = 6.25 ms)
    EXPECT_FALSE(OpusAudioEncoder::IsValidFrameSize(48000, 300));
    const AudioFrame bad_size = MakeToneFrame(48000, 2, 300, 2000);
    EXPECT_FALSE(enc.Encode(bad_size, pkt));

    // Truncated PCM buffer
    AudioFrame truncated = valid_10ms;
    truncated.pcm_s16.pop_back();
    EXPECT_FALSE(enc.Encode(truncated, pkt));
}

TEST(OpusAudioEncoderTest, EncodesValid480And960SampleFrames) {
    OpusAudioEncoder enc;
    ASSERT_TRUE(enc.Initialize(48000, 2, 128));
    EXPECT_TRUE(enc.is_initialized());
    EXPECT_EQ(enc.sample_rate(), 48000U);
    EXPECT_EQ(enc.channels(), 2U);
    EXPECT_EQ(enc.bitrate_kbps(), 128U);

    EncodedAudioPacket pkt10{};
    ASSERT_TRUE(enc.Encode(MakeToneFrame(48000, 2, 480, 10'000), pkt10)) << enc.last_error();
    EXPECT_FALSE(pkt10.data.empty());
    EXPECT_EQ(pkt10.pts_us, 10'000U);
    EXPECT_EQ(pkt10.num_samples, 480U);

    EncodedAudioPacket pkt20{};
    ASSERT_TRUE(enc.Encode(MakeToneFrame(48000, 2, 960, 20'000), pkt20)) << enc.last_error();
    EXPECT_FALSE(pkt20.data.empty());
    EXPECT_EQ(pkt20.pts_us, 20'000U);
    EXPECT_EQ(pkt20.num_samples, 960U);
}

TEST(OpusAudioEncoderTest, ValidatesStandardOpusFrameDurations) {
    EXPECT_TRUE(OpusAudioEncoder::IsValidFrameSize(48000, 120));  // 2.5 ms
    EXPECT_TRUE(OpusAudioEncoder::IsValidFrameSize(48000, 240));  // 5 ms
    EXPECT_TRUE(OpusAudioEncoder::IsValidFrameSize(48000, 480));  // 10 ms
    EXPECT_TRUE(OpusAudioEncoder::IsValidFrameSize(48000, 960));  // 20 ms
    EXPECT_TRUE(OpusAudioEncoder::IsValidFrameSize(48000, 1920)); // 40 ms
    EXPECT_TRUE(OpusAudioEncoder::IsValidFrameSize(48000, 2880)); // 60 ms
    EXPECT_FALSE(OpusAudioEncoder::IsValidFrameSize(48000, 0));
    EXPECT_FALSE(OpusAudioEncoder::IsValidFrameSize(48000, 500));
    EXPECT_FALSE(OpusAudioEncoder::IsValidFrameSize(44100, 441));
}

} // namespace
