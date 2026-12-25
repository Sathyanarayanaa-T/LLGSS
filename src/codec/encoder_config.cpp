#include "codec/encoder_config.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <sstream>

namespace llgss::codec {
namespace {

constexpr int kAvProfileH264Constrained = (1 << 9);
constexpr int kAvProfileH264ConstrainedBaseline = (66 | kAvProfileH264Constrained);
constexpr int kAvProfileH264Main = 77;
constexpr int kAvProfileH264High = 100;
constexpr char kHexDigits[] = "0123456789abcdef";

std::string ByteToHex(uint8_t value) {
    std::array<char, 2> out{{
        kHexDigits[(value >> 4U) & 0x0FU],
        kHexDigits[value & 0x0FU],
    }};
    return std::string(out.data(), out.size());
}

std::string FormatLevelString(uint8_t level_idc) {
    return std::to_string(static_cast<unsigned>(level_idc / 10U)) + "." +
           std::to_string(static_cast<unsigned>(level_idc % 10U));
}

int AvProfileFor(H264Profile profile) noexcept {
    switch (profile) {
    case H264Profile::kConstrainedBaseline:
        return kAvProfileH264ConstrainedBaseline;
    case H264Profile::kMain:
        return kAvProfileH264Main;
    case H264Profile::kHigh:
        return kAvProfileH264High;
    }
    return kAvProfileH264ConstrainedBaseline;
}

std::string_view FfmpegProfileName(H264Profile profile) noexcept {
    switch (profile) {
    case H264Profile::kConstrainedBaseline:
        return "baseline";
    case H264Profile::kMain:
        return "main";
    case H264Profile::kHigh:
        return "high";
    }
    return "baseline";
}

std::string BuildX264Params(const VideoEncoderConfig& config, uint32_t vbv_bufsize_kbits) {
    std::ostringstream oss;
    oss << "bframes=0"
        << ":rc-lookahead=0"
        << ":repeat-headers=1"
        << ":annexb=1"
        << ":scenecut=0"
        << ":keyint=infinite"
        << ":min-keyint=infinite"
        << ":force-cfr=1"
        << ":vbv-maxrate=" << config.bitrate_kbps
        << ":vbv-bufsize=" << vbv_bufsize_kbits;

    // Mandatory LG webOS Phase 0 guardrail:
    // libx264 `preset=ultrafast` disables cabac and 8x8dct, silently downgrading
    // Main/High SPS headers to 42c02a unless explicitly forced back on.
    switch (config.profile) {
    case H264Profile::kConstrainedBaseline:
        oss << ":cabac=0:8x8dct=0:weightp=0";
        break;
    case H264Profile::kMain:
        oss << ":cabac=1:8x8dct=0";
        break;
    case H264Profile::kHigh:
        oss << ":cabac=1:8x8dct=1";
        break;
    }

    return oss.str();
}

} // namespace

std::string ProfileLevelIdFor(H264Profile profile, uint8_t level_idc) {
    uint8_t profile_idc = 0x42;
    uint8_t iop = 0xe0;
    switch (profile) {
    case H264Profile::kConstrainedBaseline:
        profile_idc = 0x42;
        iop = 0xe0;
        break;
    case H264Profile::kMain:
        profile_idc = 0x4d;
        iop = 0x00;
        break;
    case H264Profile::kHigh:
        profile_idc = 0x64;
        iop = 0x00;
        break;
    }
    return ByteToHex(profile_idc) + ByteToHex(iop) + ByteToHex(level_idc);
}

std::string_view BackendCodecName(VideoEncoderBackend backend) noexcept {
    switch (backend) {
    case VideoEncoderBackend::kAuto:
        return "auto";
    case VideoEncoderBackend::kNvenc:
        return "h264_nvenc";
    case VideoEncoderBackend::kVaapi:
        return "h264_vaapi";
    case VideoEncoderBackend::kAmf:
        return "h264_amf";
    case VideoEncoderBackend::kQsv:
        return "h264_qsv";
    case VideoEncoderBackend::kLibx264:
        return "libx264";
    }
    return "libx264";
}

VideoEncoderBackend BackendFromCodecName(std::string_view name) noexcept {
    if (name == "h264_nvenc") {
        return VideoEncoderBackend::kNvenc;
    }
    if (name == "h264_vaapi") {
        return VideoEncoderBackend::kVaapi;
    }
    if (name == "h264_amf") {
        return VideoEncoderBackend::kAmf;
    }
    if (name == "h264_qsv") {
        return VideoEncoderBackend::kQsv;
    }
    if (name == "libx264") {
        return VideoEncoderBackend::kLibx264;
    }
    return VideoEncoderBackend::kAuto;
}

bool IsHardwareBackend(VideoEncoderBackend backend) noexcept {
    return backend == VideoEncoderBackend::kNvenc ||
           backend == VideoEncoderBackend::kVaapi ||
           backend == VideoEncoderBackend::kAmf ||
           backend == VideoEncoderBackend::kQsv;
}

std::vector<VideoEncoderBackend> ProbeOrderForPlatform(EncoderPlatform platform) {
    if (platform == EncoderPlatform::kWindows) {
        return {
            VideoEncoderBackend::kNvenc,
            VideoEncoderBackend::kAmf,
            VideoEncoderBackend::kQsv,
            VideoEncoderBackend::kLibx264,
        };
    }
    return {
        VideoEncoderBackend::kNvenc,
        VideoEncoderBackend::kVaapi,
        VideoEncoderBackend::kLibx264,
    };
}

bool VideoEncoderConfig::IsValid() const noexcept {
    return width >= 16 && height >= 16 && (width % 2) == 0 && (height % 2) == 0 &&
           fps > 0 && bitrate_kbps > 0 && level_idc > 0;
}

uint64_t VideoEncoderConfig::BitrateBps() const noexcept {
    return static_cast<uint64_t>(bitrate_kbps) * 1000ULL;
}

uint32_t VideoEncoderConfig::VbvBufferSizeBits() const noexcept {
    if (fps == 0) {
        return 0;
    }
    const uint64_t bits = BitrateBps() / static_cast<uint64_t>(fps);
    const uint64_t clamped = std::clamp<uint64_t>(
        bits, 1ULL, static_cast<uint64_t>(std::numeric_limits<int>::max()));
    return static_cast<uint32_t>(clamped);
}

std::optional<std::string_view> BuiltEncoderParams::FindOption(std::string_view key) const noexcept {
    for (const CodecOption& opt : options) {
        if (opt.key == key) {
            return opt.value;
        }
    }
    return std::nullopt;
}

BuiltEncoderParams BuildEncoderParams(const VideoEncoderConfig& config,
                                      VideoEncoderBackend backend,
                                      const NvencCapabilityFlags& nvenc_caps) {
    const VideoEncoderBackend resolved_backend =
        (backend == VideoEncoderBackend::kAuto) ? VideoEncoderBackend::kLibx264 : backend;

    BuiltEncoderParams params{};
    params.backend = resolved_backend;
    params.codec_name = std::string(BackendCodecName(resolved_backend));

    const uint64_t bitrate_bps = config.BitrateBps();
    params.bit_rate_bps = static_cast<int64_t>(bitrate_bps);
    params.rc_max_rate_bps = static_cast<int64_t>(bitrate_bps);
    params.rc_min_rate_bps = static_cast<int64_t>(bitrate_bps);
    params.rc_buffer_size_bits = static_cast<int>(config.VbvBufferSizeBits());
    params.max_b_frames = 0;
    params.gop_size = std::numeric_limits<int>::max();
    params.keyint_min = std::numeric_limits<int>::max();
    params.profile_av = AvProfileFor(config.profile);
    params.level_idc = static_cast<int>(config.level_idc);
    params.repeat_headers = true;
    params.expected_profile_level_id = ProfileLevelIdFor(config.profile, config.level_idc);

    const std::string profile_name(FfmpegProfileName(config.profile));
    const std::string level_str = FormatLevelString(config.level_idc);
    const uint32_t vbv_kbits = std::max<uint32_t>(1U, config.bitrate_kbps / std::max<uint32_t>(1U, config.fps));

    switch (resolved_backend) {
    case VideoEncoderBackend::kLibx264:
        params.options.push_back({"preset", "ultrafast"});
        params.options.push_back({"tune", "zerolatency"});
        params.options.push_back({"profile", profile_name});
        params.options.push_back({"level", level_str});
        params.options.push_back({"x264-params", BuildX264Params(config, vbv_kbits)});
        break;

    case VideoEncoderBackend::kNvenc:
        params.options.push_back({"rc", "cbr"});
        params.options.push_back({"profile", profile_name});
        params.options.push_back({"level", level_str});
        params.options.push_back({"delay", "0"});
        params.options.push_back({"forced-idr", "1"});
        if (nvenc_caps.supports_p_presets) {
            params.options.push_back({"preset", "p1"});
        } else {
            params.options.push_back({"preset", "fast"});
        }
        if (nvenc_caps.supports_tune) {
            params.options.push_back({"tune", "ull"});
        }
        if (nvenc_caps.supports_zerolatency) {
            params.options.push_back({"zerolatency", "1"});
        }
        if (nvenc_caps.supports_rc_lookahead) {
            params.options.push_back({"rc-lookahead", "0"});
        }
        if (nvenc_caps.supports_spatial_aq) {
            params.options.push_back({"spatial-aq", "0"});
        }
        break;

    case VideoEncoderBackend::kVaapi:
        params.options.push_back({"rc_mode", "CBR"});
        params.options.push_back({"async_depth", "1"});
        params.options.push_back({"idr_interval", "0"});
        params.options.push_back({"b_depth", "1"});
        break;

    case VideoEncoderBackend::kAmf:
        params.options.push_back({"usage", "ultralowlatency"});
        params.options.push_back({"rc", "cbr"});
        params.options.push_back({"profile", profile_name});
        params.options.push_back({"level", level_str});
        params.options.push_back({"header_insertion_mode", "idr"});
        params.options.push_back({"bf", "0"});
        break;

    case VideoEncoderBackend::kQsv:
        params.options.push_back({"preset", "veryfast"});
        params.options.push_back({"async_depth", "1"});
        params.options.push_back({"look_ahead", "0"});
        params.options.push_back({"profile", profile_name});
        params.options.push_back({"level", level_str});
        break;

    case VideoEncoderBackend::kAuto:
        break;
    }

    return params;
}

} // namespace llgss::codec
