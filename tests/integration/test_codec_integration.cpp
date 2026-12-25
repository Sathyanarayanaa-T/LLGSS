#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <opus/opus.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixfmt.h>
}

#include "codec/encoder_config.hpp"
#include "codec/ffmpeg_video_encoder.hpp"
#include "codec/h264_annexb.hpp"
#include "codec/opus_audio_encoder.hpp"
#include "core/audio_types.hpp"
#include "core/video_types.hpp"
#include "fakes/synthetic_audio_capture.hpp"
#include "fakes/synthetic_video_capture.hpp"

namespace {

using llgss::codec::AccessUnitSummary;
using llgss::codec::FFmpegVideoEncoder;
using llgss::codec::H264Profile;
using llgss::codec::InspectAccessUnit;
using llgss::codec::OpusAudioEncoder;
using llgss::codec::VideoEncoderBackend;
using llgss::codec::VideoEncoderConfig;
using llgss::core::AudioFormat;
using llgss::core::AudioFrame;
using llgss::core::DisplayTarget;
using llgss::core::EncodedAudioPacket;
using llgss::core::EncodedPacket;
using llgss::core::GpuFrame;
using llgss::core::PixelFormat;
using llgss::fakes::SyntheticAudioCapture;
using llgss::fakes::SyntheticVideoCapture;

struct DecCtxDeleter {
    void operator()(AVCodecContext* c) const noexcept { avcodec_free_context(&c); }
};
struct DecFrameDeleter {
    void operator()(AVFrame* f) const noexcept { av_frame_free(&f); }
};
struct DecPktDeleter {
    void operator()(AVPacket* p) const noexcept { av_packet_free(&p); }
};
struct OpusDecDeleter {
    void operator()(OpusDecoder* d) const noexcept { opus_decoder_destroy(d); }
};

double ComputeYPlanePsnr(const uint8_t* ref_y,
                       uint32_t ref_stride,
                       const uint8_t* dec_y,
                       int dec_stride,
                       uint32_t width,
                       uint32_t height) {
    double mse = 0.0;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* r = ref_y + static_cast<std::size_t>(y) * ref_stride;
        const uint8_t* d = dec_y + static_cast<std::size_t>(y) * static_cast<std::size_t>(dec_stride);
        for (uint32_t x = 0; x < width; ++x) {
            const double diff = static_cast<double>(r[x]) - static_cast<double>(d[x]);
            mse += diff * diff;
        }
    }
    mse /= static_cast<double>(width) * static_cast<double>(height);
    if (mse <= 1e-12) {
        return 99.0;
    }
    return 10.0 * std::log10((255.0 * 255.0) / mse);
}

double GoertzelPower(const std::vector<double>& samples, double sample_rate, double target_hz) {
    const double omega = 2.0 * 3.14159265358979323846 * target_hz / sample_rate;
    const double coeff = 2.0 * std::cos(omega);
    double s_prev = 0.0;
    double s_prev2 = 0.0;
    for (const double x : samples) {
        const double s = x + coeff * s_prev - s_prev2;
        s_prev2 = s_prev;
        s_prev = s;
    }
    return s_prev2 * s_prev2 + s_prev * s_prev - coeff * s_prev * s_prev2;
}

class Libx264ProfileTest : public ::testing::TestWithParam<H264Profile> {};

