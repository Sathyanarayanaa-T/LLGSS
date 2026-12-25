#include <array>
#include <concepts>
#include <cstdint>
#include <span>
#include <string_view>

#include <gtest/gtest.h>
#include <rtc/rtc.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <opus/opus.h>
}

namespace {

template <typename T>
concept ByteBuffer = requires(T buf) {
    { std::span<const std::uint8_t>(buf) };
};

TEST(Phase0SmokeTest, Cpp20LanguageFeaturesCompile) {
    std::array<std::uint8_t, 4> bytes{0x00, 0x00, 0x00, 0x01};
    static_assert(ByteBuffer<decltype(bytes)>);
    std::span<const std::uint8_t> view{bytes};
    EXPECT_EQ(view.size(), 4u);
    EXPECT_EQ(view.back(), 0x01u);
}

TEST(Phase0SmokeTest, LibavcodecLinksAndFindsH264) {
    EXPECT_GT(avcodec_version(), 0u);
    EXPECT_NE(av_version_info(), nullptr);

    const AVCodec* h264 = avcodec_find_encoder(AV_CODEC_ID_H264);
    EXPECT_NE(h264, nullptr) << "Expected at least one H.264 encoder in libavcodec";
}

TEST(Phase0SmokeTest, LibopusLinksAndEncodesOneFrame) {
    const char* version = opus_get_version_string();
    ASSERT_NE(version, nullptr);
    EXPECT_FALSE(std::string_view(version).empty());

    constexpr int kSampleRate = 48000;
    constexpr int kChannels = 2;
    constexpr int kFrameSamples = 480; // 10 ms @ 48 kHz

    int error = OPUS_OK;
    OpusEncoder* encoder = opus_encoder_create(
        kSampleRate, kChannels, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error);
    ASSERT_EQ(error, OPUS_OK);
    ASSERT_NE(encoder, nullptr);

    std::array<opus_int16, kFrameSamples * kChannels> pcm{};
    std::array<unsigned char, 1276> packet{};
    const int encoded_bytes = opus_encode(
        encoder, pcm.data(), kFrameSamples, packet.data(),
        static_cast<opus_int32>(packet.size()));
    EXPECT_GT(encoded_bytes, 0);

    opus_encoder_destroy(encoder);
}

TEST(Phase0SmokeTest, LibdatachannelLinksAndCreatesDescriptions) {
    rtc::InitLogger(rtc::LogLevel::Warning);

    rtc::Configuration config;
    config.enableIceTcp = false;
    rtc::PeerConnection pc(config);

    rtc::Description::Video video("video", rtc::Description::Direction::SendOnly);
    video.addH264Codec(96, "profile-level-id=42e02a;packetization-mode=1;level-asymmetry-allowed=1");
    video.setBitrate(15000);
    auto video_track = pc.addTrack(video);
    ASSERT_NE(video_track, nullptr);

    rtc::Description::Audio audio("audio", rtc::Description::Direction::SendOnly);
    audio.addOpusCodec(111);
    auto audio_track = pc.addTrack(audio);
    ASSERT_NE(audio_track, nullptr);

    pc.close();
}

} // namespace
