#include "net/webrtc_transport.hpp"

#include <sstream>
#include <utility>
#include <vector>

#include "codec/h264_annexb.hpp"
#include "net/rtp_timestamp.hpp"
#include "net/sdp_profile.hpp"

namespace llgss::net {
namespace {

constexpr std::string_view kInputDataChannelLabel = "llgss-input";

bool IsValidVideoTrackOpen(const std::shared_ptr<rtc::Track>& track) noexcept {
    return track != nullptr && track->isOpen();
}

} // namespace

rtc::Configuration BuildRtcConfiguration(const core::NetworkConfig& net_cfg) {
    rtc::Configuration cfg;
    if (net_cfg.lan_only) {
        cfg.iceServers.clear(); // LAN only: no STUN/TURN
    }
    cfg.enableIceTcp = false;
    cfg.disableAutoNegotiation = true; // Offer explicitly once after tracks + DataChannel are added
    cfg.portRangeBegin = net_cfg.rtc_port_range_begin;
    cfg.portRangeEnd = net_cfg.rtc_port_range_end;
    return cfg;
}

std::optional<std::string> ExtractCandidateAddress(std::string_view candidate_sdp) {
    if (candidate_sdp.rfind("a=", 0) == 0) {
        candidate_sdp.remove_prefix(2);
    }
    if (candidate_sdp.rfind("candidate:", 0) == 0) {
        candidate_sdp.remove_prefix(10);
    }

    // Format: <foundation> <component> <protocol> <priority> <ip> <port> typ <type> ...
    std::istringstream iss{std::string(candidate_sdp)};
    std::string foundation, component, protocol, priority, address, port;
    if (!(iss >> foundation >> component >> protocol >> priority >> address >> port)) {
        return std::nullopt;
    }
    if (address.empty()) {
        return std::nullopt;
    }
    return address;
}

bool IsAllowedIceCandidate(std::string_view candidate_sdp, bool lan_only) {
    if (!lan_only) {
        return true;
    }
    const auto addr = ExtractCandidateAddress(candidate_sdp);
    if (!addr.has_value()) {
        return false;
    }
    return core::IsAllowedPeerIpv4(*addr, true);
}

WebRtcTransport::WebRtcTransport(WebRtcTransportConfig config, WebRtcTransportCallbacks callbacks)
    : config_(std::move(config)),
      rtc_config_(BuildRtcConfiguration(config_.network)),
      cb_guard_(std::make_shared<CallbackGuard>()) {
    if (!config_.bind_address.empty() && config_.bind_address != "0.0.0.0") {
        rtc_config_.bindAddress = config_.bind_address;
    }
    const auto normalized = NormalizeProfileOption(config_.requested_profile).value_or("auto");
    config_.requested_profile = normalized;
    const auto advertised = AdvertisedH264Profiles(config_.requested_profile);
    negotiated_profile_ = advertised.front();
    negotiated_pt_.store(config_.video_payload_type, std::memory_order_release);
    cb_guard_->callbacks = std::move(callbacks);
}

WebRtcTransport::~WebRtcTransport() {
    Close();
}

bool WebRtcTransport::StartOffer() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (pc_ != nullptr || closed_.load(std::memory_order_acquire)) {
        return false;
    }