TEST_P(Libx264ProfileTest, Encodes120FramesWithGuardrailsAndRoundTripDecode) {
    const H264Profile profile = GetParam();

    constexpr uint32_t kWidth = 1920;
    constexpr uint32_t kHeight = 1080;
    constexpr uint32_t kFps = 60;
    constexpr int kFrameCount = 120;
    constexpr int kForceIdrIndex = 60;

    SyntheticVideoCapture cap(/*realtime_pacing=*/false);
    ASSERT_TRUE(cap.Initialize(DisplayTarget{.id = "synthetic", .width = kWidth, .height = kHeight, .fps = kFps}));

    VideoEncoderConfig cfg{};
    cfg.width = kWidth;
    cfg.height = kHeight;
    cfg.fps = kFps;
    cfg.bitrate_kbps = 18000;
    cfg.profile = profile;
    cfg.level_idc = 42;
    cfg.preferred_backend = VideoEncoderBackend::kLibx264;
    cfg.strict_profile_check = true;

    FFmpegVideoEncoder encoder;
    ASSERT_TRUE(encoder.Initialize(cfg)) << encoder.last_error();
    EXPECT_EQ(encoder.active_codec_name(), "libx264");

    // Keep reference Y plane for frame 0 and frame kForceIdrIndex for PSNR + barcode checks.
    std::vector<uint8_t> ref_y_frame0;
    uint64_t ref_frame0_id = 0;
    uint64_t ref_frame0_pts = 0;
    std::vector<EncodedPacket> packets;
    packets.reserve(kFrameCount);

    std::size_t total_b_slices = 0;
    std::size_t sps_seen_count = 0;
    std::string observed_sps_hex;

    for (int i = 0; i < kFrameCount; ++i) {
        if (i == kForceIdrIndex) {
            encoder.RequestKeyframe();
        }

        GpuFrame frame{};
        ASSERT_TRUE(cap.AcquireFrame(frame, 1000));
        if (i == 0) {
            const auto* base = static_cast<const uint8_t*>(frame.native_handle);
            ref_y_frame0.assign(base, base + static_cast<std::size_t>(frame.stride) * kHeight);
            ref_frame0_id = frame.frame_id;
            ref_frame0_pts = frame.pts_us;
        }

        EncodedPacket pkt{};
        ASSERT_TRUE(encoder.Encode(frame, pkt)) << "frame " << i << ": " << encoder.last_error();
        EXPECT_FALSE(pkt.annexb_data.empty());
        EXPECT_EQ(pkt.pts_us, frame.pts_us);
        EXPECT_EQ(pkt.frame_id, frame.frame_id);

        const AccessUnitSummary summary = InspectAccessUnit(pkt.annexb_data);
        ASSERT_TRUE(summary.valid_annexb) << "frame " << i;
        total_b_slices += summary.b_slice_count;
        EXPECT_FALSE(summary.has_b_slice) << "B-slice detected on frame " << i;

        if (summary.has_idr) {
            EXPECT_TRUE(pkt.is_keyframe) << "frame " << i;
            EXPECT_TRUE(summary.has_sps) << "Missing SPS on IDR frame " << i;
            EXPECT_TRUE(summary.has_pps) << "Missing PPS on IDR frame " << i;
            EXPECT_TRUE(summary.sps_before_idr) << "SPS must precede IDR on frame " << i;
            EXPECT_TRUE(summary.pps_before_idr) << "PPS must precede IDR on frame " << i;
        }

        if (summary.sps_profile_level.valid) {
            ++sps_seen_count;
            observed_sps_hex = summary.sps_profile_level.ToHexString();
            EXPECT_TRUE(summary.sps_profile_level.MatchesProfileLevelId(
                encoder.expected_profile_level_id()))
                << "got " << observed_sps_hex << ", expected compatible with "
                << encoder.expected_profile_level_id();
        }

        if (i == 0 || i == kForceIdrIndex) {
            EXPECT_TRUE(pkt.is_keyframe) << "Expected IDR at frame " << i;
            EXPECT_TRUE(summary.has_idr) << "Expected IDR NAL at frame " << i;
        } else {
            // Infinite GOP: no unsolicited periodic keyframes.
            EXPECT_FALSE(pkt.is_keyframe) << "Unexpected unsolicited IDR at frame " << i;
        }

        packets.push_back(std::move(pkt));
    }

    EXPECT_EQ(total_b_slices, 0U);
    EXPECT_GE(sps_seen_count, 2U);
    EXPECT_FALSE(observed_sps_hex.empty());

    // Round-trip decode through FFmpeg H.264 decoder (if available) and verify PSNR + barcode.
    const AVCodec* dec_codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (dec_codec != nullptr) {
        std::unique_ptr<AVCodecContext, DecCtxDeleter> dec_ctx(avcodec_alloc_context3(dec_codec));
        ASSERT_NE(dec_ctx, nullptr);
        ASSERT_EQ(avcodec_open2(dec_ctx.get(), dec_codec, nullptr), 0);

        std::unique_ptr<AVPacket, DecPktDeleter> dec_pkt(av_packet_alloc());
        std::unique_ptr<AVFrame, DecFrameDeleter> dec_frame(av_frame_alloc());
        ASSERT_NE(dec_pkt, nullptr);
        ASSERT_NE(dec_frame, nullptr);

        ASSERT_EQ(av_new_packet(dec_pkt.get(), static_cast<int>(packets[0].annexb_data.size())), 0);
        std::memcpy(dec_pkt->data, packets[0].annexb_data.data(), packets[0].annexb_data.size());
        ASSERT_EQ(avcodec_send_packet(dec_ctx.get(), dec_pkt.get()), 0);
        av_packet_unref(dec_pkt.get());

        // Flush decoder to obtain frame 0 cleanly.
        int recv = avcodec_receive_frame(dec_ctx.get(), dec_frame.get());
        if (recv == AVERROR(EAGAIN)) {
            ASSERT_EQ(avcodec_send_packet(dec_ctx.get(), nullptr), 0);
            recv = avcodec_receive_frame(dec_ctx.get(), dec_frame.get());
        }
        ASSERT_EQ(recv, 0);
        EXPECT_EQ(dec_frame->width, static_cast<int>(kWidth));
        EXPECT_EQ(dec_frame->height, static_cast<int>(kHeight));

        const double psnr = ComputeYPlanePsnr(ref_y_frame0.data(),
                                              kWidth,
                                              dec_frame->data[0],
                                              dec_frame->linesize[0],
                                              kWidth,
                                              kHeight);
        EXPECT_GE(psnr, 25.0) << "Unexpectedly low Y-plane PSNR: " << psnr;

        const std::size_t y_bytes = static_cast<std::size_t>(dec_frame->linesize[0]) * kHeight;
        const auto barcode = SyntheticVideoCapture::DecodeBarcode(
            std::span<const uint8_t>(dec_frame->data[0], y_bytes),
            kWidth,
            kHeight,
            static_cast<uint32_t>(dec_frame->linesize[0]));
        EXPECT_TRUE(barcode.valid);
        EXPECT_EQ(barcode.magic, SyntheticVideoCapture::kBarcodeMagic);
        EXPECT_EQ(barcode.frame_id, static_cast<uint32_t>(ref_frame0_id));
        EXPECT_EQ(barcode.pts_us, ref_frame0_pts);
    }
}

