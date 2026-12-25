#pragma once

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace llgss::codec {

enum class H264Profile : uint8_t {
    kConstrainedBaseline = 0, // Canonical SDP: 42e02a (L4.2)
    kMain = 1,                // Canonical SDP: 4d002a (L4.2)
    kHigh = 2,                // Canonical SDP: 64002a (L4.2)
};

enum class EncoderPlatform : uint8_t {
    kLinux = 0,
    kWindows = 1,
};

enum class VideoEncoderBackend : uint8_t {
    kAuto = 0,
    kNvenc,
    kVaapi,
    kAmf,
    kQsv,
    kLibx264,
};

constexpr EncoderPlatform CurrentEncoderPlatform() noexcept {
#ifdef _WIN32
    return EncoderPlatform::kWindows;
#else
    return EncoderPlatform::kLinux;
#endif
}

/// Returns the canonical 6-hex-character SDP `profile-level-id` for a profile and level_idc.
[[nodiscard]] std::string ProfileLevelIdFor(H264Profile profile, uint8_t level_idc = 42);

/// Returns FFmpeg encoder name for a backend (e.g. "h264_nvenc", "h264_vaapi", "libx264").
[[nodiscard]] std::string_view BackendCodecName(VideoEncoderBackend backend) noexcept;

/// Parses an FFmpeg encoder name into a VideoEncoderBackend.
[[nodiscard]] VideoEncoderBackend BackendFromCodecName(std::string_view name) noexcept;

/// Returns true for GPU hardware-accelerated backends (false for kAuto and kLibx264).
[[nodiscard]] bool IsHardwareBackend(VideoEncoderBackend backend) noexcept;

/// Returns the HLD-mandated runtime probing order for the given platform.
/// - Linux:   h264_nvenc -> h264_vaapi -> libx264
/// - Windows: h264_nvenc -> h264_amf -> h264_qsv -> libx264
[[nodiscard]] std::vector<VideoEncoderBackend> ProbeOrderForPlatform(EncoderPlatform platform);

/// Explicit low-latency H.264 encoder configuration matching HLD.tex defaults.
struct VideoEncoderConfig {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t bitrate_kbps = 18000; // HLD target: CBR 15-20 Mbps
    H264Profile profile = H264Profile::kConstrainedBaseline;
    uint8_t level_idc = 42;        // Level 4.2 (0x2a) for 1080p60
    VideoEncoderBackend preferred_backend = VideoEncoderBackend::kAuto;
    bool strict_profile_check = true; // Verify emitted SPS nal[1..3] matches requested profile
    std::string vaapi_device;         // Optional override (e.g. "/dev/dri/renderD128")

    [[nodiscard]] bool IsValid() const noexcept;
    [[nodiscard]] uint64_t BitrateBps() const noexcept;
    [[nodiscard]] uint32_t VbvBufferSizeBits() const noexcept;
};

struct CodecOption {
    std::string key;
    std::string value;
};

/// Capability flags controlling graceful option stripping on older NVENC GPUs / drivers.
struct NvencCapabilityFlags {
    bool supports_p_presets = true;
    bool supports_tune = true;
    bool supports_spatial_aq = true;
    bool supports_rc_lookahead = true;
    bool supports_zerolatency = true;
};

/// Fully resolved encoder parameters ready to apply to AVCodecContext and AVDictionary.
struct BuiltEncoderParams {
    VideoEncoderBackend backend = VideoEncoderBackend::kLibx264;
    std::string codec_name;
    int64_t bit_rate_bps = 0;
    int64_t rc_max_rate_bps = 0;
    int64_t rc_min_rate_bps = 0;
    int rc_buffer_size_bits = 0;
    int max_b_frames = 0;
    int gop_size = std::numeric_limits<int>::max();
    int keyint_min = std::numeric_limits<int>::max();
    int profile_av = 0;
    int level_idc = 42;
    bool repeat_headers = true;
    std::string expected_profile_level_id;
    std::vector<CodecOption> options;

    [[nodiscard]] std::optional<std::string_view> FindOption(std::string_view key) const noexcept;
};

/// Builds deterministic low-latency FFmpeg parameters for the chosen backend and config.
[[nodiscard]] BuiltEncoderParams BuildEncoderParams(const VideoEncoderConfig& config,
                                                    VideoEncoderBackend backend,
                                                    const NvencCapabilityFlags& nvenc_caps = {});

} // namespace llgss::codec
