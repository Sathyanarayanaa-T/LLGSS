#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/audio_types.hpp"

namespace llgss::platform::linux_cap {

struct PipeWireAudioCaptureOptions {
    std::string target_node;   // Empty => default desktop monitor sink
    bool capture_sink = true;  // True to capture sink monitor (ignored if target is a .monitor source)
};

struct PipeWireAudioStats {
    uint64_t frames_captured = 0;
    uint64_t frames_dropped = 0;
    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    bool using_float32 = false;
};

/// PipeWire desktop audio capture adapter implementing `llgss::core::IAudioCapture`.
///
/// Captures 48 kHz stereo PCM (negotiating `F32` or `S16` and converting to interleaved
/// `int16_t`), re-framing PipeWire quanta into exact `format.frame_samples` (default 480 / 10 ms)
/// blocks stamped with `llgss::core::NowUs()`.
class PipeWireAudioCapture final : public core::IAudioCapture {
public:
    explicit PipeWireAudioCapture(PipeWireAudioCaptureOptions options = {});
    ~PipeWireAudioCapture() override;

    PipeWireAudioCapture(const PipeWireAudioCapture&) = delete;
    PipeWireAudioCapture& operator=(const PipeWireAudioCapture&) = delete;

    void SetTargetNode(std::string target_node) { options_.target_node = std::move(target_node); }

    bool Initialize(const core::AudioFormat& format) override;
    bool AcquireFrame(core::AudioFrame& out_frame, uint32_t timeout_ms) override;
    void Stop() noexcept override;

    [[nodiscard]] bool is_initialized() const noexcept {
        return initialized_.load(std::memory_order_acquire);
    }
    [[nodiscard]] PipeWireAudioStats Stats() const;
    [[nodiscard]] std::string last_error() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    PipeWireAudioCaptureOptions options_;
    core::AudioFormat format_{};

    mutable std::mutex frame_mutex_;
    std::condition_variable frame_cv_;
    std::deque<core::AudioFrame> frame_queue_;
    bool stopping_ = false;

    mutable std::mutex error_mutex_;
    std::string last_error_;

    std::atomic<bool> initialized_{false};
    std::atomic<uint64_t> frames_captured_{0};
    std::atomic<uint64_t> frames_dropped_{0};
};

} // namespace llgss::platform::linux_cap
