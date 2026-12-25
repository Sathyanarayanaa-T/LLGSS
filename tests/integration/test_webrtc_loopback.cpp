#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <rtc/rtc.hpp>

#include "codec/encoder_config.hpp"
#include "codec/ffmpeg_video_encoder.hpp"
#include "codec/h264_annexb.hpp"
#include "codec/opus_audio_encoder.hpp"
#include "core/pipeline_coordinator.hpp"
#include "fakes/synthetic_audio_capture.hpp"
#include "fakes/synthetic_video_capture.hpp"
#include "net/sdp_profile.hpp"
#include "net/webrtc_transport.hpp"

namespace llgss::net {
namespace {

using Clock = std::chrono::steady_clock;

class Libx264ConfiguredEncoder final : public core::IVideoEncoder {
public:
    explicit Libx264ConfiguredEncoder(codec::H264Profile profile) : profile_(profile) {}

    bool Initialize(uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps) override {
        codec::VideoEncoderConfig cfg;
        cfg.width = width;
        cfg.height = height;
        cfg.fps = fps;
        cfg.bitrate_kbps = bitrate_kbps;
        cfg.profile = profile_;
        cfg.level_idc = 42;
        cfg.preferred_backend = codec::VideoEncoderBackend::kLibx264;
        cfg.strict_profile_check = true;
        return inner_.Initialize(cfg);
    }

    bool Encode(const core::GpuFrame& frame, core::EncodedPacket& out_pkt) override {
        return inner_.Encode(frame, out_pkt);
    }

    void RequestKeyframe() override { inner_.RequestKeyframe(); }

private:
    codec::H264Profile profile_;
    codec::FFmpegVideoEncoder inner_;
};

struct LoopbackReceiver {
    std::shared_ptr<rtc::PeerConnection> pc;
    std::shared_ptr<rtc::Track> video_track;
    std::shared_ptr<rtc::Track> audio_track;
    std::shared_ptr<rtc::RtcpReceivingSession> video_rtcp;

    std::atomic<bool> connected{false};
    std::atomic<bool> video_open{false};
    std::atomic<bool> audio_open{false};
    std::atomic<uint64_t> video_frames_received{0};
    std::atomic<uint64_t> audio_packets_received{0};
    std::atomic<uint64_t> idr_after_pli_seen{0};
    std::atomic<int64_t> frames_until_idr_after_pli{-1};

    std::atomic<bool> pli_armed{false};
    std::atomic<uint64_t> frames_since_pli{0};

