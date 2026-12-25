#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "core/audio_types.hpp"

struct OpusEncoder;

namespace llgss::codec {

/// Low-latency Opus audio encoder implementing `llgss::core::IAudioEncoder`.
/// Defaults match HLD.tex: 48 kHz stereo, 128 kbps CBR, 10 ms (480) or 20 ms (960) framing,
/// `OPUS_APPLICATION_RESTRICTED_LOWDELAY`.
class OpusAudioEncoder final : public core::IAudioEncoder {
public:
    static constexpr uint32_t kDefaultSampleRate = 48000;
    static constexpr uint16_t kDefaultChannels = 2;
    static constexpr uint32_t kDefaultBitrateKbps = 128;

    OpusAudioEncoder();
    ~OpusAudioEncoder() override;

    OpusAudioEncoder(const OpusAudioEncoder&) = delete;
    OpusAudioEncoder& operator=(const OpusAudioEncoder&) = delete;

    bool Initialize(uint32_t sample_rate, uint16_t channels, uint32_t bitrate_kbps) override;
    bool Encode(const core::AudioFrame& frame, core::EncodedAudioPacket& out_pkt) override;

    void Shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return encoder_ != nullptr; }
    [[nodiscard]] uint32_t sample_rate() const noexcept { return sample_rate_; }
    [[nodiscard]] uint16_t channels() const noexcept { return channels_; }
    [[nodiscard]] uint32_t bitrate_kbps() const noexcept { return bitrate_kbps_; }
    [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }

    /// Returns true if `num_samples` corresponds to a valid Opus frame duration
    /// (2.5, 5, 10, 20, 40, or 60 ms) for `sample_rate`.
    [[nodiscard]] static bool IsValidFrameSize(uint32_t sample_rate, uint32_t num_samples) noexcept;

private:
    struct EncoderDeleter {
        void operator()(OpusEncoder* enc) const noexcept;
    };

    std::unique_ptr<OpusEncoder, EncoderDeleter> encoder_;
    uint32_t sample_rate_ = 0;
    uint16_t channels_ = 0;
    uint32_t bitrate_kbps_ = 0;
    std::string last_error_;
};

} // namespace llgss::codec
