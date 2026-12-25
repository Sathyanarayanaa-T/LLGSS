#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

#include "core/audio_types.hpp"
#include "core/clock.hpp"

namespace llgss::fakes {

/// Headless deterministic stereo PCM source emitting a phase-continuous 440 Hz
/// sine wave at 48 kHz (480 samples / 10 ms per block by default).
class SyntheticAudioCapture final : public core::IAudioCapture {
public:
    explicit SyntheticAudioCapture(bool realtime_pacing = true,
                                   double frequency_hz = 440.0,
                                   double amplitude = 0.5);
    ~SyntheticAudioCapture() override;

    SyntheticAudioCapture(const SyntheticAudioCapture&) = delete;
    SyntheticAudioCapture& operator=(const SyntheticAudioCapture&) = delete;

    bool Initialize(const core::AudioFormat& format) override;
    bool AcquireFrame(core::AudioFrame& out_frame, uint32_t timeout_ms) override;
    void Stop() noexcept override;

    void set_realtime_pacing(bool enabled) noexcept { realtime_pacing_ = enabled; }
    [[nodiscard]] double frequency_hz() const noexcept { return frequency_hz_; }
    [[nodiscard]] uint64_t acquired_count() const noexcept {
        return acquired_count_.load(std::memory_order_acquire);
    }

private:
    core::AudioFormat format_{};
    bool initialized_ = false;
    bool realtime_pacing_ = true;
    double frequency_hz_ = 440.0;
    double amplitude_ = 0.5;
    double phase_rad_ = 0.0;

    std::mutex state_mutex_;
    std::condition_variable cv_;
    bool stop_requested_ = false;

    core::TimePoint start_time_{};
    uint64_t next_block_index_ = 0;
    std::atomic<uint64_t> acquired_count_{0};
};

} // namespace llgss::fakes
