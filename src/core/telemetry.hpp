#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

#include "core/latency_histogram.hpp"

namespace llgss::core {

/// Immutable snapshot of pipeline telemetry exported via `GET /metrics`.
struct TelemetrySnapshot {
    double capture_ms_p50 = 0.0;
    double capture_ms_p95 = 0.0;
    double capture_ms_p99 = 0.0;
    double encode_ms_p50 = 0.0;
    double encode_ms_p95 = 0.0;
    double encode_ms_p99 = 0.0;
    double packetize_ms_p50 = 0.0;
    double packetize_ms_p95 = 0.0;
    double packetize_ms_p99 = 0.0;

    uint64_t video_frames_captured = 0;
    uint64_t video_frames_dropped = 0;
    uint64_t video_packets_encoded = 0;
    uint64_t video_packets_dropped = 0;
    uint64_t video_packets_dispatched = 0;

    uint64_t audio_frames_captured = 0;
    uint64_t audio_packets_encoded = 0;
    uint64_t audio_packets_dropped = 0;
    uint64_t audio_packets_dispatched = 0;

    uint32_t current_bitrate_kbps = 0;
    uint32_t target_bitrate_kbps = 0;
    uint32_t min_bitrate_kbps = 0;
    uint32_t max_bitrate_kbps = 0;

    std::string active_encoder;
    std::string profile_level_id;
    std::string capture_mode;

    bool zero_copy_active = false;
    uint64_t zero_copy_frames = 0;
    uint64_t shm_fallback_frames = 0;

    uint64_t pli_count = 0;
    uint64_t idr_count = 0;
    uint64_t encoder_reinit_count = 0;
    uint64_t session_reconnect_count = 0;

    double rtcp_rtt_ms = 0.0;
    double rtcp_packet_loss_pct = 0.0;
};

/// Escapes a UTF-8 string for safe JSON emission without external dependencies.
[[nodiscard]] std::string EscapeJsonString(std::string_view input);

/// Serializes a `TelemetrySnapshot` to a compact, RFC 8259 valid JSON object.
[[nodiscard]] std::string SerializeTelemetryJson(const TelemetrySnapshot& snap);

/// Thread-safe, bounded-memory telemetry store.
///
/// All hot-path updates (histograms, counters, gauges, RTCP RTT/loss) are lock-free atomics.
/// Only infrequent string metadata updates (`active_encoder`, `profile_level_id`,
/// `capture_mode`) take a cold mutex.
class TelemetryRegistry {
public:
    TelemetryRegistry() noexcept = default;

    TelemetryRegistry(const TelemetryRegistry&) = delete;
    TelemetryRegistry& operator=(const TelemetryRegistry&) = delete;

    // Hot-path stage timing (wait-free).
    void RecordCaptureUs(uint64_t duration_us) noexcept { capture_hist_.RecordUs(duration_us); }
    void RecordEncodeUs(uint64_t duration_us) noexcept { encode_hist_.RecordUs(duration_us); }
    void RecordPacketizeUs(uint64_t duration_us) noexcept { packetize_hist_.RecordUs(duration_us); }

