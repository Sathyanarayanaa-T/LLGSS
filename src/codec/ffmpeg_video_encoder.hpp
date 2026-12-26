#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "codec/encoder_config.hpp"
#include "codec/hardware_prober.hpp"
#include "core/video_types.hpp"

namespace llgss::codec {

inline constexpr std::size_t kMaxDmaBufPlanes = 4;

/// Platform-agnostic DRM PRIME plane descriptor passed via `GpuFrame::native_handle`
/// when `GpuFrame::format == PixelFormat::kDmaBuf`. Keeps Linux headers out of `src/codec/`.
struct DmaBufPlaneInfo {
    int64_t fd = -1;
    uint32_t offset = 0;
    uint32_t pitch = 0;
    uint64_t size = 0;
};

struct DmaBufFrameInfo {
    uint32_t drm_fourcc = 0;
    uint64_t modifier = 0x00ffffffffffffffULL; // DRM_FORMAT_MOD_INVALID
    uint32_t num_planes = 0;
    std::array<DmaBufPlaneInfo, kMaxDmaBufPlanes> planes{};
};

/// Platform-agnostic low-latency H.264 encoder backed by FFmpeg (`libavcodec`).
///
/// Supports CPU NV12 `GpuFrame` input across `h264_nvenc`, `h264_vaapi` (via
/// `av_hwframe_transfer_data`), and `libx264` software fallback, plus zero-copy
/// `PixelFormat::kDmaBuf` (`AV_PIX_FMT_DRM_PRIME` -> `h264_vaapi`) on Linux.
///
/// Zero-copy hardware seam for Phase 6 (Windows): `PixelFormat::kD3D11` -> `AV_PIX_FMT_D3D11`.
class FFmpegVideoEncoder final : public core::IVideoEncoder {
public:
    FFmpegVideoEncoder();
    ~FFmpegVideoEncoder() override;

    FFmpegVideoEncoder(const FFmpegVideoEncoder&) = delete;
    FFmpegVideoEncoder& operator=(const FFmpegVideoEncoder&) = delete;

    /// Initializes using default low-latency config (18 Mbps CBR, Constrained Baseline L4.2, kAuto).
    bool Initialize(uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps) override;

    /// Initializes with explicit profile, backend preference, and probing options.
    bool Initialize(const VideoEncoderConfig& config,
                    const HardwareProber* prober = nullptr);

    /// Encodes a single CPU NV12 `GpuFrame` into an Annex-B H.264 `EncodedPacket`.
    /// Thread-safety: `RequestKeyframe()` may be called concurrently from any thread.
    bool Encode(const core::GpuFrame& frame, core::EncodedPacket& out_pkt) override;

    /// Requests an immediate IDR keyframe with inline SPS/PPS on the next `Encode()` call.
    void RequestKeyframe() override;

    /// Dynamically updates CBR target bitrate (reconfigures bit_rate/rc_max_rate/rc_min_rate/
    /// rc_buffer_size in-place where supported, or seamlessly re-initializes the codec session
    /// without touching the capture portal).
    bool SetBitrate(uint32_t bitrate_kbps) override;

    [[nodiscard]] bool IsRecoverableError() const noexcept override {
        return last_dmabuf_rejected_;
    }

    /// Releases all FFmpeg resources immediately via RAII.
    void Shutdown() noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return initialized_; }
    [[nodiscard]] VideoEncoderBackend active_backend() const noexcept { return active_backend_; }
    [[nodiscard]] std::string_view active_codec_name() const noexcept { return active_codec_name_; }
    [[nodiscard]] std::string_view expected_profile_level_id() const noexcept {
        return active_params_.expected_profile_level_id;
    }
    [[nodiscard]] const VideoEncoderConfig& config() const noexcept { return config_; }
    [[nodiscard]] const BuiltEncoderParams& active_params() const noexcept { return active_params_; }
    [[nodiscard]] bool used_nvenc_fallback_flags() const noexcept {
        return used_nvenc_fallback_flags_;
    }
    [[nodiscard]] const ProbeResult& last_probe_result() const noexcept { return last_probe_result_; }
    [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }
    /// True if the most recent `Encode()` rejected a `PixelFormat::kDmaBuf` frame/modifier,
    /// signaling the capture adapter to fall back seamlessly to SHM/NV12.
    [[nodiscard]] bool last_dmabuf_rejected() const noexcept { return last_dmabuf_rejected_; }
    void ClearDmaBufRejected() noexcept { last_dmabuf_rejected_ = false; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    VideoEncoderConfig config_{};
    BuiltEncoderParams active_params_{};
    ProbeResult last_probe_result_{};
    VideoEncoderBackend active_backend_ = VideoEncoderBackend::kLibx264;
    std::string active_codec_name_;
    std::string last_error_;
    bool initialized_ = false;
    bool used_nvenc_fallback_flags_ = false;
    bool last_dmabuf_rejected_ = false;
    bool first_frame_ = true;
    int64_t frame_index_ = 0;
    std::atomic<bool> keyframe_requested_{false};
};

} // namespace llgss::codec
