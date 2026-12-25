#pragma once

#include <cstdint>
#include <vector>

namespace llgss::core {

struct AudioFormat {
    uint32_t sample_rate = 48000;
    uint16_t channels = 2;
    uint32_t frame_samples = 480; // 10 ms @ 48 kHz (960 = 20 ms)
};

struct AudioFrame {
    std::vector<int16_t> pcm_s16; // Interleaved signed 16-bit PCM samples
    uint64_t pts_us = 0;          // Monotonic capture timestamp in microseconds
    uint32_t sample_rate = 48000;
    uint16_t channels = 2;
    uint32_t num_samples = 0;     // Samples per channel
};

struct EncodedAudioPacket {
    std::vector<uint8_t> data; // Encoded Opus payload
    uint64_t pts_us = 0;
    uint32_t num_samples = 0;  // Original PCM samples per channel
};

class IAudioCapture {
public:
    virtual ~IAudioCapture() = default;
    virtual bool Initialize(const AudioFormat& format) = 0;
    virtual bool AcquireFrame(AudioFrame& out_frame, uint32_t timeout_ms) = 0;
    /// Optional cooperative unblock hook invoked before joining the capture thread.
    virtual void Stop() noexcept {}
};

class IAudioEncoder {
public:
    virtual ~IAudioEncoder() = default;
    virtual bool Initialize(uint32_t sample_rate, uint16_t channels, uint32_t bitrate_kbps) = 0;
    virtual bool Encode(const AudioFrame& frame, EncodedAudioPacket& out_pkt) = 0;
};

} // namespace llgss::core
