#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <vector>

#include <gtest/gtest.h>

#include "codec/encoder_config.hpp"
#include "codec/ffmpeg_video_encoder.hpp"
#include "codec/h264_annexb.hpp"
#include "codec/hardware_prober.hpp"
#include "core/video_types.hpp"
#include "fakes/synthetic_video_capture.hpp"

namespace {

using llgss::codec::AccessUnitSummary;
using llgss::codec::CurrentEncoderPlatform;
using llgss::codec::FFmpegVideoEncoder;
using llgss::codec::H264Profile;
using llgss::codec::HardwareProber;
using llgss::codec::InspectAccessUnit;
using llgss::codec::IsHardwareBackend;
using llgss::codec::ProbeOrderForPlatform;
using llgss::codec::ProbeResult;
using llgss::codec::VideoEncoderBackend;
using llgss::codec::VideoEncoderConfig;
using llgss::core::DisplayTarget;
using llgss::core::EncodedPacket;
using llgss::core::GpuFrame;
using llgss::fakes::SyntheticVideoCapture;

double Percentile(const std::vector<double>& sorted, double pct) {
    if (sorted.empty()) {
        return 0.0;
    }
    const std::size_t idx = static_cast<std::size_t>(
        std::clamp(pct * static_cast<double>(sorted.size() - 1), 0.0, static_cast<double>(sorted.size() - 1)));
    return sorted[idx];
}

TEST(HardwareEncoderHilTest, Encodes120Frames1080p60Within6MsP95) {
    HardwareProber prober(CurrentEncoderPlatform());

    VideoEncoderConfig selected_cfg{};
    selected_cfg.width = 1920;
    selected_cfg.height = 1080;
    selected_cfg.fps = 60;
    selected_cfg.bitrate_kbps = 18000;
    selected_cfg.profile = H264Profile::kConstrainedBaseline;
    selected_cfg.level_idc = 42;

    bool found_hw = false;
    for (const VideoEncoderBackend candidate : ProbeOrderForPlatform(CurrentEncoderPlatform())) {
        if (!IsHardwareBackend(candidate)) {
            continue;
        }
        selected_cfg.preferred_backend = candidate;
        const ProbeResult probe = prober.Probe(selected_cfg);
        if (probe.found) {
            found_hw = true;
            break;
        }
    }

    if (!found_hw) {
        GTEST_SKIP() << "No hardware H.264 encoder available on this host";
    }

    FFmpegVideoEncoder encoder;
    ASSERT_TRUE(encoder.Initialize(selected_cfg, &prober)) << encoder.last_error();

    SyntheticVideoCapture cap(/*realtime_pacing=*/false);
    ASSERT_TRUE(cap.Initialize(DisplayTarget{.id = "hil", .width = 1920, .height = 1080, .fps = 60}));

    constexpr int kWarmupFrames = 5;
    constexpr int kMeasuredFrames = 120;
    std::vector<double> timings_ms;
    timings_ms.reserve(kMeasuredFrames);

    for (int i = 0; i < kWarmupFrames + kMeasuredFrames; ++i) {
        if (i == kWarmupFrames + 60) {
            encoder.RequestKeyframe();
        }

        GpuFrame frame{};
        ASSERT_TRUE(cap.AcquireFrame(frame, 1000));
        EncodedPacket pkt{};

        const auto t0 = std::chrono::steady_clock::now();
        ASSERT_TRUE(encoder.Encode(frame, pkt)) << "frame " << i << ": " << encoder.last_error();
        const auto t1 = std::chrono::steady_clock::now();

        const AccessUnitSummary summary = InspectAccessUnit(pkt.annexb_data);
        ASSERT_TRUE(summary.valid_annexb);
        EXPECT_FALSE(summary.has_b_slice) << "B-slice detected on HW encoder frame " << i;
        if (summary.sps_profile_level.valid) {
            EXPECT_TRUE(summary.sps_profile_level.MatchesProfileLevelId(
                encoder.expected_profile_level_id()))
                << "HW SPS mismatch: got " << summary.sps_profile_level.ToHexString()
                << ", expected compatible with " << encoder.expected_profile_level_id();
        }
        if (i == kWarmupFrames + 60) {
            EXPECT_TRUE(pkt.is_keyframe);
            EXPECT_TRUE(summary.has_idr);
        }

        if (i >= kWarmupFrames) {
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            timings_ms.push_back(ms);
        }
    }

    std::sort(timings_ms.begin(), timings_ms.end());
    const double p50 = Percentile(timings_ms, 0.50);
    const double p95 = Percentile(timings_ms, 0.95);
    const double p99 = Percentile(timings_ms, 0.99);

    std::cout << "[HIL] backend=" << encoder.active_codec_name()
              << " fallback_flags=" << (encoder.used_nvenc_fallback_flags() ? "true" : "false")
              << " p50=" << p50 << "ms p95=" << p95 << "ms p99=" << p99 << "ms\n";

    EXPECT_LE(p95, 6.0) << "HW encode p95 exceeded 6.0 ms SLA on " << encoder.active_codec_name();
}

} // namespace