    // Hot-path video/audio counters (relaxed atomics).
    void AddVideoFramesCaptured(uint64_t n = 1) noexcept {
        video_frames_captured_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddVideoFramesDropped(uint64_t n = 1) noexcept {
        video_frames_dropped_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddVideoPacketsEncoded(uint64_t n = 1) noexcept {
        video_packets_encoded_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddVideoPacketsDropped(uint64_t n = 1) noexcept {
        video_packets_dropped_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddVideoPacketsDispatched(uint64_t n = 1) noexcept {
        video_packets_dispatched_.fetch_add(n, std::memory_order_relaxed);
    }

    void AddAudioFramesCaptured(uint64_t n = 1) noexcept {
        audio_frames_captured_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddAudioPacketsEncoded(uint64_t n = 1) noexcept {
        audio_packets_encoded_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddAudioPacketsDropped(uint64_t n = 1) noexcept {
        audio_packets_dropped_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddAudioPacketsDispatched(uint64_t n = 1) noexcept {
        audio_packets_dispatched_.fetch_add(n, std::memory_order_relaxed);
    }

    void AddZeroCopyFrames(uint64_t n = 1) noexcept {
        zero_copy_frames_.fetch_add(n, std::memory_order_relaxed);
    }
    void AddShmFallbackFrames(uint64_t n = 1) noexcept {
        shm_fallback_frames_.fetch_add(n, std::memory_order_relaxed);
    }

    void IncrementPliCount(uint64_t n = 1) noexcept {
        pli_count_.fetch_add(n, std::memory_order_relaxed);
    }
    void IncrementIdrCount(uint64_t n = 1) noexcept {
        idr_count_.fetch_add(n, std::memory_order_relaxed);
    }
    void IncrementEncoderReinitCount(uint64_t n = 1) noexcept {
        encoder_reinit_count_.fetch_add(n, std::memory_order_relaxed);
    }
    void IncrementSessionReconnectCount(uint64_t n = 1) noexcept {
        session_reconnect_count_.fetch_add(n, std::memory_order_relaxed);
    }

    // Gauges.
    void SetBitrateBounds(uint32_t target_kbps, uint32_t min_kbps, uint32_t max_kbps) noexcept {
        target_bitrate_kbps_.store(target_kbps, std::memory_order_relaxed);
        min_bitrate_kbps_.store(min_kbps, std::memory_order_relaxed);
        max_bitrate_kbps_.store(max_kbps, std::memory_order_relaxed);
    }
    void SetCurrentBitrateKbps(uint32_t kbps) noexcept {
        current_bitrate_kbps_.store(kbps, std::memory_order_relaxed);
    }
    void SetZeroCopyActive(bool active) noexcept {
        zero_copy_active_.store(active, std::memory_order_relaxed);
    }
    void SetRtcpStats(double rtt_ms, double packet_loss_pct) noexcept;

    // Cold metadata setters.
    void SetActiveEncoder(std::string_view encoder_name);
    void SetProfileLevelId(std::string_view profile_level_id);
    void SetCaptureMode(std::string_view capture_mode);

    /// Resets per-session RTCP stats without clearing cumulative counters/reconnect counts.
    void ResetRtcpStats() noexcept { SetRtcpStats(0.0, 0.0); }

    /// Clears all histograms, counters, gauges, and metadata.
    void ResetAll();

    [[nodiscard]] TelemetrySnapshot Snapshot() const;

private:
    LatencyHistogram capture_hist_;
    LatencyHistogram encode_hist_;
    LatencyHistogram packetize_hist_;

    std::atomic<uint64_t> video_frames_captured_{0};
    std::atomic<uint64_t> video_frames_dropped_{0};
    std::atomic<uint64_t> video_packets_encoded_{0};
    std::atomic<uint64_t> video_packets_dropped_{0};
    std::atomic<uint64_t> video_packets_dispatched_{0};

    std::atomic<uint64_t> audio_frames_captured_{0};
    std::atomic<uint64_t> audio_packets_encoded_{0};
    std::atomic<uint64_t> audio_packets_dropped_{0};
    std::atomic<uint64_t> audio_packets_dispatched_{0};

    std::atomic<uint32_t> current_bitrate_kbps_{0};
    std::atomic<uint32_t> target_bitrate_kbps_{0};
    std::atomic<uint32_t> min_bitrate_kbps_{0};
    std::atomic<uint32_t> max_bitrate_kbps_{0};

    std::atomic<bool> zero_copy_active_{false};
    std::atomic<uint64_t> zero_copy_frames_{0};
    std::atomic<uint64_t> shm_fallback_frames_{0};

    std::atomic<uint64_t> pli_count_{0};
    std::atomic<uint64_t> idr_count_{0};
    std::atomic<uint64_t> encoder_reinit_count_{0};
    std::atomic<uint64_t> session_reconnect_count_{0};

    // Stored as integer fixed-point values for portable lock-free atomics.
    std::atomic<uint64_t> rtcp_rtt_us_{0};
    std::atomic<uint64_t> rtcp_loss_ppm_{0}; // 1% = 10,000 ppm; 100% = 1,000,000 ppm

    mutable std::mutex meta_mutex_;
    std::string active_encoder_;
    std::string profile_level_id_;
    std::string capture_mode_;
};

} // namespace llgss::core
