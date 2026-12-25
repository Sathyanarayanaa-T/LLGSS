#include "codec/opus_audio_encoder.hpp"

#include <array>
#include <cstddef>
#include <limits>
#include <vector>

#include <opus/opus.h>

namespace llgss::codec {
namespace {

constexpr std::size_t kMaxOpusPacketBytes = 4000;
constexpr uint32_t kMinBitrateKbps = 6;
constexpr uint32_t kMaxBitrateKbps = 510;

bool IsSupportedSampleRate(uint32_t sample_rate) noexcept {
    switch (sample_rate) {
    case 8000:
    case 12000:
    case 16000:
    case 24000:
    case 48000:
        return true;
    default:
        return false;
    }
}

} // namespace

void OpusAudioEncoder::EncoderDeleter::operator()(OpusEncoder* enc) const noexcept {
    if (enc != nullptr) {
        opus_encoder_destroy(enc);
    }
}

OpusAudioEncoder::OpusAudioEncoder() = default;

OpusAudioEncoder::~OpusAudioEncoder() = default;

void OpusAudioEncoder::Shutdown() noexcept {
    encoder_.reset();
    sample_rate_ = 0;
    channels_ = 0;
    bitrate_kbps_ = 0;
}

bool OpusAudioEncoder::IsValidFrameSize(uint32_t sample_rate, uint32_t num_samples) noexcept {
    if (!IsSupportedSampleRate(sample_rate) || num_samples == 0) {
        return false;
    }
    // Allowed Opus frame durations in tenths of a millisecond: 2.5, 5, 10, 20, 40, 60 ms.
    constexpr std::array<uint32_t, 6> kDurationsTenthsMs{{25, 50, 100, 200, 400, 600}};
    for (const uint32_t tenths_ms : kDurationsTenthsMs) {
        const uint64_t expected = (static_cast<uint64_t>(sample_rate) * tenths_ms) / 10000ULL;
        if (static_cast<uint64_t>(num_samples) == expected) {
            return true;
        }
    }
    return false;
}

bool OpusAudioEncoder::Initialize(uint32_t sample_rate, uint16_t channels, uint32_t bitrate_kbps) {
    Shutdown();
    last_error_.clear();

    if (!IsSupportedSampleRate(sample_rate)) {
        last_error_ = "Unsupported Opus sample rate (expected 8000/12000/16000/24000/48000)";
        return false;
    }
    if (channels != 1 && channels != 2) {
        last_error_ = "Unsupported Opus channel count (expected 1 or 2)";
        return false;
    }
    if (bitrate_kbps < kMinBitrateKbps || bitrate_kbps > kMaxBitrateKbps) {
        last_error_ = "Unsupported Opus bitrate_kbps (expected 6..510)";
        return false;
    }

    int err = OPUS_OK;
    OpusEncoder* raw = opus_encoder_create(static_cast<opus_int32>(sample_rate),
                                           static_cast<int>(channels),
                                           OPUS_APPLICATION_RESTRICTED_LOWDELAY,
                                           &err);
    if (err != OPUS_OK || raw == nullptr) {
        last_error_ = std::string("opus_encoder_create failed: ") + opus_strerror(err);
        return false;
    }

    std::unique_ptr<OpusEncoder, EncoderDeleter> enc(raw);

    const opus_int32 bitrate_bps = static_cast<opus_int32>(bitrate_kbps * 1000U);
    if ((err = opus_encoder_ctl(enc.get(), OPUS_SET_BITRATE(bitrate_bps))) != OPUS_OK) {
        last_error_ = std::string("OPUS_SET_BITRATE failed: ") + opus_strerror(err);
        return false;
    }
    if ((err = opus_encoder_ctl(enc.get(), OPUS_SET_VBR(0))) != OPUS_OK) {
        last_error_ = std::string("OPUS_SET_VBR(0) failed: ") + opus_strerror(err);
        return false;
    }
    if ((err = opus_encoder_ctl(enc.get(), OPUS_SET_COMPLEXITY(5))) != OPUS_OK) {
        last_error_ = std::string("OPUS_SET_COMPLEXITY failed: ") + opus_strerror(err);
        return false;
    }

    encoder_ = std::move(enc);
    sample_rate_ = sample_rate;
    channels_ = channels;
    bitrate_kbps_ = bitrate_kbps;
    return true;
}

bool OpusAudioEncoder::Encode(const core::AudioFrame& frame, core::EncodedAudioPacket& out_pkt) {
    out_pkt = {};
    if (!encoder_) {
        last_error_ = "OpusAudioEncoder is not initialized";
        return false;
    }
    if (frame.sample_rate != sample_rate_ || frame.channels != channels_) {
        last_error_ = "AudioFrame sample_rate/channels do not match initialized Opus encoder";
        return false;
    }
    if (!IsValidFrameSize(sample_rate_, frame.num_samples)) {
        last_error_ = "Invalid Opus frame size (expected 2.5/5/10/20/40/60 ms)";
        return false;
    }

    const std::size_t expected_samples =
        static_cast<std::size_t>(frame.num_samples) * static_cast<std::size_t>(frame.channels);
    if (frame.pcm_s16.size() != expected_samples) {
        last_error_ = "AudioFrame PCM sample count does not match num_samples * channels";
        return false;
    }
    if (frame.num_samples > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
        last_error_ = "AudioFrame num_samples exceeds int limit";
        return false;
    }

    std::vector<uint8_t> encoded(kMaxOpusPacketBytes);
    const opus_int32 bytes = opus_encode(encoder_.get(),
                                         frame.pcm_s16.data(),
                                         static_cast<int>(frame.num_samples),
                                         encoded.data(),
                                         static_cast<opus_int32>(encoded.size()));
    if (bytes < 0) {
        last_error_ = std::string("opus_encode failed: ") + opus_strerror(bytes);
        return false;
    }

    encoded.resize(static_cast<std::size_t>(bytes));
    out_pkt.data = std::move(encoded);
    out_pkt.pts_us = frame.pts_us;
    out_pkt.num_samples = frame.num_samples;
    return true;
}

} // namespace llgss::codec
