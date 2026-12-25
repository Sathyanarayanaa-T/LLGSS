#include <limits>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "codec/encoder_config.hpp"
#include "codec/hardware_prober.hpp"

namespace {

using llgss::codec::BuildEncoderParams;
using llgss::codec::BuiltEncoderParams;
using llgss::codec::EncoderPlatform;
using llgss::codec::H264Profile;
using llgss::codec::HardwareProber;
using llgss::codec::ProbeCallbacks;
using llgss::codec::ProbeOrderForPlatform;
using llgss::codec::ProbeResult;
using llgss::codec::ProfileLevelIdFor;
using llgss::codec::VideoEncoderBackend;
using llgss::codec::VideoEncoderConfig;

TEST(EncoderConfigTest, ValidatesDimensionsFpsAndBitrate) {
    VideoEncoderConfig cfg{};
    EXPECT_TRUE(cfg.IsValid());
    EXPECT_EQ(cfg.BitrateBps(), 18'000'000ULL);
    EXPECT_EQ(cfg.VbvBufferSizeBits(), 300'000U); // 18 Mbps / 60 fps

    VideoEncoderConfig odd_width = cfg;
    odd_width.width = 1919;
    EXPECT_FALSE(odd_width.IsValid());

    VideoEncoderConfig zero_fps = cfg;
    zero_fps.fps = 0;
    EXPECT_FALSE(zero_fps.IsValid());

    VideoEncoderConfig zero_bitrate = cfg;
    zero_bitrate.bitrate_kbps = 0;
    EXPECT_FALSE(zero_bitrate.IsValid());
}

TEST(EncoderConfigTest, BuildsLowLatencyX264ParamsPerProfile) {
    VideoEncoderConfig cfg{};
    cfg.width = 1920;
    cfg.height = 1080;
    cfg.fps = 60;
    cfg.bitrate_kbps = 18000;

    // Constrained Baseline (42e02a)
    cfg.profile = H264Profile::kConstrainedBaseline;
    const BuiltEncoderParams cb = BuildEncoderParams(cfg, VideoEncoderBackend::kLibx264);
    EXPECT_EQ(cb.max_b_frames, 0);
    EXPECT_EQ(cb.bit_rate_bps, 18'000'000);
    EXPECT_EQ(cb.rc_max_rate_bps, 18'000'000);
    EXPECT_EQ(cb.rc_min_rate_bps, 18'000'000);
    EXPECT_EQ(cb.rc_buffer_size_bits, 300'000);
    EXPECT_EQ(cb.gop_size, std::numeric_limits<int>::max());
    EXPECT_EQ(cb.keyint_min, std::numeric_limits<int>::max());
    EXPECT_EQ(cb.expected_profile_level_id, "42e02a");
    EXPECT_EQ(cb.FindOption("preset"), "ultrafast");
    EXPECT_EQ(cb.FindOption("tune"), "zerolatency");
    const auto cb_x264 = cb.FindOption("x264-params");
    ASSERT_TRUE(cb_x264.has_value());
    EXPECT_NE(cb_x264->find("bframes=0"), std::string_view::npos);
    EXPECT_NE(cb_x264->find("rc-lookahead=0"), std::string_view::npos);
    EXPECT_NE(cb_x264->find("repeat-headers=1"), std::string_view::npos);
    EXPECT_NE(cb_x264->find("keyint=infinite"), std::string_view::npos);
    EXPECT_NE(cb_x264->find("vbv-bufsize=300"), std::string_view::npos);
    EXPECT_NE(cb_x264->find("cabac=0:8x8dct=0:weightp=0"), std::string_view::npos);

    // Main (4d002a) must enforce cabac=1
    cfg.profile = H264Profile::kMain;
    const BuiltEncoderParams main_p = BuildEncoderParams(cfg, VideoEncoderBackend::kLibx264);
    EXPECT_EQ(main_p.expected_profile_level_id, "4d002a");
    ASSERT_TRUE(main_p.FindOption("x264-params").has_value());
    EXPECT_NE(main_p.FindOption("x264-params")->find("cabac=1:8x8dct=0"), std::string_view::npos);

    // High (64002a) must enforce cabac=1:8x8dct=1
    cfg.profile = H264Profile::kHigh;
    const BuiltEncoderParams high_p = BuildEncoderParams(cfg, VideoEncoderBackend::kLibx264);
    EXPECT_EQ(high_p.expected_profile_level_id, "64002a");
    ASSERT_TRUE(high_p.FindOption("x264-params").has_value());
    EXPECT_NE(high_p.FindOption("x264-params")->find("cabac=1:8x8dct=1"), std::string_view::npos);
}

TEST(EncoderConfigTest, PlatformProbeOrderMatchesHld) {
    const auto linux_order = ProbeOrderForPlatform(EncoderPlatform::kLinux);
    ASSERT_EQ(linux_order.size(), 3U);
    EXPECT_EQ(linux_order[0], VideoEncoderBackend::kNvenc);
    EXPECT_EQ(linux_order[1], VideoEncoderBackend::kVaapi);
    EXPECT_EQ(linux_order[2], VideoEncoderBackend::kLibx264);

    const auto win_order = ProbeOrderForPlatform(EncoderPlatform::kWindows);
    ASSERT_EQ(win_order.size(), 4U);
    EXPECT_EQ(win_order[0], VideoEncoderBackend::kNvenc);
    EXPECT_EQ(win_order[1], VideoEncoderBackend::kAmf);
    EXPECT_EQ(win_order[2], VideoEncoderBackend::kQsv);
    EXPECT_EQ(win_order[3], VideoEncoderBackend::kLibx264);
}

TEST(HardwareProberTest, LinuxFallbackOrderSkipsUnavailableAndFailingBackends) {
    std::vector<std::string> checked;
    std::vector<std::string> opened_calls;

    ProbeCallbacks cb{};
    cb.is_codec_available = [&](std::string_view name) {
        checked.emplace_back(name);
        return name == "h264_vaapi" || name == "libx264"; // NVENC unavailable
    };
    cb.try_open_encoder = [&](const VideoEncoderConfig&, const BuiltEncoderParams& params, std::string& err) {
        opened_calls.push_back(params.codec_name);
        if (params.codec_name == "h264_vaapi") {
            err = "no render node";
            return false;
        }
        return params.codec_name == "libx264";
    };

    HardwareProber prober(std::move(cb), EncoderPlatform::kLinux);
    const ProbeResult result = prober.Probe(VideoEncoderConfig{});
    ASSERT_TRUE(result.found);
    EXPECT_EQ(result.backend, VideoEncoderBackend::kLibx264);
    EXPECT_FALSE(result.used_nvenc_fallback_flags);
    EXPECT_EQ(checked, (std::vector<std::string>{"h264_nvenc", "h264_vaapi", "libx264"}));
    EXPECT_EQ(opened_calls, (std::vector<std::string>{"h264_vaapi", "libx264"}));
}

TEST(HardwareProberTest, WindowsFallbackOrderFollowsNvencAmfQsvLibx264) {
    std::vector<std::string> checked;
    ProbeCallbacks cb{};
    cb.is_codec_available = [&](std::string_view name) {
        checked.emplace_back(name);
        return name == "h264_qsv" || name == "libx264";
    };
    cb.try_open_encoder = [&](const VideoEncoderConfig&, const BuiltEncoderParams& params, std::string&) {
        return params.codec_name == "h264_qsv";
    };

    HardwareProber prober(std::move(cb), EncoderPlatform::kWindows);
    const ProbeResult result = prober.Probe(VideoEncoderConfig{});
    ASSERT_TRUE(result.found);
    EXPECT_EQ(result.backend, VideoEncoderBackend::kQsv);
    EXPECT_EQ(checked, (std::vector<std::string>{"h264_nvenc", "h264_amf", "h264_qsv"}));
}

TEST(HardwareProberTest, OlderNvencDropsUnsupportedAqAndLookaheadOptions) {
    int nvenc_attempts = 0;
    ProbeCallbacks cb{};
    cb.is_codec_available = [](std::string_view name) { return name == "h264_nvenc"; };
    cb.try_open_encoder = [&](const VideoEncoderConfig&, const BuiltEncoderParams& params, std::string& err) {
        ++nvenc_attempts;
        // Simulate older NVENC rejecting spatial-aq / rc-lookahead.
        if (params.FindOption("spatial-aq").has_value() ||
            params.FindOption("rc-lookahead").has_value()) {
            err = "unsupported option on legacy GPU";
            return false;
        }
        return true;
    };

    HardwareProber prober(std::move(cb), EncoderPlatform::kLinux);
    const ProbeResult result = prober.Probe(VideoEncoderConfig{});
    ASSERT_TRUE(result.found);
    EXPECT_EQ(result.backend, VideoEncoderBackend::kNvenc);
    EXPECT_TRUE(result.used_nvenc_fallback_flags);
    EXPECT_EQ(nvenc_attempts, 2);
    EXPECT_FALSE(result.nvenc_caps.supports_spatial_aq);
    EXPECT_FALSE(result.nvenc_caps.supports_rc_lookahead);
    EXPECT_FALSE(result.params.FindOption("spatial-aq").has_value());
    EXPECT_FALSE(result.params.FindOption("rc-lookahead").has_value());
}

TEST(HardwareProberTest, OlderNvencTier3DropsPresetP1AndTuneAndFallsBackToLegacyPreset) {
    int nvenc_attempts = 0;
    ProbeCallbacks cb{};
    cb.is_codec_available = [](std::string_view name) { return name == "h264_nvenc"; };
    cb.try_open_encoder = [&](const VideoEncoderConfig&, const BuiltEncoderParams& params, std::string& err) {
        ++nvenc_attempts;
        if (params.FindOption("tune").has_value() || params.FindOption("preset") == "p1") {
            err = "old driver";
            return false;
        }
        return true;
    };

    HardwareProber prober(std::move(cb), EncoderPlatform::kLinux);
    const ProbeResult result = prober.Probe(VideoEncoderConfig{});
    ASSERT_TRUE(result.found);
    EXPECT_EQ(result.backend, VideoEncoderBackend::kNvenc);
    EXPECT_TRUE(result.used_nvenc_fallback_flags);
    EXPECT_EQ(nvenc_attempts, 3);
    EXPECT_EQ(result.params.FindOption("preset"), "fast");
    EXPECT_FALSE(result.params.FindOption("tune").has_value());
    EXPECT_FALSE(result.params.FindOption("zerolatency").has_value());
}

TEST(HardwareProberTest, PreferredBackendProbesOnlyRequestedBackend) {
    std::set<std::string> checked;
    ProbeCallbacks cb{};
    cb.is_codec_available = [&](std::string_view name) {
        checked.emplace(name);
        return true;
    };
    cb.try_open_encoder = [&](const VideoEncoderConfig&, const BuiltEncoderParams& params, std::string&) {
        return params.codec_name == "libx264";
    };

    VideoEncoderConfig cfg{};
    cfg.preferred_backend = VideoEncoderBackend::kLibx264;
    HardwareProber prober(std::move(cb), EncoderPlatform::kLinux);
    const ProbeResult result = prober.Probe(cfg);
    ASSERT_TRUE(result.found);
    EXPECT_EQ(result.backend, VideoEncoderBackend::kLibx264);
    EXPECT_EQ(checked, (std::set<std::string>{"libx264"}));
}

TEST(HardwareProberTest, RejectsInvalidConfig) {
    HardwareProber prober(ProbeCallbacks{}, EncoderPlatform::kLinux);
    VideoEncoderConfig cfg{};
    cfg.width = 0;
    const ProbeResult result = prober.Probe(cfg);
    EXPECT_FALSE(result.found);
    ASSERT_FALSE(result.attempts.empty());
}

} // namespace