INSTANTIATE_TEST_SUITE_P(
    AllWebOsProfiles,
    Libx264ProfileTest,
    ::testing::Values(H264Profile::kConstrainedBaseline, H264Profile::kMain, H264Profile::kHigh),
    [](const ::testing::TestParamInfo<H264Profile>& info) {
        switch (info.param) {
        case H264Profile::kConstrainedBaseline:
            return "ConstrainedBaseline";
        case H264Profile::kMain:
            return "Main";
        case H264Profile::kHigh:
            return "High";
        }
        return "Unknown";
    });

TEST(FFmpegVideoEncoderIntegrationTest, RejectsInvalidFramesAndUnsupportedPixelFormats) {
    FFmpegVideoEncoder encoder;
    GpuFrame empty{};
    EncodedPacket pkt{};
    EXPECT_FALSE(encoder.Encode(empty, pkt));

    VideoEncoderConfig cfg{};
    cfg.width = 320;
    cfg.height = 180;
    cfg.fps = 60;
    cfg.bitrate_kbps = 2000;
    cfg.preferred_backend = VideoEncoderBackend::kLibx264;
    ASSERT_TRUE(encoder.Initialize(cfg)) << encoder.last_error();

    // Unsupported formats (Phase 4/6 seams)
    GpuFrame dmabuf{};
    dmabuf.format = PixelFormat::kDmaBuf;
    dmabuf.native_fd = 42;
    EXPECT_FALSE(encoder.Encode(dmabuf, pkt));

    GpuFrame d3d11{};
    d3d11.format = PixelFormat::kD3D11;
    d3d11.native_handle = &d3d11;
    EXPECT_FALSE(encoder.Encode(d3d11, pkt));

    GpuFrame bgra{};
    bgra.format = PixelFormat::kBgra8;
    bgra.native_handle = &bgra;
    EXPECT_FALSE(encoder.Encode(bgra, pkt));

    // Mismatched dimensions
    std::vector<uint8_t> nv12(640 * 360 * 3 / 2, 16);
    GpuFrame wrong_dims{};
    wrong_dims.format = PixelFormat::kNv12;
    wrong_dims.native_handle = nv12.data();
    wrong_dims.width = 640;
    wrong_dims.height = 360;
    wrong_dims.stride = 640;
    wrong_dims.data_size = nv12.size();
    EXPECT_FALSE(encoder.Encode(wrong_dims, pkt));
}