    try {
        auto pc = std::make_shared<rtc::PeerConnection>(rtc_config_);
        auto guard = cb_guard_;

        pc->onLocalDescription([guard](rtc::Description desc) {
            if (!guard->alive.load(std::memory_order_acquire)) {
                return;
            }
            std::function<void(std::string, std::string)> cb;
            {
                std::lock_guard<std::mutex> cblock(guard->mutex);
                cb = guard->callbacks.on_local_description;
            }
            if (cb) {
                cb(std::string(desc), desc.typeString());
            }
        });

        pc->onLocalCandidate([guard](rtc::Candidate cand) {
            if (!guard->alive.load(std::memory_order_acquire)) {
                return;
            }
            std::function<void(std::string, std::string)> cb;
            {
                std::lock_guard<std::mutex> cblock(guard->mutex);
                cb = guard->callbacks.on_local_candidate;
            }
            if (cb) {
                cb(std::string(cand), cand.mid());
            }
        });

        pc->onStateChange([guard](rtc::PeerConnection::State state) {
            if (!guard->alive.load(std::memory_order_acquire)) {
                return;
            }
            std::function<void(rtc::PeerConnection::State)> cb;
            {
                std::lock_guard<std::mutex> cblock(guard->mutex);
                cb = guard->callbacks.on_state_change;
            }
            if (cb) {
                cb(state);
            }
        });

        pc->onIceStateChange([guard](rtc::PeerConnection::IceState state) {
            if (!guard->alive.load(std::memory_order_acquire)) {
                return;
            }
            std::function<void(rtc::PeerConnection::IceState)> cb;
            {
                std::lock_guard<std::mutex> cblock(guard->mutex);
                cb = guard->callbacks.on_ice_state_change;
            }
            if (cb) {
                cb(state);
            }
        });

        // Video track: H.264 90 kHz with ordered fallback profiles (64002a -> 4d002a -> 42e02a).
        const auto profiles = AdvertisedH264Profiles(config_.requested_profile);
        rtc::Description::Video video_desc("video", rtc::Description::Direction::SendOnly);
        for (std::size_t i = 0; i < profiles.size(); ++i) {
            const int pt = static_cast<int>(config_.video_payload_type) + static_cast<int>(i * 2);
            video_desc.addH264Codec(pt, BuildH264Fmtp(profiles[i]));
        }
        video_desc.addSSRC(config_.video_ssrc, "llgss-video");
        video_desc.setBitrate(static_cast<int>(config_.video_bitrate_kbps));
        auto video_track = pc->addTrack(video_desc);

        auto video_rtp_cfg = std::make_shared<rtc::RtpPacketizationConfig>(
            config_.video_ssrc,
            "llgss-video",
            config_.video_payload_type,
            rtc::H264RtpPacketizer::ClockRate);
        auto h264_packetizer = std::make_shared<rtc::H264RtpPacketizer>(
            rtc::NalUnit::Separator::StartSequence, video_rtp_cfg);
        auto video_sr = std::make_shared<rtc::RtcpSrReporter>(video_rtp_cfg);
        h264_packetizer->addToChain(video_sr);
        h264_packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>());
        video_track->setMediaHandler(h264_packetizer);
        video_track->chainMediaHandler(std::make_shared<rtc::PliHandler>([guard]() {
            if (!guard->alive.load(std::memory_order_acquire)) {
                return;
            }
            guard->keyframe_requests.fetch_add(1, std::memory_order_relaxed);
            std::function<void()> cb;
            {
                std::lock_guard<std::mutex> cblock(guard->mutex);
                cb = guard->callbacks.on_keyframe_requested;
            }
            if (cb) {
                cb();
            }
        }));

        // Audio track: Opus 48 kHz stereo.
        rtc::Description::Audio audio_desc("audio", rtc::Description::Direction::SendOnly);
        audio_desc.addOpusCodec(static_cast<int>(config_.audio_payload_type));
        audio_desc.addSSRC(config_.audio_ssrc, "llgss-audio");
        auto audio_track = pc->addTrack(audio_desc);

