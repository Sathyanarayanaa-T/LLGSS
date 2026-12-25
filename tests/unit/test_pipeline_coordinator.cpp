#include <atomic>
#include <chrono>
#include <thread>

#include <gtest/gtest.h>

#include "core/pipeline_coordinator.hpp"
#include "fakes/synthetic_audio_capture.hpp"
#include "fakes/synthetic_video_capture.hpp"

namespace {

class StubVideoEncoder final : public llgss::core::IVideoEncoder {
public:
    bool Initialize(uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps) override {
        (void)fps;
        (void)bitrate_kbps;
        initialized_.store(width > 0 && height > 0, std::memory_order_release);
        return initialized_.load(std::memory_order_acquire);
    }

    bool Encode(const llgss::core::GpuFrame& frame, llgss::core::EncodedPacket& out_pkt) override {
        const bool is_idr = keyframe_pending_.exchange(false, std::memory_order_acq_rel);
        out_pkt.annexb_data = {0x00, 0x00, 0x00, 0x01, static_cast<uint8_t>(is_idr ? 0x65 : 0x41)};
        out_pkt.pts_us = frame.pts_us;
        out_pkt.frame_id = frame.frame_id;
        out_pkt.is_keyframe = is_idr;
        if (is_idr) {
            keyframes_emitted_.fetch_add(1, std::memory_order_release);
        }
        return true;
    }

    void RequestKeyframe() override {
        keyframe_pending_.store(true, std::memory_order_release);
    }

    uint64_t keyframes_emitted() const noexcept {
        return keyframes_emitted_.load(std::memory_order_acquire);
    }

private:
    std::atomic<bool> initialized_{false};
    std::atomic<bool> keyframe_pending_{false};
    std::atomic<uint64_t> keyframes_emitted_{0};
};

class StubAudioEncoder final : public llgss::core::IAudioEncoder {
public:
    bool Initialize(uint32_t sample_rate, uint16_t channels, uint32_t bitrate_kbps) override {
        (void)bitrate_kbps;
        return sample_rate > 0 && channels > 0;
    }

