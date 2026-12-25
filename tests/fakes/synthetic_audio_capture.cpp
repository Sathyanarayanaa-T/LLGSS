#include "fakes/synthetic_audio_capture.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numbers>

namespace llgss::fakes {
namespace {

constexpr double kTwoPi = 2.0 * std::numbers::pi;
constexpr double kMaxInt16 = 32767.0;

} // namespace

SyntheticAudioCapture::SyntheticAudioCapture(bool realtime_pacing,
                                             double frequency_hz,
                                             double amplitude)
    : realtime_pacing_(realtime_pacing),
      frequency_hz_(frequency_hz),
      amplitude_(std::clamp(amplitude, 0.0, 1.0)) {}

SyntheticAudioCapture::~SyntheticAudioCapture() {
    Stop();
}

bool SyntheticAudioCapture::Initialize(const core::AudioFormat& format) {
    if (format.sample_rate == 0 || format.channels == 0 || format.frame_samples == 0) {
        return false;
    }

    std::lock_guard<std::mutex> lock(state_mutex_);
    format_ = format;
    stop_requested_ = false;
    phase_rad_ = 0.0;
    next_block_index_ = 0;
    start_time_ = core::Clock::now();
    acquired_count_.store(0, std::memory_order_release);
    initialized_ = true;
    return true;
}

bool SyntheticAudioCapture::AcquireFrame(core::AudioFrame& out_frame, uint32_t timeout_ms) {
    std::unique_lock<std::mutex> lock(state_mutex_);
    if (!initialized_ || stop_requested_) {
        return false;
    }

    const uint64_t block_index = next_block_index_;
    const uint64_t total_samples = block_index * static_cast<uint64_t>(format_.frame_samples);
    const auto block_offset = std::chrono::nanoseconds(
        (total_samples * 1'000'000'000ULL) / static_cast<uint64_t>(format_.sample_rate));
    const core::TimePoint target_time = start_time_ + block_offset;

    if (realtime_pacing_) {
        const core::TimePoint now = core::Clock::now();
        if (target_time > now) {
            const core::TimePoint deadline = now + std::chrono::milliseconds(timeout_ms);
            const core::TimePoint wait_until = std::min(target_time, deadline);
            cv_.wait_until(lock, wait_until, [this]() { return stop_requested_; });
            if (stop_requested_) {
                return false;
            }
            if (core::Clock::now() < target_time) {
                return false; // Timed out before next PCM block.
            }
        }
    }

    ++next_block_index_;
    const core::AudioFormat fmt = format_;
    const double phase_inc = (kTwoPi * frequency_hz_) / static_cast<double>(fmt.sample_rate);
    const double amp_scale = amplitude_ * kMaxInt16;
    const uint64_t pts_us = realtime_pacing_ ? core::NowUs() : core::ToMicroseconds(target_time);

    out_frame.sample_rate = fmt.sample_rate;
    out_frame.channels = fmt.channels;
    out_frame.num_samples = fmt.frame_samples;
    out_frame.pts_us = pts_us;
    out_frame.pcm_s16.resize(static_cast<std::size_t>(fmt.frame_samples) * fmt.channels);

    double phase = phase_rad_;
    for (uint32_t i = 0; i < fmt.frame_samples; ++i) {
        const auto sample = static_cast<int16_t>(std::lround(std::sin(phase) * amp_scale));
        for (uint16_t ch = 0; ch < fmt.channels; ++ch) {
            out_frame.pcm_s16[static_cast<std::size_t>(i) * fmt.channels + ch] = sample;
        }
        phase += phase_inc;
        if (phase >= kTwoPi) {
            phase = std::fmod(phase, kTwoPi);
        }
    }
    phase_rad_ = phase;
    lock.unlock();

    acquired_count_.fetch_add(1, std::memory_order_release);
    return true;
}

void SyntheticAudioCapture::Stop() noexcept {
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        stop_requested_ = true;
    }
    cv_.notify_all();
}

} // namespace llgss::fakes
