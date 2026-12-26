#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
inline int CloseSock(SocketHandle s) { return closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
inline int CloseSock(SocketHandle s) { return ::close(s); }
#endif

#include <rtc/rtc.hpp>

#include "codec/encoder_config.hpp"
#include "codec/ffmpeg_video_encoder.hpp"
#include "codec/h264_annexb.hpp"
#include "core/bitrate_controller.hpp"
#include "core/clock.hpp"
#include "core/pipeline_coordinator.hpp"
#include "core/telemetry.hpp"
#include "fakes/synthetic_video_capture.hpp"
#include "net/signaling_server.hpp"
#include "net/webrtc_transport.hpp"

namespace llgss::net {
namespace {

using Clock = std::chrono::steady_clock;

class Libx264AdaptiveEncoder final : public core::IVideoEncoder {
public:
    explicit Libx264AdaptiveEncoder(codec::H264Profile profile) : profile_(profile) {}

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
    bool SetBitrate(uint32_t bitrate_kbps) override { return inner_.SetBitrate(bitrate_kbps); }
    bool IsRecoverableError() const noexcept override { return inner_.IsRecoverableError(); }

private:
    codec::H264Profile profile_;
    codec::FFmpegVideoEncoder inner_;
};

std::string HttpGetLoopback(uint16_t port, const std::string& path) {
#ifdef _WIN32
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    SocketHandle sock = ::socket(AF_INET, SOCK_STREAM, 0);
    if (sock == kInvalidSocket) {
        return {};
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1 ||
        ::connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        CloseSock(sock);
        return {};
    }

    const std::string req =
        "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    std::size_t sent = 0;
    while (sent < req.size()) {
#ifdef _WIN32
        const int n = ::send(sock, req.data() + sent, static_cast<int>(req.size() - sent), 0);
#else
        const int n = static_cast<int>(::send(sock, req.data() + sent, req.size() - sent, 0));
#endif
        if (n <= 0) {
            break;
        }
        sent += static_cast<std::size_t>(n);
    }

    std::string response;
    char buf[4096];
    while (true) {
#ifdef _WIN32
        const int n = ::recv(sock, buf, sizeof(buf), 0);
#else
        const int n = static_cast<int>(::recv(sock, buf, sizeof(buf), 0));
#endif
        if (n <= 0) {
            break;
        }
        response.append(buf, static_cast<std::size_t>(n));
    }

    CloseSock(sock);
    return response;
}

TEST(Phase5FaultInjectionTest, FivePercentPacketLossAdaptsBitrateAndRecoversOnPli) {
    constexpr uint32_t kWidth = 640;
    constexpr uint32_t kHeight = 360;
    constexpr uint32_t kFps = 60;
    constexpr uint32_t kInitialBitrateKbps = 12000;
    constexpr uint32_t kMinBitrateKbps = 4000;

    core::TelemetryRegistry telemetry;
    telemetry.SetCaptureMode("synthetic");
    telemetry.SetActiveEncoder("libx264");
    telemetry.SetProfileLevelId("64002a");
    telemetry.SetBitrateBounds(kInitialBitrateKbps, kMinBitrateKbps, kInitialBitrateKbps);
    telemetry.SetCurrentBitrateKbps(kInitialBitrateKbps);

    core::BitrateControllerConfig br_cfg;
    br_cfg.initial_bitrate_kbps = kInitialBitrateKbps;
    br_cfg.min_bitrate_kbps = kMinBitrateKbps;
    br_cfg.max_bitrate_kbps = kInitialBitrateKbps;
    std::mutex br_mu;
    core::BitrateController br_ctrl(br_cfg);

    fakes::SyntheticVideoCapture video_cap(/*realtime_pacing=*/true);
    Libx264AdaptiveEncoder video_enc(codec::H264Profile::kHigh);

    std::mutex pipe_mu;
    std::unique_ptr<core::PipelineCoordinator> pipeline;
    std::atomic<bool> sender_connected{false};
    std::atomic<bool> rx_connected{false};
    std::atomic<uint64_t> rx_frames{0};
    std::atomic<bool> pli_armed{false};
    std::atomic<uint64_t> frames_since_pli{0};
    std::atomic<int64_t> idr_delay_frames{-1};
    std::atomic<uint64_t> idr_after_pli{0};

    std::mutex offer_mu;
    std::condition_variable offer_cv;
    std::string offer_sdp;
    std::string offer_type;
    std::vector<std::pair<std::string, std::string>> early_tx_cands;
    std::shared_ptr<rtc::PeerConnection> rx_pc;
    std::shared_ptr<rtc::Track> rx_video_track;
    std::shared_ptr<rtc::RtcpReceivingSession> rx_rtcp;

    WebRtcTransportConfig tx_cfg;
    tx_cfg.network.rtc_port_range_begin = 50000;
    tx_cfg.network.rtc_port_range_end = 50031;
    tx_cfg.network.lan_only = true;
    tx_cfg.requested_profile = "auto";
    tx_cfg.video_bitrate_kbps = kInitialBitrateKbps;
    tx_cfg.bind_address = "127.0.0.1";
    tx_cfg.telemetry = &telemetry;

    WebRtcTransportCallbacks tx_cbs;
    tx_cbs.on_state_change = [&sender_connected](rtc::PeerConnection::State state) {
        if (state == rtc::PeerConnection::State::Connected) {
            sender_connected.store(true, std::memory_order_release);
        }
    };
    tx_cbs.on_keyframe_requested = [&]() {
        std::lock_guard<std::mutex> lock(pipe_mu);
        if (pipeline) {
            pipeline->RequestKeyframe();
        }
    };
    tx_cbs.on_rtcp_stats = [&](double rtt_ms, double loss_pct) {
        std::optional<uint32_t> next_kbps;
        {
            std::lock_guard<std::mutex> lock(br_mu);
            next_kbps = br_ctrl.Update(rtt_ms, loss_pct, core::NowUs());
        }
        if (next_kbps.has_value()) {
            std::lock_guard<std::mutex> lock(pipe_mu);
            if (pipeline) {
                pipeline->SetTargetBitrate(*next_kbps);
            }
        }
    };
    tx_cbs.on_local_description = [&](std::string sdp, std::string type) {
        {
            std::lock_guard<std::mutex> lock(offer_mu);
            offer_sdp = std::move(sdp);
            offer_type = std::move(type);
        }
        offer_cv.notify_one();
    };
    tx_cbs.on_local_candidate = [&](std::string cand, std::string mid) {
        std::lock_guard<std::mutex> lock(offer_mu);
        if (rx_pc) {
            rx_pc->addRemoteCandidate(rtc::Candidate(cand, mid));
        } else {
            early_tx_cands.emplace_back(std::move(cand), std::move(mid));
        }
    };

    auto sender = std::make_shared<WebRtcTransport>(tx_cfg, std::move(tx_cbs));
    ASSERT_TRUE(sender->StartOffer());

    std::string local_offer_sdp;
    std::string local_offer_type;
    {
        std::unique_lock<std::mutex> lock(offer_mu);
        ASSERT_TRUE(offer_cv.wait_for(lock, std::chrono::seconds(10), [&]() {
            return !offer_sdp.empty();
        }));
        local_offer_sdp = offer_sdp;
        local_offer_type = offer_type;
    }

    rtc::Configuration rx_cfg;
    rx_cfg.iceServers.clear();
    rx_cfg.enableIceTcp = false;
    rx_cfg.portRangeBegin = 50032;
    rx_cfg.portRangeEnd = 50063;
    rx_cfg.bindAddress = "127.0.0.1";
    rx_pc = std::make_shared<rtc::PeerConnection>(rx_cfg);

    rx_pc->onTrack([&](std::shared_ptr<rtc::Track> track) {
        if (track->description().type() != "video") {
            return;
        }
        rx_video_track = track;
        auto depkt = std::make_shared<rtc::H264RtpDepacketizer>(
            rtc::NalUnit::Separator::StartSequence);
        rx_rtcp = std::make_shared<rtc::RtcpReceivingSession>();
        depkt->addToChain(rx_rtcp);
        track->setMediaHandler(depkt);
        track->onFrame([&](rtc::binary data, rtc::FrameInfo /*info*/) {
            rx_frames.fetch_add(1, std::memory_order_release);
            const auto span = std::span<const uint8_t>(
                reinterpret_cast<const uint8_t*>(data.data()), data.size());
            const auto summary = codec::InspectAccessUnit(span);
            if (pli_armed.load(std::memory_order_acquire)) {
                const uint64_t n = frames_since_pli.fetch_add(1, std::memory_order_acq_rel) + 1;
                if (summary.has_idr && summary.has_sps && summary.has_pps) {
                    int64_t expected = -1;
                    idr_delay_frames.compare_exchange_strong(expected, static_cast<int64_t>(n));
                    idr_after_pli.fetch_add(1, std::memory_order_release);
                    pli_armed.store(false, std::memory_order_release);
                }
            }
        });
    });
    rx_pc->onStateChange([&rx_connected](rtc::PeerConnection::State state) {
        if (state == rtc::PeerConnection::State::Connected) {
            rx_connected.store(true, std::memory_order_release);
        }
    });
    rx_pc->onLocalCandidate([sender](rtc::Candidate cand) {
        (void)sender->AddRemoteCandidate(std::string(cand), cand.mid());
    });
    rx_pc->onLocalDescription([sender](rtc::Description desc) {
        (void)sender->SetRemoteDescription(std::string(desc), desc.typeString());
    });

    rx_pc->setRemoteDescription(rtc::Description(local_offer_sdp, local_offer_type));
    {
        std::vector<std::pair<std::string, std::string>> pending;
        {
            std::lock_guard<std::mutex> lock(offer_mu);
            pending = std::move(early_tx_cands);
        }
        for (const auto& [cand, mid] : pending) {
            rx_pc->addRemoteCandidate(rtc::Candidate(cand, mid));
        }
    }

    const auto conn_deadline = Clock::now() + std::chrono::seconds(10);
    while (Clock::now() < conn_deadline &&
           (!sender_connected.load(std::memory_order_acquire) ||
            !rx_connected.load(std::memory_order_acquire) ||
            !sender->IsVideoOpen())) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(sender_connected.load(std::memory_order_acquire));
    ASSERT_TRUE(rx_connected.load(std::memory_order_acquire));
    ASSERT_TRUE(sender->IsVideoOpen());

    core::PipelineConfig pcfg;
    pcfg.display.id = "fault-injection";
    pcfg.display.width = kWidth;
    pcfg.display.height = kHeight;
    pcfg.display.fps = kFps;
    pcfg.video_bitrate_kbps = kInitialBitrateKbps;

    core::PipelineDependencies deps;
    deps.video_capture = &video_cap;
    deps.video_encoder = &video_enc;
    deps.telemetry = &telemetry;
    deps.on_video_packet = [sender](core::EncodedPacket&& pkt) {
        (void)sender->SendVideoPacket(pkt);
    };

    {
        std::lock_guard<std::mutex> lock(pipe_mu);
        pipeline = std::make_unique<core::PipelineCoordinator>(pcfg, std::move(deps));
        ASSERT_TRUE(pipeline->Start());
    }

    const auto warmup_deadline = Clock::now() + std::chrono::seconds(5);
    while (Clock::now() < warmup_deadline && rx_frames.load(std::memory_order_acquire) < 5) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_GE(rx_frames.load(std::memory_order_acquire), 5U);

    // Inject 5% packet loss + 35 ms RTT via the transport RTCP feedback seam.
    sender->InjectRtcpStats(/*rtt_ms=*/35.0, /*packet_loss_pct=*/5.0);

    // Wait for encode thread to apply the new bitrate without stalling.
    const uint64_t frames_before_adapt = rx_frames.load(std::memory_order_acquire);
    const auto adapt_deadline = Clock::now() + std::chrono::seconds(5);
    while (Clock::now() < adapt_deadline) {
        const auto snap = telemetry.Snapshot();
        if (snap.current_bitrate_kbps < kInitialBitrateKbps &&
            rx_frames.load(std::memory_order_acquire) >= frames_before_adapt + 5) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }

    // Inject a real RTCP PLI burst and verify IDR recovery within 2 frames.
    ASSERT_TRUE(rx_video_track != nullptr);
    frames_since_pli.store(0, std::memory_order_release);
    idr_delay_frames.store(-1, std::memory_order_release);
    pli_armed.store(true, std::memory_order_release);
    ASSERT_TRUE(rx_video_track->requestKeyframe(tx_cfg.video_ssrc, false));

    const auto pli_deadline = Clock::now() + std::chrono::seconds(5);
    while (Clock::now() < pli_deadline && idr_after_pli.load(std::memory_order_acquire) == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    const auto snap = telemetry.Snapshot();
    std::cout << "[phase5 fault-injection] bitrate=" << kInitialBitrateKbps << "->"
              << snap.current_bitrate_kbps << "kbps"
              << " rtt=" << snap.rtcp_rtt_ms << "ms"
              << " loss=" << snap.rtcp_packet_loss_pct << "%"
              << " pli=" << snap.pli_count
              << " idr=" << snap.idr_count
              << " idr_delay_frames=" << idr_delay_frames.load()
              << " cap_p95=" << snap.capture_ms_p95 << "ms"
              << " enc_p95=" << snap.encode_ms_p95 << "ms"
              << " pkt_p95=" << snap.packetize_ms_p95 << "ms\n";

    EXPECT_LT(snap.current_bitrate_kbps, kInitialBitrateKbps);
    EXPECT_GE(snap.current_bitrate_kbps, kMinBitrateKbps);
    EXPECT_NEAR(snap.rtcp_rtt_ms, 35.0, 0.1);
    EXPECT_NEAR(snap.rtcp_packet_loss_pct, 5.0, 0.1);
    EXPECT_GE(snap.pli_count, 1U);
    EXPECT_GE(snap.idr_count, 2U); // Initial IDR + post-bitrate/PLI IDR
    EXPECT_GE(idr_delay_frames.load(), 1);
    EXPECT_LE(idr_delay_frames.load(), 2);
    EXPECT_GT(snap.video_frames_captured, 0U);
    EXPECT_GT(snap.video_packets_encoded, 0U);

    {
        std::lock_guard<std::mutex> lock(pipe_mu);
        if (pipeline) {
            pipeline->Stop();
            pipeline.reset();
        }
    }
    if (rx_video_track) {
        rx_video_track->resetCallbacks();
        rx_video_track->close();
        rx_video_track.reset();
    }
    if (rx_pc) {
        rx_pc->resetCallbacks();
        rx_pc->close();
        rx_pc.reset();
    }
    sender->Close();
}

TEST(Phase5FaultInjectionTest, HttpMetricsEndpointReturnsLiveAdvancingJson) {
    core::TelemetryRegistry telemetry;
    telemetry.SetActiveEncoder("libx264");
    telemetry.SetProfileLevelId("64002a");
    telemetry.SetCaptureMode("synthetic");
    telemetry.SetBitrateBounds(18000, 4000, 18000);
    telemetry.SetCurrentBitrateKbps(18000);
    telemetry.AddVideoFramesCaptured(10);
    telemetry.AddVideoPacketsEncoded(10);
    telemetry.RecordCaptureUs(800);
    telemetry.RecordEncodeUs(3200);
    telemetry.RecordPacketizeUs(400);

    SignalingServerConfig cfg;
    cfg.network.http_port = 0; // Ephemeral
    cfg.network.https_port = 0;
    cfg.network.lan_only = true;
    cfg.bind_address = "127.0.0.1";
    cfg.enable_http = true;
    cfg.enable_tls = false;
    cfg.web_dir = std::filesystem::path("web");
    cfg.telemetry = &telemetry;

    SignalingServer server(cfg);
    ASSERT_TRUE(server.Start());
    const uint16_t port = server.bound_http_port();
    ASSERT_GT(port, 0U);

    const std::string resp1 = HttpGetLoopback(port, "/metrics");
    EXPECT_NE(resp1.find("HTTP/1.1 200 OK"), std::string::npos);
    EXPECT_NE(resp1.find("Content-Type: application/json"), std::string::npos);
    EXPECT_NE(resp1.find("Cache-Control: no-store"), std::string::npos);
    EXPECT_NE(resp1.find(R"("video_frames_captured":10)"), std::string::npos);
    EXPECT_NE(resp1.find(R"("active_encoder":"libx264")"), std::string::npos);

    telemetry.AddVideoFramesCaptured(25);
    telemetry.IncrementPliCount(2);
    telemetry.SetRtcpStats(12.5, 0.25);

    const std::string resp2 = HttpGetLoopback(port, "/metrics");
    EXPECT_NE(resp2.find("HTTP/1.1 200 OK"), std::string::npos);
    EXPECT_NE(resp2.find(R"("video_frames_captured":35)"), std::string::npos);
    EXPECT_NE(resp2.find(R"("pli_count":2)"), std::string::npos);
    EXPECT_NE(resp2.find(R"("rtcp_rtt_ms":12.500)"), std::string::npos);
    EXPECT_NE(resp2.find(R"("rtcp_packet_loss_pct":0.250)"), std::string::npos);

    // Ensure /health remains unchanged and operational.
    const std::string health = HttpGetLoopback(port, "/health");
    EXPECT_NE(health.find("HTTP/1.1 200 OK"), std::string::npos);
    EXPECT_NE(health.find(R"("ok":true)"), std::string::npos);

    server.Stop();
}

} // namespace
} // namespace llgss::net
