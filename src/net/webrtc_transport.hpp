#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <rtc/rtc.hpp>

#include "core/audio_types.hpp"
#include "core/network_config.hpp"
#include "core/telemetry.hpp"
#include "core/video_types.hpp"

namespace llgss::net {

/// Builds a `libdatachannel` `rtc::Configuration` strictly wired to `NetworkConfig`
/// (`portRangeBegin` / `portRangeEnd`, LAN-only disables external ICE servers).
[[nodiscard]] rtc::Configuration BuildRtcConfiguration(const core::NetworkConfig& net_cfg);

/// Extracts the connection address (field 4) from an SDP ICE candidate line
/// (with or without leading `a=` or `candidate:` prefix).
[[nodiscard]] std::optional<std::string> ExtractCandidateAddress(std::string_view candidate_sdp);

/// Validates whether a remote ICE candidate is permitted under `lan_only`.
/// When `lan_only == true`, only RFC1918 and loopback IPv4 addresses are allowed.
[[nodiscard]] bool IsAllowedIceCandidate(std::string_view candidate_sdp, bool lan_only = true);

struct WebRtcTransportConfig {
    core::NetworkConfig network{};
    std::string requested_profile = "auto"; // "auto", "64002a", "4d002a", "42e02a", "42e028"
    uint32_t video_bitrate_kbps = 18000;
    rtc::SSRC video_ssrc = 1;
    rtc::SSRC audio_ssrc = 2;
    uint8_t video_payload_type = 96;
    uint8_t audio_payload_type = 111;
    bool create_input_datachannel = true; // Reserved v2 unordered/unreliable DataChannel hook
    std::string bind_address;             // Optional ICE bindAddress (e.g. "127.0.0.1" for loopback)
    core::TelemetryRegistry* telemetry = nullptr; // Optional non-owning telemetry sink
};

struct WebRtcTransportCallbacks {
    std::function<void(std::string sdp, std::string type)> on_local_description;
    std::function<void(std::string candidate, std::string mid)> on_local_candidate;
    std::function<void(rtc::PeerConnection::State state)> on_state_change;
    std::function<void(rtc::PeerConnection::IceState state)> on_ice_state_change;
    std::function<void()> on_keyframe_requested;
    std::function<void(double rtt_ms, double packet_loss_pct)> on_rtcp_stats;
    std::function<void(std::string profile_level_id, int payload_type)> on_negotiated_profile;
    std::function<void(std::shared_ptr<rtc::DataChannel> channel)> on_input_data_channel;
};

struct WebRtcTransportStats {
    uint64_t video_packets_sent = 0;
    uint64_t audio_packets_sent = 0;
    uint64_t keyframe_requests = 0;
    uint64_t rejected_candidates = 0;
    uint64_t sps_profile_checks = 0;
    uint64_t sps_profile_mismatches = 0;
    uint64_t rtcp_reports_received = 0;
    double rtcp_rtt_ms = 0.0;
    double rtcp_packet_loss_pct = 0.0;
};

/// Platform-agnostic WebRTC sender transport built on `libdatachannel` v0.25.0.
///
/// Features:
/// - Wires `rtc::Configuration::portRangeBegin`/`portRangeEnd` to `NetworkConfig` (`50000-50031`).
/// - Rejects non-LAN remote ICE candidates when `lan_only == true`.
/// - H.264 90 kHz RTP packetizer (`Separator::StartSequence`) with multi-profile SDP fallback.
/// - Opus 48 kHz stereo RTP packetizer.
/// - RTCP SR, NACK responder, and PLI/FIR handler wired to `on_keyframe_requested`.
/// - Reserved unordered/unreliable (`maxRetransmits = 0`) DataChannel hook for v2 input.
/// - SPS `nal[1..3]` validation against negotiated SDP `profile-level-id`.
class WebRtcTransport {
public:
    WebRtcTransport(WebRtcTransportConfig config, WebRtcTransportCallbacks callbacks = {});
    ~WebRtcTransport();

