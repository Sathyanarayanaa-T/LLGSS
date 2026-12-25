#include <cmath>
#include <cstdint>
#include <numbers>
#include <span>
#include <vector>

#include <gtest/gtest.h>

#include "fakes/synthetic_audio_capture.hpp"
#include "fakes/synthetic_video_capture.hpp"

namespace {

TEST(SyntheticVideoCaptureTest, Emits1080pNv12WithBarcodeRoundTripAndRaiiRelease) {
    llgss::fakes::SyntheticVideoCapture cap(false);
    ASSERT_TRUE(cap.Initialize({"synthetic", 1920, 1080, 60}));

    constexpr std::size_t kExpectedSize = 1920u * 1080u * 3u / 2u;
    uint64_t prev_pts = 0;

    for (uint32_t expected_id = 0; expected_id < 5; ++expected_id) {
        llgss::core::GpuFrame frame;
        ASSERT_TRUE(cap.AcquireFrame(frame, 100));
        EXPECT_EQ(frame.width, 1920u);
        EXPECT_EQ(frame.height, 1080u);
        EXPECT_EQ(frame.stride, 1920u);
        EXPECT_EQ(frame.data_size, kExpectedSize);
        EXPECT_EQ(frame.format, llgss::core::PixelFormat::kNv12);
        EXPECT_FALSE(frame.is_zero_copy);
        ASSERT_NE(frame.native_handle, nullptr);

        if (expected_id > 0) {
            EXPECT_GT(frame.pts_us, prev_pts);
        }
        prev_pts = frame.pts_us;

        const auto* base = static_cast<const uint8_t*>(frame.native_handle);
        std::span<const uint8_t> y_plane(base, 1920u * 1080u);
        const auto decoded = llgss::fakes::SyntheticVideoCapture::DecodeBarcode(
            y_plane, frame.width, frame.height, frame.stride);
        ASSERT_TRUE(decoded.valid);
        EXPECT_EQ(decoded.magic, llgss::fakes::SyntheticVideoCapture::kBarcodeMagic);
        EXPECT_EQ(decoded.frame_id, expected_id);
        EXPECT_EQ(decoded.pts_us, frame.pts_us);

        // Verify SMPTE color bar luma ordering on a row below the barcode box.
        const uint8_t* bar_row = base + static_cast<std::size_t>(500) * 1920u;
        EXPECT_GT(bar_row[100], bar_row[1800]); // White bar brighter than black bar.
    }

    EXPECT_EQ(cap.acquired_count(), 5u);
    EXPECT_EQ(cap.released_count(), 5u);
    EXPECT_EQ(cap.active_count(), 0u);
}

TEST(SyntheticVideoCaptureTest, Enforces60FpsCadenceAndSurvivesCaptureDestruction) {
    llgss::core::GpuFrame escaped_frame;
    {
        llgss::fakes::SyntheticVideoCapture cap(true);
        ASSERT_TRUE(cap.Initialize({"synthetic", 640, 360, 60}));

        std::vector<uint64_t> timestamps;
        timestamps.reserve(6);
        for (int i = 0; i < 6; ++i) {
            llgss::core::GpuFrame frame;
            ASSERT_TRUE(cap.AcquireFrame(frame, 100));
            timestamps.push_back(frame.pts_us);
            if (i == 5) {
                escaped_frame = std::move(frame);
            }
        }

        // Average spacing across 5 intervals at 60 FPS should be ~16.67 ms.
        const double avg_interval_us =
            static_cast<double>(timestamps.back() - timestamps.front()) / 5.0;
        EXPECT_GE(avg_interval_us, 12000.0);
        EXPECT_LE(avg_interval_us, 30000.0);
        EXPECT_EQ(cap.active_count(), 1u);
    }

    // Destroying escaped_frame after capture is gone must be safe (no UAF/leak).
    EXPECT_TRUE(static_cast<bool>(escaped_frame));
    escaped_frame.Reset();
    EXPECT_FALSE(static_cast<bool>(escaped_frame));
}

TEST(SyntheticVideoCaptureTest, RejectsInvalidTargetDimensions) {
    llgss::fakes::SyntheticVideoCapture cap(false);
    EXPECT_FALSE(cap.Initialize({"too-small", 128, 64, 60}));
    EXPECT_FALSE(cap.Initialize({"odd-width", 321, 240, 60}));
    EXPECT_FALSE(cap.Initialize({"zero-fps", 320, 240, 0}));
}

TEST(SyntheticAudioCaptureTest, Emits48kHzStereoPhaseContinuous440HzSine) {
    llgss::fakes::SyntheticAudioCapture cap(false, 440.0, 0.5);
    llgss::core::AudioFormat fmt{48000, 2, 480}; // 10 ms @ 48 kHz
    ASSERT_TRUE(cap.Initialize(fmt));

    constexpr int kBlocks = 20; // 200 ms = 9,600 samples/channel (88 full cycles at 440 Hz)
    std::vector<double> left_channel;
    left_channel.reserve(kBlocks * fmt.frame_samples);

    uint64_t prev_pts = 0;
    for (int b = 0; b < kBlocks; ++b) {
        llgss::core::AudioFrame frame;
        ASSERT_TRUE(cap.AcquireFrame(frame, 100));
        EXPECT_EQ(frame.sample_rate, 48000u);
        EXPECT_EQ(frame.channels, 2u);
        EXPECT_EQ(frame.num_samples, 480u);
        ASSERT_EQ(frame.pcm_s16.size(), 960u);

        if (b > 0) {
            EXPECT_EQ(frame.pts_us - prev_pts, 10000u);
        }
        prev_pts = frame.pts_us;

        for (uint32_t i = 0; i < frame.num_samples; ++i) {
            // Stereo L and R match identically.
            EXPECT_EQ(frame.pcm_s16[i * 2], frame.pcm_s16[i * 2 + 1]);
            left_channel.push_back(static_cast<double>(frame.pcm_s16[i * 2]));
        }
    }

    EXPECT_EQ(cap.acquired_count(), static_cast<uint64_t>(kBlocks));

    // Check phase continuity across every block boundary: max adjacent sample delta
    // for 440 Hz @ 48 kHz with amplitude 0.5*32767 is ~2*pi*440/48000*16383 ~= 944.
    for (std::size_t i = 1; i < left_channel.size(); ++i) {
        const double delta = std::abs(left_channel[i] - left_channel[i - 1]);
        EXPECT_LE(delta, 1050.0) << "Phase discontinuity detected at sample " << i;
    }

    // Estimate dominant frequency via rising zero crossings.
    std::size_t rising_crossings = 0;
    for (std::size_t i = 1; i < left_channel.size(); ++i) {
        if (left_channel[i - 1] < 0.0 && left_channel[i] >= 0.0) {
            ++rising_crossings;
        }
    }
    const double duration_s = static_cast<double>(left_channel.size()) / 48000.0;
    const double estimated_hz = static_cast<double>(rising_crossings) / duration_s;
    EXPECT_NEAR(estimated_hz, 440.0, 5.0);

    // Goertzel-style single-bin check: strong energy at 440 Hz, negligible at 1000 Hz.
    auto bin_magnitude = [&](double freq_hz) {
        double re = 0.0;
        double im = 0.0;
        const double w = 2.0 * std::numbers::pi * freq_hz / 48000.0;
        for (std::size_t n = 0; n < left_channel.size(); ++n) {
            re += left_channel[n] * std::cos(w * static_cast<double>(n));
            im -= left_channel[n] * std::sin(w * static_cast<double>(n));
        }
        return std::hypot(re, im) / static_cast<double>(left_channel.size());
    };
    EXPECT_GT(bin_magnitude(440.0), 7500.0);
    EXPECT_LT(bin_magnitude(1000.0), 200.0);
}

TEST(SyntheticAudioCaptureTest, StopUnblocksAcquireFrame) {
    llgss::fakes::SyntheticAudioCapture cap(true);
    ASSERT_TRUE(cap.Initialize({48000, 2, 480}));

    llgss::core::AudioFrame first;
    ASSERT_TRUE(cap.AcquireFrame(first, 100));
    cap.Stop();

    llgss::core::AudioFrame after_stop;
    EXPECT_FALSE(cap.AcquireFrame(after_stop, 100));
}

} // namespace
