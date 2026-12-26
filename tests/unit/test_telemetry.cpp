#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "core/pipeline_coordinator.hpp"
#include "core/telemetry.hpp"

namespace llgss::core {
namespace {

TEST(TelemetryTest, SerializesAllRequiredHldKeysAndEscapesStrings) {
    TelemetrySnapshot snap;
    snap.capture_ms_p50 = 0.8;
    snap.capture_ms_p95 = 1.4;
    snap.capture_ms_p99 = 1.9;
    snap.encode_ms_p50 = 3.1;
    snap.encode_ms_p95 = 4.9;
    snap.encode_ms_p99 = 5.8;
    snap.packetize_ms_p50 = 0.3;
    snap.packetize_ms_p95 = 0.9;
    snap.packetize_ms_p99 = 1.2;
    snap.video_frames_captured = 600;
    snap.video_frames_dropped = 2;
    snap.video_packets_encoded = 598;
    snap.video_packets_dropped = 1;
    snap.video_packets_dispatched = 597;
    snap.audio_frames_captured = 1000;
    snap.audio_packets_encoded = 1000;
    snap.audio_packets_dropped = 0;
    snap.audio_packets_dispatched = 1000;
    snap.current_bitrate_kbps = 14400;
    snap.target_bitrate_kbps = 18000;
    snap.min_bitrate_kbps = 4000;
    snap.max_bitrate_kbps = 18000;
    snap.active_encoder = "h264\"quoted\\path\n";
    snap.profile_level_id = "64002a";
    snap.capture_mode = "linux-pipewire-dmabuf";
    snap.zero_copy_active = true;
    snap.zero_copy_frames = 590;
    snap.shm_fallback_frames = 10;
    snap.pli_count = 3;
    snap.idr_count = 4;
    snap.encoder_reinit_count = 1;
    snap.session_reconnect_count = 2;
    snap.rtcp_rtt_ms = std::numeric_limits<double>::quiet_NaN();
    snap.rtcp_packet_loss_pct = std::numeric_limits<double>::infinity();

    const std::string json = SerializeTelemetryJson(snap);
    EXPECT_EQ(json.front(), '{');
    EXPECT_EQ(json.back(), '}');

    const std::vector<std::string> required_keys = {
        "capture_ms_p50", "capture_ms_p95", "capture_ms_p99",
        "encode_ms_p50", "encode_ms_p95", "encode_ms_p99",
        "packetize_ms_p50", "packetize_ms_p95", "packetize_ms_p99",
        "video_frames_captured", "video_frames_dropped",
        "video_packets_encoded", "video_packets_dropped", "video_packets_dispatched",
        "audio_frames_captured", "audio_packets_encoded",
        "audio_packets_dropped", "audio_packets_dispatched",
        "current_bitrate_kbps", "target_bitrate_kbps",
        "min_bitrate_kbps", "max_bitrate_kbps",
        "active_encoder", "profile_level_id", "capture_mode",
        "zero_copy_active", "zero_copy_frames", "shm_fallback_frames",
        "pli_count", "idr_count", "encoder_reinit_count", "session_reconnect_count",
        "rtcp_rtt_ms", "rtcp_packet_loss_pct",
    };
    for (const auto& key : required_keys) {
        EXPECT_NE(json.find("\"" + key + "\":"), std::string::npos) << "Missing key: " << key;
    }

    EXPECT_NE(json.find(R"("active_encoder":"h264\"quoted\\path\n")"), std::string::npos);
    EXPECT_NE(json.find(R"("rtcp_rtt_ms":0.000)"), std::string::npos);
    EXPECT_NE(json.find(R"("rtcp_packet_loss_pct":0.000)"), std::string::npos);
    EXPECT_EQ(json.find("nan"), std::string::npos);
    EXPECT_EQ(json.find("inf"), std::string::npos);
}

TEST(TelemetryTest, ResetRtcpStatsPreservesCumulativeCounters) {
    TelemetryRegistry reg;
    reg.AddVideoFramesCaptured(100);
    reg.IncrementSessionReconnectCount(2);
    reg.IncrementEncoderReinitCount(1);
    reg.SetRtcpStats(42.5, 5.25);

    auto s1 = reg.Snapshot();
    EXPECT_NEAR(s1.rtcp_rtt_ms, 42.5, 0.01);
    EXPECT_NEAR(s1.rtcp_packet_loss_pct, 5.25, 0.01);

    reg.ResetRtcpStats();
    auto s2 = reg.Snapshot();
    EXPECT_DOUBLE_EQ(s2.rtcp_rtt_ms, 0.0);
    EXPECT_DOUBLE_EQ(s2.rtcp_packet_loss_pct, 0.0);
    EXPECT_EQ(s2.video_frames_captured, 100U);
    EXPECT_EQ(s2.session_reconnect_count, 2U);
    EXPECT_EQ(s2.encoder_reinit_count, 1U);
}

class DummyVideoCapture final : public IVideoCapture {
public:
    bool Initialize(const DisplayTarget& target) override {
        target_ = target;
        stopping_.store(false, std::memory_order_release);
        return true;
    }

    bool AcquireFrame(GpuFrame& out_frame, uint32_t /*timeout_ms*/) override {
        if (stopping_.load(std::memory_order_acquire)) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        out_frame.frame_id = next_id_.fetch_add(1, std::memory_order_relaxed);
        out_frame.pts_us = out_frame.frame_id * 16667ULL;
        out_frame.width = target_.width;
        out_frame.height = target_.height;
        out_frame.format = PixelFormat::kNv12;
        out_frame.native_handle = this;
        return true;
    }

    void ReleaseFrame(const GpuFrame& /*frame*/) override {}
    void Stop() noexcept override { stopping_.store(true, std::memory_order_release); }

private:
    DisplayTarget target_{};
    std::atomic<bool> stopping_{false};
    std::atomic<uint64_t> next_id_{1};
};

class FlakyVideoEncoder final : public IVideoEncoder {
public:
    bool Initialize(uint32_t /*width*/, uint32_t /*height*/, uint32_t /*fps*/, uint32_t bitrate_kbps) override {
        const int n = init_calls.fetch_add(1, std::memory_order_acq_rel) + 1;
        last_bitrate_kbps.store(bitrate_kbps, std::memory_order_release);
        if (n == 2) {
            // Simulate one transient GPU reset re-init failure to exercise backoff path.
            return false;
        }
        return true;
    }

    bool Encode(const GpuFrame& frame, EncodedPacket& out_pkt) override {
        const int n = encode_calls.fetch_add(1, std::memory_order_acq_rel) + 1;
        last_recoverable_.store(false, std::memory_order_release);

        // Call 1: recoverable DMA-BUF rejection (must NOT count toward fatal re-init).
        if (n == 1) {
            last_recoverable_.store(true, std::memory_order_release);
            return false;
        }
        // Keep failing fatally until the 3rd Initialize() (initial + 1 failed re-init + 1 ok re-init)
        // succeeds after the bounded exponential backoff elapses.
        if (init_calls.load(std::memory_order_acquire) < 3) {
            return false;
        }

        out_pkt.frame_id = frame.frame_id;
        out_pkt.pts_us = frame.pts_us;
        out_pkt.is_keyframe = keyframe_pending_.exchange(false, std::memory_order_acq_rel);
        out_pkt.annexb_data = {0, 0, 0, 1, 0x65};
        return true;
    }

    void RequestKeyframe() override { keyframe_pending_.store(true, std::memory_order_release); }
    bool SetBitrate(uint32_t bitrate_kbps) override {
        last_bitrate_kbps.store(bitrate_kbps, std::memory_order_release);
        return true;
    }
    bool IsRecoverableError() const noexcept override {
        return last_recoverable_.load(std::memory_order_acquire);
    }

    std::atomic<int> init_calls{0};
    std::atomic<int> encode_calls{0};
    std::atomic<uint32_t> last_bitrate_kbps{0};

private:
    std::atomic<bool> last_recoverable_{false};
    std::atomic<bool> keyframe_pending_{false};
};

TEST(PipelineRecoveryTest, ReinitializesEncoderWithBackoffAndRequestsIdrWithoutStalling) {
    DummyVideoCapture cap;
    FlakyVideoEncoder enc;
    TelemetryRegistry telemetry;

    PipelineConfig cfg;
    cfg.display.width = 640;
    cfg.display.height = 360;
    cfg.display.fps = 60;
    cfg.video_bitrate_kbps = 15000;
    cfg.encoder_max_consecutive_failures = 3;
    cfg.encoder_reinit_base_backoff_ms = 20;
    cfg.encoder_reinit_max_backoff_ms = 100;

    std::atomic<uint64_t> dispatched{0};
    PipelineDependencies deps;
    deps.video_capture = &cap;
    deps.video_encoder = &enc;
    deps.telemetry = &telemetry;
    deps.on_video_packet = [&dispatched](EncodedPacket&& /*pkt*/) {
        dispatched.fetch_add(1, std::memory_order_release);
    };

    PipelineCoordinator pipe(cfg, std::move(deps));
    ASSERT_TRUE(pipe.Start());

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline &&
           dispatched.load(std::memory_order_acquire) < 3) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    pipe.Stop();

    const auto pstats = pipe.Stats();
    const auto tsnap = telemetry.Snapshot();
    EXPECT_GE(enc.init_calls.load(), 3); // Initial + 1 failed re-init + 1 successful re-init
    EXPECT_EQ(pstats.encoder_reinit_count, 1U);
    EXPECT_EQ(tsnap.encoder_reinit_count, 1U);
    EXPECT_GE(tsnap.idr_count, 1U);
    EXPECT_GE(dispatched.load(), 3U);
}

} // namespace
} // namespace llgss::core