        auto audio_rtp_cfg = std::make_shared<rtc::RtpPacketizationConfig>(
            config_.audio_ssrc,
            "llgss-audio",
            config_.audio_payload_type,
            rtc::OpusRtpPacketizer::DefaultClockRate);
        auto opus_packetizer = std::make_shared<rtc::OpusRtpPacketizer>(audio_rtp_cfg);
        auto audio_sr = std::make_shared<rtc::RtcpSrReporter>(audio_rtp_cfg);
        opus_packetizer->addToChain(audio_sr);
        opus_packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>());
        audio_track->setMediaHandler(opus_packetizer);

        // Reserved v2 input DataChannel (unordered, unreliable, maxRetransmits = 0).
        std::shared_ptr<rtc::DataChannel> input_dc;
        if (config_.create_input_datachannel) {
            rtc::DataChannelInit dc_init;
            dc_init.reliability.unordered = true;
            dc_init.reliability.maxRetransmits = 0U;
            input_dc = pc->createDataChannel(std::string(kInputDataChannelLabel), dc_init);
            std::function<void(std::shared_ptr<rtc::DataChannel>)> dc_cb;
            {
                std::lock_guard<std::mutex> cblock(guard->mutex);
                dc_cb = guard->callbacks.on_input_data_channel;
            }
            if (dc_cb && input_dc) {
                dc_cb(input_dc);
            }
        }

        pc_ = std::move(pc);
        video_rtp_cfg_ = std::move(video_rtp_cfg);
        audio_rtp_cfg_ = std::move(audio_rtp_cfg);
        video_track_ = std::move(video_track);
        audio_track_ = std::move(audio_track);
        input_dc_ = std::move(input_dc);

        pc_->setLocalDescription();
        return true;
    } catch (...) {
        return false;
    }
}

bool WebRtcTransport::SetRemoteDescription(std::string_view sdp, std::string_view type) {
    if (sdp.empty() || type.empty()) {
        return false;
    }

    std::shared_ptr<rtc::PeerConnection> pc;
    std::string selected_profile;
    int selected_pt = -1;
    std::shared_ptr<CallbackGuard> guard;

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!pc_ || closed_.load(std::memory_order_acquire)) {
            return false;
        }
        pc = pc_;
        guard = cb_guard_;

        if (auto codec = ExtractNegotiatedH264Codec(sdp)) {
            negotiated_profile_ = codec->profile_level_id;
            negotiated_pt_.store(codec->payload_type, std::memory_order_release);
            if (video_rtp_cfg_) {
                video_rtp_cfg_->payloadType = static_cast<uint8_t>(codec->payload_type);
            }
            selected_profile = codec->profile_level_id;
            selected_pt = codec->payload_type;
        }
    }

    try {
        rtc::Description remote{std::string(sdp), std::string(type)};
        pc->setRemoteDescription(remote);
    } catch (...) {
        return false;
    }

    if (!selected_profile.empty() && guard->alive.load(std::memory_order_acquire)) {
        std::function<void(std::string, int)> cb;
        {
            std::lock_guard<std::mutex> cblock(guard->mutex);
            cb = guard->callbacks.on_negotiated_profile;
        }
        if (cb) {
            cb(selected_profile, selected_pt);
        }
    }
    return true;
}

bool WebRtcTransport::AddRemoteCandidate(std::string_view candidate, std::string_view mid) {
    if (candidate.empty()) {
        return false;
    }

    if (!IsAllowedIceCandidate(candidate, config_.network.lan_only)) {
        rejected_candidates_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    std::shared_ptr<rtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!pc_ || closed_.load(std::memory_order_acquire)) {
            return false;
        }
        pc = pc_;
    }

    try {
        pc->addRemoteCandidate(rtc::Candidate(std::string(candidate), std::string(mid)));
        return true;
    } catch (...) {
        return false;
    }
}