    bool Encode(const llgss::core::AudioFrame& frame,
                llgss::core::EncodedAudioPacket& out_pkt) override {
        out_pkt.data = {0xF8, 0xFF, 0xFE};
        out_pkt.pts_us = frame.pts_us;
        out_pkt.num_samples = frame.num_samples;
        return true;
    }
};

TEST(PipelineCoordinatorTest, RejectsMissingOrMismatchedDependencies) {
    llgss::core::PipelineConfig cfg;
    cfg.display = {"test", 320, 240, 60};
    cfg.audio = {48000, 2, 480};

    llgss::core::PipelineCoordinator missing_all(cfg, {});
    EXPECT_FALSE(missing_all.Start());
    EXPECT_FALSE(missing_all.IsRunning());

    llgss::fakes::SyntheticVideoCapture video_cap(false);
    StubVideoEncoder video_enc;
    llgss::fakes::SyntheticAudioCapture audio_cap(false);

    // Audio capture without audio encoder must fail Start().
    llgss::core::PipelineDependencies mismatched;
    mismatched.video_capture = &video_cap;
    mismatched.video_encoder = &video_enc;
    mismatched.audio_capture = &audio_cap;
    llgss::core::PipelineCoordinator bad_audio(cfg, mismatched);
    EXPECT_FALSE(bad_audio.Start());
    EXPECT_FALSE(bad_audio.IsRunning());
}

TEST(PipelineCoordinatorTest, StartStopRestartLifecycleAndKeyframeForwarding) {
    llgss::fakes::SyntheticVideoCapture video_cap(true);
    llgss::fakes::SyntheticAudioCapture audio_cap(true);
    StubVideoEncoder video_enc;
    StubAudioEncoder audio_enc;

    std::atomic<uint64_t> dispatched_video{0};
    std::atomic<uint64_t> dispatched_audio{0};
    std::atomic<uint64_t> dispatched_keyframes{0};

    llgss::core::PipelineConfig cfg;
    cfg.display = {"synthetic-0", 320, 240, 60};
    cfg.audio = {48000, 2, 480};
    cfg.capture_timeout_ms = 20;

    llgss::core::PipelineDependencies deps;
    deps.video_capture = &video_cap;
    deps.video_encoder = &video_enc;
    deps.audio_capture = &audio_cap;
    deps.audio_encoder = &audio_enc;
    deps.on_video_packet = [&](llgss::core::EncodedPacket&& pkt) {
        if (pkt.is_keyframe) {
            dispatched_keyframes.fetch_add(1, std::memory_order_release);
        }
        dispatched_video.fetch_add(1, std::memory_order_release);
    };
    deps.on_audio_packet = [&](llgss::core::EncodedAudioPacket&&) {
        dispatched_audio.fetch_add(1, std::memory_order_release);
    };

    llgss::core::PipelineCoordinator coordinator(cfg, deps);

    // Run 3 complete Start -> stream -> RequestKeyframe -> Stop cycles.
    for (int cycle = 0; cycle < 3; ++cycle) {
        dispatched_video.store(0, std::memory_order_release);
        dispatched_audio.store(0, std::memory_order_release);
        dispatched_keyframes.store(0, std::memory_order_release);

        ASSERT_TRUE(coordinator.Start());
        EXPECT_TRUE(coordinator.IsRunning());
        // Duplicate Start() while running must fail cleanly.
        EXPECT_FALSE(coordinator.Start());

        coordinator.RequestKeyframe();

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            if (dispatched_video.load(std::memory_order_acquire) >= 3 &&
                dispatched_audio.load(std::memory_order_acquire) >= 3 &&
                dispatched_keyframes.load(std::memory_order_acquire) >= 1) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        const auto stats = coordinator.Stats();
        EXPECT_GE(stats.video_frames_captured, 3u);
        EXPECT_GE(stats.video_packets_encoded, 3u);
        EXPECT_GE(stats.video_packets_dispatched, 3u);
        EXPECT_GE(stats.audio_frames_captured, 3u);
        EXPECT_GE(stats.audio_packets_encoded, 3u);
        EXPECT_GE(stats.audio_packets_dispatched, 3u);
        EXPECT_GE(stats.keyframes_requested, 1u);
        EXPECT_GE(dispatched_keyframes.load(std::memory_order_acquire), 1u);

        coordinator.Stop();
        // Calling Stop() twice must be a safe no-op.
        coordinator.Stop();
        EXPECT_FALSE(coordinator.IsRunning());
        EXPECT_EQ(video_cap.active_count(), 0u);
    }

    EXPECT_GE(video_enc.keyframes_emitted(), 3u);
}

TEST(PipelineCoordinatorTest, VideoOnlyPipelineShutsDownCleanly) {
    llgss::fakes::SyntheticVideoCapture video_cap(true);
    StubVideoEncoder video_enc;
    std::atomic<uint64_t> dispatched{0};

    llgss::core::PipelineConfig cfg;
    cfg.display = {"synthetic-0", 320, 240, 60};
    cfg.capture_timeout_ms = 20;

    llgss::core::PipelineDependencies deps;
    deps.video_capture = &video_cap;
    deps.video_encoder = &video_enc;
    deps.on_video_packet = [&](llgss::core::EncodedPacket&&) {
        dispatched.fetch_add(1, std::memory_order_release);
    };

    llgss::core::PipelineCoordinator coordinator(cfg, deps);
    ASSERT_TRUE(coordinator.Start());

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (dispatched.load(std::memory_order_acquire) < 3 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    coordinator.Stop();
    EXPECT_GE(dispatched.load(std::memory_order_acquire), 3u);
    EXPECT_EQ(video_cap.active_count(), 0u);
}

} // namespace