    WebRtcTransport(const WebRtcTransport&) = delete;
    WebRtcTransport& operator=(const WebRtcTransport&) = delete;

    /// Creates peer connection, media tracks, reserved DataChannel, and triggers SDP offer.
    [[nodiscard]] bool StartOffer();

    /// Applies the remote SDP answer (or offer) and extracts the negotiated H.264 profile.
    [[nodiscard]] bool SetRemoteDescription(std::string_view sdp, std::string_view type);

    /// Adds a remote trickle ICE candidate, rejecting non-LAN addresses when `lan_only == true`.
    [[nodiscard]] bool AddRemoteCandidate(std::string_view candidate, std::string_view mid);

    /// Packetizes and sends an H.264 Annex-B access unit (90 kHz RTP timestamp from `pts_us`).
    [[nodiscard]] bool SendVideoPacket(const core::EncodedPacket& pkt);

    /// Packetizes and sends an Opus audio frame (48 kHz RTP timestamp from `pts_us`).
    [[nodiscard]] bool SendAudioPacket(const core::EncodedAudioPacket& pkt);

    /// Injectable seam for deterministic RTCP RTT / packet-loss fault-injection tests.
    /// Updates transport stats, telemetry (if wired), and invokes `on_rtcp_stats`.
    void InjectRtcpStats(double rtt_ms, double packet_loss_pct);

    /// Idempotent, race-free teardown of callbacks, tracks, DataChannel, and PeerConnection.
    void Close() noexcept;

    [[nodiscard]] bool IsOpen() const noexcept;
    [[nodiscard]] bool IsVideoOpen() const noexcept;
    [[nodiscard]] bool IsAudioOpen() const noexcept;
    [[nodiscard]] std::string negotiated_profile_level_id() const;
    [[nodiscard]] int negotiated_payload_type() const noexcept;
    [[nodiscard]] std::shared_ptr<rtc::DataChannel> input_data_channel() const;
    [[nodiscard]] WebRtcTransportStats Stats() const noexcept;
    [[nodiscard]] const rtc::Configuration& rtc_config() const noexcept { return rtc_config_; }

private:
    struct CallbackGuard {
        std::mutex mutex;
        std::atomic<bool> alive{true};
        WebRtcTransportCallbacks callbacks;
        core::TelemetryRegistry* telemetry = nullptr;
        std::atomic<uint64_t> keyframe_requests{0};
        std::atomic<uint64_t> rtcp_reports_received{0};
        std::atomic<uint64_t> last_rtcp_rtt_us{0};
        std::atomic<uint64_t> last_rtcp_loss_ppm{0};
        std::atomic<uint64_t> last_rtcp_report_us{0};
    };

    WebRtcTransportConfig config_;
    rtc::Configuration rtc_config_;
    std::shared_ptr<CallbackGuard> cb_guard_;

    mutable std::mutex state_mutex_;
    std::shared_ptr<rtc::PeerConnection> pc_;
    std::shared_ptr<rtc::RtpPacketizationConfig> video_rtp_cfg_;
    std::shared_ptr<rtc::RtpPacketizationConfig> audio_rtp_cfg_;
    std::shared_ptr<rtc::Track> video_track_;
    std::shared_ptr<rtc::Track> audio_track_;
    std::shared_ptr<rtc::DataChannel> input_dc_;
    std::string negotiated_profile_;
    std::atomic<int> negotiated_pt_{96};
    std::atomic<bool> closed_{false};

    std::atomic<uint64_t> video_packets_sent_{0};
    std::atomic<uint64_t> audio_packets_sent_{0};
    std::atomic<uint64_t> rejected_candidates_{0};
    std::atomic<uint64_t> sps_profile_checks_{0};
    std::atomic<uint64_t> sps_profile_mismatches_{0};
    std::atomic<uint64_t> last_rtt_poll_us_{0};
};

} // namespace llgss::net
