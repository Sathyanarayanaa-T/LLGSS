#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "codec/encoder_config.hpp"

namespace llgss::codec {

/// Injectable probing callbacks allowing deterministic unit tests without a physical GPU.
struct ProbeCallbacks {
    std::function<bool(std::string_view codec_name)> is_codec_available;
    std::function<bool(const VideoEncoderConfig& config,
                       const BuiltEncoderParams& params,
                       std::string& error_out)> try_open_encoder;
};

struct ProbeAttempt {
    VideoEncoderBackend backend = VideoEncoderBackend::kLibx264;
    std::string codec_name;
    bool available = false;
    bool opened = false;
    bool used_nvenc_fallback_flags = false;
    std::string detail;
};

struct ProbeResult {
    bool found = false;
    VideoEncoderBackend backend = VideoEncoderBackend::kLibx264;
    BuiltEncoderParams params{};
    NvencCapabilityFlags nvenc_caps{};
    bool used_nvenc_fallback_flags = false;
    std::vector<ProbeAttempt> attempts;
};

/// Runtime GPU encoder prober.
/// Probes backends in HLD priority order without hard-linking proprietary GPU libraries:
/// - Linux:   h264_nvenc -> h264_vaapi -> libx264
/// - Windows: h264_nvenc -> h264_amf -> h264_qsv -> libx264
/// For older NVENC GPUs/drivers, retries with unsupported preset/tune/AQ/lookahead flags dropped.
class HardwareProber {
public:
    /// Default prober backed by FFmpeg runtime codec discovery (`avcodec_find_encoder_by_name`
    /// + `avcodec_open2`). Never hard-links libcuda / libnvidia-encode / libnvcuvid.
    explicit HardwareProber(EncoderPlatform platform = CurrentEncoderPlatform());

    /// Dependency-injected constructor for deterministic unit tests.
    HardwareProber(ProbeCallbacks callbacks, EncoderPlatform platform = CurrentEncoderPlatform());

    [[nodiscard]] EncoderPlatform platform() const noexcept { return platform_; }

    /// Probes backends according to `config.preferred_backend` (or platform order if kAuto).
    [[nodiscard]] ProbeResult Probe(const VideoEncoderConfig& config) const;

private:
    [[nodiscard]] static ProbeCallbacks MakeDefaultCallbacks();

    EncoderPlatform platform_;
    ProbeCallbacks callbacks_;
};

} // namespace llgss::codec
