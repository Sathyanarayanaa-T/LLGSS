#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>

#include "core/audio_types.hpp"
#include "core/spsc_ring_buffer.hpp"
#include "core/telemetry.hpp"
#include "core/video_types.hpp"

namespace llgss::core {

struct PipelineConfig {
    DisplayTarget display{};
    AudioFormat audio{};
    uint32_t video_bitrate_kbps = 15000;
    uint32_t audio_bitrate_kbps = 128;
    uint32_t capture_timeout_ms = 50;
    uint32_t encoder_max_consecutive_failures = 3;
    uint32_t encoder_reinit_base_backoff_ms = 100;
    uint32_t encoder_reinit_max_backoff_ms = 2000;
};

struct PipelineStatsSnapshot {
    uint64_t video_frames_captured = 0;
    uint64_t video_frames_dropped = 0;
    uint64_t video_packets_encoded = 0;
    uint64_t video_packets_dropped = 0;
    uint64_t video_packets_dispatched = 0;
    uint64_t audio_frames_captured = 0;
    uint64_t audio_packets_encoded = 0;
    uint64_t audio_packets_dropped = 0;
    uint64_t audio_packets_dispatched = 0;
    uint64_t keyframes_requested = 0;
    uint64_t encoder_reinit_count = 0;
};

struct PipelineDependencies {
    IVideoCapture* video_capture = nullptr;   // Required (non-owning)
    IVideoEncoder* video_encoder = nullptr;   // Required (non-owning)
    IAudioCapture* audio_capture = nullptr;   // Optional (must pair with audio_encoder)
    IAudioEncoder* audio_encoder = nullptr;   // Optional (must pair with audio_capture)
    TelemetryRegistry* telemetry = nullptr;   // Optional (non-owning, lock-free updates)

    // Network/transport dispatch seams (invoked exclusively on Thread 4).
    std::function<void(EncodedPacket&&)> on_video_packet;
    std::function<void(EncodedAudioPacket&&)> on_audio_packet;
};

/// Orchestrates the HLD 4-thread streaming pipeline using lock-free SPSC queues
/// (capacity = 2, drop-oldest) and cooperative std::stop_token shutdown:
///   1. Video Capture Thread  -> video_capture_queue_
///   2. Video Encode Thread   -> video_packet_queue_
///   3. Audio Thread          -> audio_packet_queue_
///   4. Network Dispatch Seam -> invokes on_video_packet / on_audio_packet
class PipelineCoordinator {
public:
    static constexpr std::size_t kQueueCapacity = 2;
    // Small burst headroom for 10 ms Opus packets when PipeWire delivers 1024-4096 sample quanta
    // (SpscRingBuffer max capacity is 14 for packed 64-bit lock-free state).
    static constexpr std::size_t kAudioQueueCapacity = 12;

    PipelineCoordinator(PipelineConfig config, PipelineDependencies deps);
    ~PipelineCoordinator();

    PipelineCoordinator(const PipelineCoordinator&) = delete;
    PipelineCoordinator& operator=(const PipelineCoordinator&) = delete;
    PipelineCoordinator(PipelineCoordinator&&) = delete;
    PipelineCoordinator& operator=(PipelineCoordinator&&) = delete;

    /// Initializes dependencies, clears queues, and launches all 4 pipeline threads.
    /// Returns false if already running, required dependencies are missing, or init fails.
    [[nodiscard]] bool Start();

    /// Cooperatively stops all 4 threads, unblocks captures, and joins cleanly.
    /// Safe to call multiple times or from the destructor; allows subsequent Start().
    void Stop();

    /// Thread-safe PLI/FIR hook; forwards RequestKeyframe() on the video encode thread.
    void RequestKeyframe() noexcept;

    /// Thread-safe adaptive bitrate hook; applies SetBitrate() on the video encode thread.
    void SetTargetBitrate(uint32_t bitrate_kbps) noexcept;

    [[nodiscard]] bool IsRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    [[nodiscard]] PipelineStatsSnapshot Stats() const noexcept;

private:
    class WakeSignal {
    public:
        void Notify();
        [[nodiscard]] uint64_t CurrentEpoch() const;
        void Wait(std::stop_token st, uint64_t& last_epoch);
        void Reset();

    private:
        mutable std::mutex mutex_;
        std::condition_variable_any cv_;
        uint64_t epoch_ = 0;
    };

    void VideoCaptureLoop(std::stop_token st);
    void VideoEncodeLoop(std::stop_token st);
    void AudioLoop(std::stop_token st);
    void DispatchLoop(std::stop_token st);
    void ResetQueuesAndCounters();

    PipelineConfig config_;
    PipelineDependencies deps_;

    std::mutex lifecycle_mutex_;
    std::atomic<bool> running_{false};
    std::atomic<bool> keyframe_requested_{false};
    std::atomic<uint32_t> pending_bitrate_kbps_{0};
    std::atomic<uint32_t> active_bitrate_kbps_{0};

    SpscRingBuffer<GpuFrame, kQueueCapacity> video_capture_queue_;
    SpscRingBuffer<EncodedPacket, kQueueCapacity> video_packet_queue_;
    SpscRingBuffer<EncodedAudioPacket, kAudioQueueCapacity> audio_packet_queue_;

    WakeSignal encode_signal_;
    WakeSignal dispatch_signal_;

    std::atomic<uint64_t> video_frames_captured_{0};
    std::atomic<uint64_t> video_packets_encoded_{0};
    std::atomic<uint64_t> video_packets_dispatched_{0};
    std::atomic<uint64_t> audio_frames_captured_{0};
    std::atomic<uint64_t> audio_packets_encoded_{0};
    std::atomic<uint64_t> audio_packets_dispatched_{0};
    std::atomic<uint64_t> keyframes_requested_{0};
    std::atomic<uint64_t> encoder_reinit_count_{0};

    std::jthread video_capture_thread_;
    std::jthread video_encode_thread_;
    std::jthread audio_thread_;
    std::jthread dispatch_thread_;
};

} // namespace llgss::core
