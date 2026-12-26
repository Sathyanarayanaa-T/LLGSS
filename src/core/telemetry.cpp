#include "core/telemetry.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>

namespace llgss::core {
namespace {

double SafeFinite(double v) noexcept {
    return std::isfinite(v) ? v : 0.0;
}

constexpr double kPpmScale = 10'000.0; // 1.0% = 10,000 ppm

} // namespace

std::string EscapeJsonString(std::string_view input) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(input.size());
    for (unsigned char ch : input) {
        switch (ch) {
        case '"':
            out.append("\\\"");
            break;
        case '\\':
            out.append("\\\\");
            break;
        case '\b':
            out.append("\\b");
            break;
        case '\f':
            out.append("\\f");
            break;
        case '\n':
            out.append("\\n");
            break;
        case '\r':
            out.append("\\r");
            break;
        case '\t':
            out.append("\\t");
            break;
        default:
            if (ch < 0x20U) {
                std::array<char, 6> esc{{'\\', 'u', '0', '0', kHex[(ch >> 4U) & 0x0FU], kHex[ch & 0x0FU]}};
                out.append(esc.data(), esc.size());
            } else {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    return out;
}

std::string SerializeTelemetryJson(const TelemetrySnapshot& snap) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::fixed << std::setprecision(3);

    oss << '{'
        << "\"capture_ms_p50\":" << SafeFinite(snap.capture_ms_p50)
        << ",\"capture_ms_p95\":" << SafeFinite(snap.capture_ms_p95)
        << ",\"capture_ms_p99\":" << SafeFinite(snap.capture_ms_p99)
        << ",\"encode_ms_p50\":" << SafeFinite(snap.encode_ms_p50)
        << ",\"encode_ms_p95\":" << SafeFinite(snap.encode_ms_p95)
        << ",\"encode_ms_p99\":" << SafeFinite(snap.encode_ms_p99)
        << ",\"packetize_ms_p50\":" << SafeFinite(snap.packetize_ms_p50)
        << ",\"packetize_ms_p95\":" << SafeFinite(snap.packetize_ms_p95)
        << ",\"packetize_ms_p99\":" << SafeFinite(snap.packetize_ms_p99)
        << ",\"video_frames_captured\":" << snap.video_frames_captured
        << ",\"video_frames_dropped\":" << snap.video_frames_dropped
        << ",\"video_packets_encoded\":" << snap.video_packets_encoded
        << ",\"video_packets_dropped\":" << snap.video_packets_dropped
        << ",\"video_packets_dispatched\":" << snap.video_packets_dispatched
        << ",\"audio_frames_captured\":" << snap.audio_frames_captured
        << ",\"audio_packets_encoded\":" << snap.audio_packets_encoded
        << ",\"audio_packets_dropped\":" << snap.audio_packets_dropped
        << ",\"audio_packets_dispatched\":" << snap.audio_packets_dispatched
        << ",\"current_bitrate_kbps\":" << snap.current_bitrate_kbps
        << ",\"target_bitrate_kbps\":" << snap.target_bitrate_kbps
        << ",\"min_bitrate_kbps\":" << snap.min_bitrate_kbps
        << ",\"max_bitrate_kbps\":" << snap.max_bitrate_kbps
        << ",\"active_encoder\":\"" << EscapeJsonString(snap.active_encoder) << '"'
        << ",\"profile_level_id\":\"" << EscapeJsonString(snap.profile_level_id) << '"'
        << ",\"capture_mode\":\"" << EscapeJsonString(snap.capture_mode) << '"'
        << ",\"zero_copy_active\":" << (snap.zero_copy_active ? "true" : "false")
        << ",\"zero_copy_frames\":" << snap.zero_copy_frames
        << ",\"shm_fallback_frames\":" << snap.shm_fallback_frames
        << ",\"pli_count\":" << snap.pli_count
        << ",\"idr_count\":" << snap.idr_count
        << ",\"encoder_reinit_count\":" << snap.encoder_reinit_count
        << ",\"session_reconnect_count\":" << snap.session_reconnect_count
        << ",\"rtcp_rtt_ms\":" << SafeFinite(snap.rtcp_rtt_ms)
        << ",\"rtcp_packet_loss_pct\":" << SafeFinite(snap.rtcp_packet_loss_pct)
        << '}';
    return oss.str();
}

void TelemetryRegistry::SetRtcpStats(double rtt_ms, double packet_loss_pct) noexcept {
    const double clean_rtt = std::isfinite(rtt_ms) ? std::max(0.0, rtt_ms) : 0.0;
    const double clean_loss = std::isfinite(packet_loss_pct)
                                  ? std::clamp(packet_loss_pct, 0.0, 100.0)
                                  : 0.0;
    const double clamped_rtt = std::min(clean_rtt, 1.0e7);
    rtcp_rtt_us_.store(static_cast<uint64_t>(std::llround(clamped_rtt * 1000.0)),
                       std::memory_order_relaxed);
    rtcp_loss_ppm_.store(static_cast<uint64_t>(std::llround(clean_loss * kPpmScale)),
                         std::memory_order_relaxed);
}

void TelemetryRegistry::SetActiveEncoder(std::string_view encoder_name) {
    std::lock_guard<std::mutex> lock(meta_mutex_);
    active_encoder_.assign(encoder_name);
}

void TelemetryRegistry::SetProfileLevelId(std::string_view profile_level_id) {
    std::lock_guard<std::mutex> lock(meta_mutex_);
    profile_level_id_.assign(profile_level_id);
}

void TelemetryRegistry::SetCaptureMode(std::string_view capture_mode) {
    std::lock_guard<std::mutex> lock(meta_mutex_);
    capture_mode_.assign(capture_mode);
}

void TelemetryRegistry::ResetAll() {
    capture_hist_.Reset();
    encode_hist_.Reset();
    packetize_hist_.Reset();

    video_frames_captured_.store(0, std::memory_order_relaxed);
    video_frames_dropped_.store(0, std::memory_order_relaxed);
    video_packets_encoded_.store(0, std::memory_order_relaxed);
    video_packets_dropped_.store(0, std::memory_order_relaxed);
    video_packets_dispatched_.store(0, std::memory_order_relaxed);
    audio_frames_captured_.store(0, std::memory_order_relaxed);
    audio_packets_encoded_.store(0, std::memory_order_relaxed);
    audio_packets_dropped_.store(0, std::memory_order_relaxed);
    audio_packets_dispatched_.store(0, std::memory_order_relaxed);

    current_bitrate_kbps_.store(0, std::memory_order_relaxed);
    target_bitrate_kbps_.store(0, std::memory_order_relaxed);
    min_bitrate_kbps_.store(0, std::memory_order_relaxed);
    max_bitrate_kbps_.store(0, std::memory_order_relaxed);

    zero_copy_active_.store(false, std::memory_order_relaxed);
    zero_copy_frames_.store(0, std::memory_order_relaxed);
    shm_fallback_frames_.store(0, std::memory_order_relaxed);

    pli_count_.store(0, std::memory_order_relaxed);
    idr_count_.store(0, std::memory_order_relaxed);
    encoder_reinit_count_.store(0, std::memory_order_relaxed);
    session_reconnect_count_.store(0, std::memory_order_relaxed);

    rtcp_rtt_us_.store(0, std::memory_order_relaxed);
    rtcp_loss_ppm_.store(0, std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(meta_mutex_);
    active_encoder_.clear();
    profile_level_id_.clear();
    capture_mode_.clear();
}

TelemetrySnapshot TelemetryRegistry::Snapshot() const {
    const LatencyPercentiles cap = capture_hist_.Snapshot();
    const LatencyPercentiles enc = encode_hist_.Snapshot();
    const LatencyPercentiles pkt = packetize_hist_.Snapshot();

    TelemetrySnapshot snap{};
    snap.capture_ms_p50 = cap.p50_ms;
    snap.capture_ms_p95 = cap.p95_ms;
    snap.capture_ms_p99 = cap.p99_ms;
    snap.encode_ms_p50 = enc.p50_ms;
    snap.encode_ms_p95 = enc.p95_ms;
    snap.encode_ms_p99 = enc.p99_ms;
    snap.packetize_ms_p50 = pkt.p50_ms;
    snap.packetize_ms_p95 = pkt.p95_ms;
    snap.packetize_ms_p99 = pkt.p99_ms;

    snap.video_frames_captured = video_frames_captured_.load(std::memory_order_relaxed);
    snap.video_frames_dropped = video_frames_dropped_.load(std::memory_order_relaxed);
    snap.video_packets_encoded = video_packets_encoded_.load(std::memory_order_relaxed);
    snap.video_packets_dropped = video_packets_dropped_.load(std::memory_order_relaxed);
    snap.video_packets_dispatched = video_packets_dispatched_.load(std::memory_order_relaxed);

    snap.audio_frames_captured = audio_frames_captured_.load(std::memory_order_relaxed);
    snap.audio_packets_encoded = audio_packets_encoded_.load(std::memory_order_relaxed);
    snap.audio_packets_dropped = audio_packets_dropped_.load(std::memory_order_relaxed);
    snap.audio_packets_dispatched = audio_packets_dispatched_.load(std::memory_order_relaxed);

    snap.current_bitrate_kbps = current_bitrate_kbps_.load(std::memory_order_relaxed);
    snap.target_bitrate_kbps = target_bitrate_kbps_.load(std::memory_order_relaxed);
    snap.min_bitrate_kbps = min_bitrate_kbps_.load(std::memory_order_relaxed);
    snap.max_bitrate_kbps = max_bitrate_kbps_.load(std::memory_order_relaxed);

    snap.zero_copy_active = zero_copy_active_.load(std::memory_order_relaxed);
    snap.zero_copy_frames = zero_copy_frames_.load(std::memory_order_relaxed);
    snap.shm_fallback_frames = shm_fallback_frames_.load(std::memory_order_relaxed);

    snap.pli_count = pli_count_.load(std::memory_order_relaxed);
    snap.idr_count = idr_count_.load(std::memory_order_relaxed);
    snap.encoder_reinit_count = encoder_reinit_count_.load(std::memory_order_relaxed);
    snap.session_reconnect_count = session_reconnect_count_.load(std::memory_order_relaxed);

    snap.rtcp_rtt_ms = static_cast<double>(rtcp_rtt_us_.load(std::memory_order_relaxed)) / 1000.0;
    snap.rtcp_packet_loss_pct =
        static_cast<double>(rtcp_loss_ppm_.load(std::memory_order_relaxed)) / kPpmScale;

    {
        std::lock_guard<std::mutex> lock(meta_mutex_);
        snap.active_encoder = active_encoder_;
        snap.profile_level_id = profile_level_id_;
        snap.capture_mode = capture_mode_;
    }

    return snap;
}

} // namespace llgss::core
