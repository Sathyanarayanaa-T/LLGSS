#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

#include "net/rtp_timestamp.hpp"

namespace llgss::net {
namespace {

TEST(RtpTimestampTest, VideoAndAudioBasicRates) {
    EXPECT_EQ(VideoPtsUsToRtpTimestamp(0), 0U);
    EXPECT_EQ(VideoPtsUsToRtpTimestamp(1000000ULL), 90000U);
    EXPECT_EQ(VideoPtsUsToRtpTimestamp(500000ULL), 45000U);
    // 1 frame at 60 fps = 16666.67 us -> ~1500 ticks at 90 kHz.
    EXPECT_NEAR(VideoPtsUsToRtpTimestamp(16667ULL), 1500U, 1U);

    EXPECT_EQ(AudioPtsUsToRtpTimestamp(0), 0U);
    EXPECT_EQ(AudioPtsUsToRtpTimestamp(1000000ULL), 48000U);
    EXPECT_EQ(AudioPtsUsToRtpTimestamp(10000ULL), 480U); // 10 ms Opus frame
    EXPECT_EQ(AudioPtsUsToRtpTimestamp(20000ULL), 960U); // 20 ms Opus frame
}

TEST(RtpTimestampTest, WrapAround32BitVideoAndAudio) {
    const uint32_t start_video = std::numeric_limits<uint32_t>::max() - 44999U;
    // +0.5 s = +45000 ticks -> wraps to 0.
    const uint32_t wrapped_zero = VideoPtsUsToRtpTimestamp(500000ULL, start_video);
    EXPECT_EQ(wrapped_zero, 0U);
    // +1.0 s = +90000 ticks -> wraps to 45000.
    const uint32_t wrapped_pos = VideoPtsUsToRtpTimestamp(1000000ULL, start_video);
    EXPECT_EQ(wrapped_pos, 45000U);

    EXPECT_EQ(RtpTimestampDelta(wrapped_pos, start_video), 90000);
    EXPECT_TRUE(IsRtpTimestampNewer(wrapped_pos, start_video));
    EXPECT_FALSE(IsRtpTimestampNewer(start_video, wrapped_pos));

    // Verify large pts_us beyond 2^32 ticks (~13.25h @ 90 kHz) does not overflow.
    constexpr uint64_t kFourteenHoursUs = 14ULL * 3600ULL * 1000000ULL;
    const uint32_t large_v = VideoPtsUsToRtpTimestamp(kFourteenHoursUs);
    const uint64_t expected_v = (14ULL * 3600ULL * 90000ULL) & 0xFFFFFFFFULL;
    EXPECT_EQ(large_v, static_cast<uint32_t>(expected_v));

    constexpr uint64_t kTwentySixHoursUs = 26ULL * 3600ULL * 1000000ULL;
    const uint32_t large_a = AudioPtsUsToRtpTimestamp(kTwentySixHoursUs);
    const uint64_t expected_a = (26ULL * 3600ULL * 48000ULL) & 0xFFFFFFFFULL;
    EXPECT_EQ(large_a, static_cast<uint32_t>(expected_a));
}

TEST(RtpTimestampTest, AudioStartOffsetRollover) {
    const uint32_t start_audio = std::numeric_limits<uint32_t>::max() - 239U;
    const uint32_t after_10ms = AudioPtsUsToRtpTimestamp(10000ULL, start_audio);
    EXPECT_EQ(after_10ms, 240U);
    EXPECT_EQ(RtpTimestampDelta(after_10ms, start_audio), 480);
    EXPECT_TRUE(IsRtpTimestampNewer(after_10ms, start_audio));
}

} // namespace
} // namespace llgss::net