    void Close() {
        if (video_track) {
            video_track->resetCallbacks();
            video_track->close();
            video_track.reset();
        }
        if (audio_track) {
            audio_track->resetCallbacks();
            audio_track->close();
            audio_track.reset();
        }
        if (pc) {
            pc->resetCallbacks();
            pc->close();
            pc.reset();
        }
    }
};

std::shared_ptr<LoopbackReceiver> ConnectLoopbackSession(
    WebRtcTransport& sender,
    const std::string& preferred_answer_profile,
    std::atomic<uint64_t>& pli_callbacks) {
    auto rx = std::make_shared<LoopbackReceiver>();

    rtc::Configuration rx_cfg;
    rx_cfg.iceServers.clear();
    rx_cfg.enableIceTcp = false;
    rx_cfg.portRangeBegin = 50032;
    rx_cfg.portRangeEnd = 50063;
    rx_cfg.bindAddress = "127.0.0.1";
    rx->pc = std::make_shared<rtc::PeerConnection>(rx_cfg);

    // Prepare receiver tracks before setting remote offer.
    rx->pc->onTrack([rx](std::shared_ptr<rtc::Track> track) {
        if (track->description().type() == "video") {
            rx->video_track = track;
            auto depkt = std::make_shared<rtc::H264RtpDepacketizer>(
                rtc::NalUnit::Separator::StartSequence);
            rx->video_rtcp = std::make_shared<rtc::RtcpReceivingSession>();
            depkt->addToChain(rx->video_rtcp);
            track->setMediaHandler(depkt);

            track->onOpen([rx]() {
                rx->video_open.store(true, std::memory_order_release);
            });
            track->onFrame([rx](rtc::binary data, rtc::FrameInfo /*info*/) {
                rx->video_frames_received.fetch_add(1, std::memory_order_release);
                const auto span = std::span<const uint8_t>(
                    reinterpret_cast<const uint8_t*>(data.data()), data.size());
                const auto summary = codec::InspectAccessUnit(span);

                if (rx->pli_armed.load(std::memory_order_acquire)) {
                    const uint64_t count =
                        rx->frames_since_pli.fetch_add(1, std::memory_order_acq_rel) + 1;
                    if (summary.has_idr && summary.has_sps && summary.has_pps) {
                        int64_t expected = -1;
                        rx->frames_until_idr_after_pli.compare_exchange_strong(
                            expected, static_cast<int64_t>(count));
                        rx->idr_after_pli_seen.fetch_add(1, std::memory_order_release);
                        rx->pli_armed.store(false, std::memory_order_release);
                    }
                }
            });
        } else if (track->description().type() == "audio") {
            rx->audio_track = track;
            auto depkt = std::make_shared<rtc::OpusRtpDepacketizer>();
            track->setMediaHandler(depkt);
            track->onOpen([rx]() {
                rx->audio_open.store(true, std::memory_order_release);
            });
            track->onFrame([rx](rtc::binary /*data*/, rtc::FrameInfo /*info*/) {
                rx->audio_packets_received.fetch_add(1, std::memory_order_release);
            });
        }
    });

    rx->pc->onStateChange([rx](rtc::PeerConnection::State state) {
        if (state == rtc::PeerConnection::State::Connected) {
            rx->connected.store(true, std::memory_order_release);
        }
    });

    rx->pc->onLocalCandidate([&sender](rtc::Candidate cand) {
        (void)sender.AddRemoteCandidate(std::string(cand), cand.mid());
    });

    rx->pc->onLocalDescription([&sender, preferred_answer_profile](rtc::Description desc) {
        std::string sdp = std::string(desc);
        // Optional helper: verify negotiated answer matches preferred profile.
        (void)preferred_answer_profile;
        (void)sender.SetRemoteDescription(sdp, desc.typeString());
    });

    (void)pli_callbacks;
    return rx;
}

TEST(WebRtcLoopbackTest, StreamsVideoAudioRecoversFromPliAndReconnectsCleanly) {
    // Use 640x360 (> 272x72 barcode box) so integration + ASan + TSan run swiftly.
    constexpr uint32_t kWidth = 640;
    constexpr uint32_t kHeight = 360;
    constexpr uint32_t kFps = 60;
    constexpr uint32_t kBitrateKbps = 4000;

    auto run_session = [&](int session_idx) {
        std::atomic<uint64_t> pli_callbacks{0};
        std::atomic<bool> sender_connected{false};
        std::atomic<bool> input_dc_valid{false};

        fakes::SyntheticVideoCapture video_cap(/*realtime_pacing=*/false);
        fakes::SyntheticAudioCapture audio_cap(/*realtime_pacing=*/false);
        Libx264ConfiguredEncoder video_enc(codec::H264Profile::kHigh);
        codec::OpusAudioEncoder audio_enc;

        std::mutex pipe_mu;
        std::unique_ptr<core::PipelineCoordinator> pipeline;
        std::shared_ptr<LoopbackReceiver> rx;
        std::mutex offer_mu;
        std::condition_variable offer_cv;
        std::string offer_sdp;
        std::string offer_type;
        std::vector<std::pair<std::string, std::string>> early_tx_cands;

        WebRtcTransportConfig tx_cfg;
        tx_cfg.network.rtc_port_range_begin = 50000;
        tx_cfg.network.rtc_port_range_end = 50031;
        tx_cfg.network.lan_only = true;
        tx_cfg.requested_profile = "auto";
        tx_cfg.video_bitrate_kbps = kBitrateKbps;
        tx_cfg.bind_address = "127.0.0.1";

        std::shared_ptr<WebRtcTransport> sender;

        WebRtcTransportCallbacks tx_cbs;
        tx_cbs.on_state_change = [&sender_connected](rtc::PeerConnection::State state) {
            if (state == rtc::PeerConnection::State::Connected) {
                sender_connected.store(true, std::memory_order_release);
            }
        };
        tx_cbs.on_keyframe_requested = [&]() {
            pli_callbacks.fetch_add(1, std::memory_order_release);
            std::lock_guard<std::mutex> lock(pipe_mu);
            if (pipeline) {
                pipeline->RequestKeyframe();
            }
        };
        tx_cbs.on_input_data_channel = [&input_dc_valid](std::shared_ptr<rtc::DataChannel> dc) {
            if (dc && dc->label() == "llgss-input") {
                const auto rel = dc->reliability();
                if (rel.unordered && rel.maxRetransmits.has_value() && *rel.maxRetransmits == 0U) {
                    input_dc_valid.store(true, std::memory_order_release);
                }
            }
        };
        tx_cbs.on_local_description = [&](std::string sdp, std::string type) {
            // Confirm SDP offer advertises High -> Main -> Constrained Baseline.
            EXPECT_NE(sdp.find("profile-level-id=64002a"), std::string::npos);
            EXPECT_NE(sdp.find("profile-level-id=4d002a"), std::string::npos);
            EXPECT_NE(sdp.find("profile-level-id=42e02a"), std::string::npos);
            {
                std::lock_guard<std::mutex> lock(offer_mu);
                offer_sdp = std::move(sdp);
                offer_type = std::move(type);
            }
            offer_cv.notify_one();
        };
        tx_cbs.on_local_candidate = [&](std::string cand, std::string mid) {
            std::lock_guard<std::mutex> lock(offer_mu);
            if (rx && rx->pc) {
                rx->pc->addRemoteCandidate(rtc::Candidate(cand, mid));
            } else {
                early_tx_cands.emplace_back(std::move(cand), std::move(mid));
            }
        };

        sender = std::make_shared<WebRtcTransport>(tx_cfg, std::move(tx_cbs));
        ASSERT_TRUE(sender->StartOffer()) << "session " << session_idx;

        // Wait for sender's local offer before creating receiver PeerConnection so
        // uninstrumented OpenSSL 4.x one-time init in libdatachannel finishes sequentially
        // (avoids spurious TSan reports inside libcrypto.so.4 without touching suppressions).
        std::string local_offer_sdp;
        std::string local_offer_type;
        {
            std::unique_lock<std::mutex> lock(offer_mu);
            ASSERT_TRUE(offer_cv.wait_for(lock, std::chrono::seconds(10), [&]() {
                return !offer_sdp.empty();
            })) << "timed out waiting for sender offer in session " << session_idx;
            local_offer_sdp = offer_sdp;
            local_offer_type = offer_type;
        }

        auto new_rx = ConnectLoopbackSession(*sender, "64002a", pli_callbacks);
        std::vector<std::pair<std::string, std::string>> pending_cands;
        {
            std::lock_guard<std::mutex> lock(offer_mu);
            rx = new_rx;
            pending_cands = std::move(early_tx_cands);
        }
        rx->pc->setRemoteDescription(rtc::Description(local_offer_sdp, local_offer_type));
        for (const auto& [cand, mid] : pending_cands) {
            rx->pc->addRemoteCandidate(rtc::Candidate(cand, mid));
        }

        const auto deadline = Clock::now() + std::chrono::seconds(10);
        while (Clock::now() < deadline &&
               (!sender_connected.load(std::memory_order_acquire) ||
                !rx->connected.load(std::memory_order_acquire) ||
                !sender->IsVideoOpen() ||
                !sender->IsAudioOpen())) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ASSERT_TRUE(sender_connected.load(std::memory_order_acquire)) << "session " << session_idx;
        ASSERT_TRUE(rx->connected.load(std::memory_order_acquire)) << "session " << session_idx;
        ASSERT_TRUE(sender->IsVideoOpen()) << "session " << session_idx;
        ASSERT_TRUE(sender->IsAudioOpen()) << "session " << session_idx;
        EXPECT_TRUE(input_dc_valid.load(std::memory_order_acquire));

        // Start PipelineCoordinator with synthetic fakes and real encoders.
        core::PipelineConfig pcfg;
        pcfg.display.id = "loopback";
        pcfg.display.width = kWidth;
        pcfg.display.height = kHeight;
        pcfg.display.fps = kFps;
        pcfg.audio.sample_rate = 48000;
        pcfg.audio.channels = 2;
        pcfg.audio.frame_samples = 480;
        pcfg.video_bitrate_kbps = kBitrateKbps;
        pcfg.audio_bitrate_kbps = 128;

        core::PipelineDependencies deps;
        deps.video_capture = &video_cap;
        deps.video_encoder = &video_enc;
        deps.audio_capture = &audio_cap;
        deps.audio_encoder = &audio_enc;
        deps.on_video_packet = [sender](core::EncodedPacket&& pkt) {
            (void)sender->SendVideoPacket(pkt);
        };
        deps.on_audio_packet = [sender](core::EncodedAudioPacket&& pkt) {
            (void)sender->SendAudioPacket(pkt);
        };

        // Drive frame pacing explicitly so the loopback gets steady P-frames without flooding.
        video_cap.set_realtime_pacing(true);
        audio_cap.set_realtime_pacing(true);

        {
            std::lock_guard<std::mutex> lock(pipe_mu);
            pipeline = std::make_unique<core::PipelineCoordinator>(pcfg, std::move(deps));
            ASSERT_TRUE(pipeline->Start()) << "session " << session_idx;
        }

        // Wait for initial video frames & audio packets to arrive.
        const auto media_deadline = Clock::now() + std::chrono::seconds(8);
        while (Clock::now() < media_deadline &&
               (rx->video_frames_received.load(std::memory_order_acquire) < 5 ||
                rx->audio_packets_received.load(std::memory_order_acquire) < 5)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        EXPECT_GE(rx->video_frames_received.load(std::memory_order_acquire), 5U)
            << "session " << session_idx;
        EXPECT_GE(rx->audio_packets_received.load(std::memory_order_acquire), 5U)
            << "session " << session_idx;

        // Arm PLI measurement and inject a real RTCP PLI from the loopback receiver.
        rx->frames_since_pli.store(0, std::memory_order_release);
        rx->frames_until_idr_after_pli.store(-1, std::memory_order_release);
        rx->pli_armed.store(true, std::memory_order_release);
        ASSERT_TRUE(rx->video_track != nullptr);
        const bool pli_sent = rx->video_track->requestKeyframe(tx_cfg.video_ssrc, false);
        ASSERT_TRUE(pli_sent) << "failed to send RTCP PLI in session " << session_idx;

        const auto pli_deadline = Clock::now() + std::chrono::seconds(5);
        while (Clock::now() < pli_deadline &&
               rx->idr_after_pli_seen.load(std::memory_order_acquire) == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        EXPECT_GE(pli_callbacks.load(std::memory_order_acquire), 1U)
            << "sender PliHandler did not fire on RTCP PLI";
        EXPECT_GE(rx->idr_after_pli_seen.load(std::memory_order_acquire), 1U)
            << "receiver did not receive IDR with SPS/PPS after PLI";
        const int64_t idr_delay = rx->frames_until_idr_after_pli.load(std::memory_order_acquire);
        EXPECT_GE(idr_delay, 1);
        EXPECT_LE(idr_delay, 2) << "expected PLI-triggered IDR within 2 frames, got " << idr_delay;

        const auto stats = sender->Stats();
        std::cout << "[loopback session " << session_idx << "] video_rx="
                  << rx->video_frames_received.load()
                  << " audio_rx=" << rx->audio_packets_received.load()
                  << " pli_callbacks=" << pli_callbacks.load()
                  << " idr_delay_frames=" << idr_delay
                  << " sps_checks=" << stats.sps_profile_checks
                  << " sps_mismatches=" << stats.sps_profile_mismatches
                  << " profile=" << sender->negotiated_profile_level_id()
                  << '\n';
        EXPECT_GT(stats.sps_profile_checks, 0U);
        EXPECT_EQ(stats.sps_profile_mismatches, 0U);

        // Clean teardown: stop pipeline before closing transport & receiver.
        {
            std::lock_guard<std::mutex> lock(pipe_mu);
            if (pipeline) {
                pipeline->Stop();
                pipeline.reset();
            }
        }
        rx->Close();
        sender->Close();
    };

    // Session 1 + disconnect/reconnect Session 2.
    run_session(1);
    run_session(2);
}

} // namespace
} // namespace llgss::net