TEST(OpusAudioIntegrationTest, RoundTrip20Synthetic440HzBlocks) {
    constexpr uint32_t kSampleRate = 48000;
    constexpr uint16_t kChannels = 2;
    constexpr uint32_t kBlockSamples = 480; // 10 ms
    constexpr int kBlocks = 20;

    SyntheticAudioCapture cap(/*realtime_pacing=*/false, 440.0, 0.5);
    ASSERT_TRUE(cap.Initialize(AudioFormat{kSampleRate, kChannels, kBlockSamples}));

    OpusAudioEncoder encoder;
    ASSERT_TRUE(encoder.Initialize(kSampleRate, kChannels, 128)) << encoder.last_error();

    int opus_err = OPUS_OK;
    std::unique_ptr<OpusDecoder, OpusDecDeleter> decoder(
        opus_decoder_create(static_cast<opus_int32>(kSampleRate), kChannels, &opus_err));
    ASSERT_EQ(opus_err, OPUS_OK);
    ASSERT_NE(decoder, nullptr);

    std::vector<double> decoded_left;
    decoded_left.reserve(kBlocks * kBlockSamples);
    std::vector<int16_t> pcm_out(kBlockSamples * kChannels);

    for (int i = 0; i < kBlocks; ++i) {
        AudioFrame frame{};
        ASSERT_TRUE(cap.AcquireFrame(frame, 1000));

        EncodedAudioPacket pkt{};
        ASSERT_TRUE(encoder.Encode(frame, pkt)) << encoder.last_error();
        EXPECT_FALSE(pkt.data.empty());
        EXPECT_EQ(pkt.pts_us, frame.pts_us);

        const int decoded_samples = opus_decode(decoder.get(),
                                                pkt.data.data(),
                                                static_cast<opus_int32>(pkt.data.size()),
                                                pcm_out.data(),
                                                static_cast<int>(kBlockSamples),
                                                0);
        ASSERT_EQ(decoded_samples, static_cast<int>(kBlockSamples));

        // Skip first 2 blocks to avoid Opus algorithmic priming transient.
        if (i >= 2) {
            for (int s = 0; s < decoded_samples; ++s) {
                decoded_left.push_back(static_cast<double>(pcm_out[static_cast<std::size_t>(s) * kChannels]) /
                                       32768.0);
            }
        }
    }

    ASSERT_GT(decoded_left.size(), 4800U);

    // Goertzel energy check: 440 Hz must strongly dominate neighboring bins.
    const double p440 = GoertzelPower(decoded_left, kSampleRate, 440.0);
    const double p220 = GoertzelPower(decoded_left, kSampleRate, 220.0);
    const double p660 = GoertzelPower(decoded_left, kSampleRate, 660.0);
    const double p880 = GoertzelPower(decoded_left, kSampleRate, 880.0);
    const double p1000 = GoertzelPower(decoded_left, kSampleRate, 1000.0);
    EXPECT_GT(p440, 100.0 * p220);
    EXPECT_GT(p440, 100.0 * p660);
    EXPECT_GT(p440, 100.0 * p880);
    EXPECT_GT(p440, 100.0 * p1000);

    // Zero-crossing frequency sanity check.
    std::size_t rising_crossings = 0;
    for (std::size_t i = 1; i < decoded_left.size(); ++i) {
        if (decoded_left[i - 1] < 0.0 && decoded_left[i] >= 0.0) {
            ++rising_crossings;
        }
    }
    const double duration_s = static_cast<double>(decoded_left.size()) / static_cast<double>(kSampleRate);
    const double estimated_hz = static_cast<double>(rising_crossings) / duration_s;
    EXPECT_NEAR(estimated_hz, 440.0, 15.0);
}

} // namespace