bool WebRtcTransport::SendVideoPacket(const core::EncodedPacket& pkt) {
    if (pkt.annexb_data.empty()) {
        return false;
    }

    std::shared_ptr<rtc::Track> track;
    std::string expected_profile;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (closed_.load(std::memory_order_acquire) || !IsValidVideoTrackOpen(video_track_)) {
            return false;
        }
        track = video_track_;
        expected_profile = negotiated_profile_;
    }

    // Re-check emitted SPS nal[1..3] against negotiated SDP profile-level-id.
    const auto summary = codec::InspectAccessUnit(pkt.annexb_data);
    if (summary.has_sps && summary.sps_profile_level.valid && !expected_profile.empty()) {
        sps_profile_checks_.fetch_add(1, std::memory_order_relaxed);
        if (!summary.sps_profile_level.MatchesProfileLevelId(expected_profile)) {
            sps_profile_mismatches_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    const uint32_t rtp_ts = VideoPtsUsToRtpTimestamp(pkt.pts_us);
    rtc::FrameInfo info(rtp_ts);
    info.isKeyFrame = pkt.is_keyframe;

    try {
        track->sendFrame(reinterpret_cast<const rtc::byte*>(pkt.annexb_data.data()),
                         pkt.annexb_data.size(),
                         std::move(info));
        video_packets_sent_.fetch_add(1, std::memory_order_relaxed);
        return true;
    } catch (...) {
        return false;
    }
}

bool WebRtcTransport::SendAudioPacket(const core::EncodedAudioPacket& pkt) {
    if (pkt.data.empty()) {
        return false;
    }

    std::shared_ptr<rtc::Track> track;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (closed_.load(std::memory_order_acquire) || !IsValidVideoTrackOpen(audio_track_)) {
            return false;
        }
        track = audio_track_;
    }

    const uint32_t rtp_ts = AudioPtsUsToRtpTimestamp(pkt.pts_us);
    rtc::FrameInfo info(rtp_ts);

    try {
        track->sendFrame(reinterpret_cast<const rtc::byte*>(pkt.data.data()),
                         pkt.data.size(),
                         std::move(info));
        audio_packets_sent_.fetch_add(1, std::memory_order_relaxed);
        return true;
    } catch (...) {
        return false;
    }
}

void WebRtcTransport::Close() noexcept {
    if (closed_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    cb_guard_->alive.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> cblock(cb_guard_->mutex);
        cb_guard_->callbacks = {};
    }

    std::shared_ptr<rtc::PeerConnection> pc;
    std::shared_ptr<rtc::Track> video_track;
    std::shared_ptr<rtc::Track> audio_track;
    std::shared_ptr<rtc::DataChannel> input_dc;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        pc = std::move(pc_);
        video_track = std::move(video_track_);
        audio_track = std::move(audio_track_);
        input_dc = std::move(input_dc_);
        video_rtp_cfg_.reset();
        audio_rtp_cfg_.reset();
    }

    try {
        if (input_dc) {
            input_dc->resetCallbacks();
            input_dc->close();
        }
        if (video_track) {
            video_track->resetCallbacks();
            video_track->close();
        }
        if (audio_track) {
            audio_track->resetCallbacks();
            audio_track->close();
        }
        if (pc) {
            pc->resetCallbacks();
            pc->close();
        }
    } catch (...) {
    }
}

bool WebRtcTransport::IsOpen() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return pc_ != nullptr && pc_->state() == rtc::PeerConnection::State::Connected;
}

bool WebRtcTransport::IsVideoOpen() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return IsValidVideoTrackOpen(video_track_);
}

bool WebRtcTransport::IsAudioOpen() const noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return IsValidVideoTrackOpen(audio_track_);
}

std::string WebRtcTransport::negotiated_profile_level_id() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return negotiated_profile_;
}

int WebRtcTransport::negotiated_payload_type() const noexcept {
    return negotiated_pt_.load(std::memory_order_acquire);
}

std::shared_ptr<rtc::DataChannel> WebRtcTransport::input_data_channel() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return input_dc_;
}

WebRtcTransportStats WebRtcTransport::Stats() const noexcept {
    return WebRtcTransportStats{
        .video_packets_sent = video_packets_sent_.load(std::memory_order_acquire),
        .audio_packets_sent = audio_packets_sent_.load(std::memory_order_acquire),
        .keyframe_requests = cb_guard_->keyframe_requests.load(std::memory_order_acquire),
        .rejected_candidates = rejected_candidates_.load(std::memory_order_acquire),
        .sps_profile_checks = sps_profile_checks_.load(std::memory_order_acquire),
        .sps_profile_mismatches = sps_profile_mismatches_.load(std::memory_order_acquire),
    };
}

} // namespace llgss::net
