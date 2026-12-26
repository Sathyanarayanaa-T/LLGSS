#include "codec/ffmpeg_video_encoder.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

#include "codec/ffmpeg_raii.hpp"
#include "codec/h264_annexb.hpp"

#ifdef __linux__
#include <unistd.h>

extern "C" {
#include <libavutil/hwcontext_drm.h>
}
#endif

namespace llgss::codec {
namespace {

#ifdef AV_PROFILE_H264_MAIN
static_assert(AV_PROFILE_H264_CONSTRAINED_BASELINE == (66 | (1 << 9)));
static_assert(AV_PROFILE_H264_MAIN == 77);
static_assert(AV_PROFILE_H264_HIGH == 100);
#endif

void CopyNv12ToFrame(const core::GpuFrame& src, AVFrame& dst) {
    const auto* src_base = static_cast<const uint8_t*>(src.native_handle);
    const std::size_t src_stride = src.stride;
    const std::size_t row_bytes = static_cast<std::size_t>(src.width);

    for (uint32_t y = 0; y < src.height; ++y) {
        std::memcpy(dst.data[0] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst.linesize[0]),
                    src_base + static_cast<std::size_t>(y) * src_stride,
                    row_bytes);
    }

    const uint8_t* src_uv = src_base + src_stride * static_cast<std::size_t>(src.height);
    const uint32_t uv_height = src.height / 2U;
    for (uint32_t y = 0; y < uv_height; ++y) {
        std::memcpy(dst.data[1] + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst.linesize[1]),
                    src_uv + static_cast<std::size_t>(y) * src_stride,
                    row_bytes);
    }
}

#ifdef __linux__
void FreeDrmFrameDescriptor(void*, uint8_t* data) noexcept {
    auto* desc = reinterpret_cast<AVDRMFrameDescriptor*>(data);
    if (desc != nullptr) {
        for (int i = 0; i < desc->nb_objects; ++i) {
            if (desc->objects[i].fd >= 0) {
                ::close(desc->objects[i].fd);
                desc->objects[i].fd = -1;
            }
        }
        delete desc;
    }
}

bool ImportDmaBufToVaapiFrame(const core::GpuFrame& frame,
                              const VideoEncoderConfig& config,
                              detail::OpenedEncoderSession& session,
                              AVFrame& dst_hw_frame,
                              std::string& error_out) {
    if (session.input_pix_fmt != AV_PIX_FMT_VAAPI || !session.hw_frames_ctx) {
        error_out = "DMA-BUF zero-copy import requires VA-API hardware encoder context";
        return false;
    }
    if (frame.width != config.width || frame.height != config.height) {
        error_out = "DMA-BUF frame dimensions do not match initialized encoder dimensions";
        return false;
    }
    if (frame.native_fd < 0 && frame.native_handle == nullptr) {
        error_out = "DMA-BUF frame has neither native_fd nor DmaBufFrameInfo metadata";
        return false;
    }

    DmaBufFrameInfo info{};
    if (frame.native_handle != nullptr) {
        info = *static_cast<const DmaBufFrameInfo*>(frame.native_handle);
    } else {
        info.drm_fourcc = 0; // Caller must supply DmaBufFrameInfo for valid DRM layer format.
        info.num_planes = 1;
        info.planes[0].fd = frame.native_fd;
        info.planes[0].offset = 0;
        info.planes[0].pitch = frame.stride;
        info.planes[0].size = frame.data_size;
    }

    if (info.drm_fourcc == 0 || info.num_planes == 0 ||
        info.num_planes > static_cast<uint32_t>(AV_DRM_MAX_PLANES)) {
        error_out = "Invalid DMA-BUF DRM fourcc or plane count";
        return false;
    }

    auto desc = std::make_unique<AVDRMFrameDescriptor>();
    for (int i = 0; i < AV_DRM_MAX_PLANES; ++i) {
        desc->objects[i].fd = -1;
    }

    desc->nb_objects = static_cast<int>(info.num_planes);
    desc->nb_layers = 1;
    desc->layers[0].format = info.drm_fourcc;
    desc->layers[0].nb_planes = static_cast<int>(info.num_planes);

    for (uint32_t i = 0; i < info.num_planes; ++i) {
        const auto& p = info.planes[i];
        if (p.fd < 0) {
            error_out = "DMA-BUF plane has invalid file descriptor";
            for (int j = 0; j < static_cast<int>(i); ++j) {
                if (desc->objects[j].fd >= 0) {
                    ::close(desc->objects[j].fd);
                    desc->objects[j].fd = -1;
                }
            }
            return false;
        }
        const int dup_fd = ::dup(static_cast<int>(p.fd));
        if (dup_fd < 0) {
            error_out = "dup() failed while importing DMA-BUF plane FD";
            for (int j = 0; j < static_cast<int>(i); ++j) {
                if (desc->objects[j].fd >= 0) {
                    ::close(desc->objects[j].fd);
                    desc->objects[j].fd = -1;
                }
            }
            return false;
        }
        desc->objects[i].fd = dup_fd;
        desc->objects[i].size = static_cast<std::size_t>(p.size);
        desc->objects[i].format_modifier = info.modifier;
        desc->layers[0].planes[i].object_index = static_cast<int>(i);
        desc->layers[0].planes[i].offset = static_cast<ptrdiff_t>(p.offset);
        desc->layers[0].planes[i].pitch = static_cast<ptrdiff_t>(p.pitch);
    }

    AVDRMFrameDescriptor* raw_desc = desc.release();
    detail::AVBufferRefPtr desc_buf(av_buffer_create(reinterpret_cast<uint8_t*>(raw_desc),
                                                     sizeof(AVDRMFrameDescriptor),
                                                     &FreeDrmFrameDescriptor,
                                                     nullptr,
                                                     0));
    if (!desc_buf) {
        FreeDrmFrameDescriptor(nullptr, reinterpret_cast<uint8_t*>(raw_desc));
        error_out = "av_buffer_create failed for AVDRMFrameDescriptor";
        return false;
    }

    detail::AVFramePtr drm_frame(av_frame_alloc());
    if (!drm_frame) {
        error_out = "av_frame_alloc failed for DRM_PRIME import frame";
        return false;
    }
    drm_frame->format = AV_PIX_FMT_DRM_PRIME;
    drm_frame->width = static_cast<int>(frame.width);
    drm_frame->height = static_cast<int>(frame.height);
    drm_frame->data[0] = reinterpret_cast<uint8_t*>(raw_desc);
    drm_frame->buf[0] = desc_buf.release();

    av_frame_unref(&dst_hw_frame);
    dst_hw_frame.format = AV_PIX_FMT_VAAPI;
    dst_hw_frame.width = static_cast<int>(frame.width);
    dst_hw_frame.height = static_cast<int>(frame.height);
    dst_hw_frame.hw_frames_ctx = av_buffer_ref(session.hw_frames_ctx.get());
    if (dst_hw_frame.hw_frames_ctx == nullptr) {
        error_out = "av_buffer_ref(hw_frames_ctx) failed during DMA-BUF import";
        return false;
    }

    const int ret = av_hwframe_map(&dst_hw_frame, drm_frame.get(), AV_HWFRAME_MAP_READ);
    if (ret < 0) {
        av_frame_unref(&dst_hw_frame);
        error_out = "av_hwframe_map(DRM_PRIME -> VAAPI) failed: " + detail::AvErrorString(ret);
        return false;
    }
    return true;
}
#endif

bool ValidateCpuNv12Frame(const core::GpuFrame& frame,
                          const VideoEncoderConfig& config,
                          std::string& error_out) {
    if (frame.format == core::PixelFormat::kD3D11) {
        // Phase 6 (Windows) seam: wrap ID3D11Texture2D* via AV_PIX_FMT_D3D11 hardware frames ctx.
        error_out = "D3D11 zero-copy encoding is scheduled for Phase 6; pass CPU kNv12 frame";
        return false;
    }
    if (frame.format != core::PixelFormat::kNv12) {
        error_out = "Unsupported pixel format; FFmpegVideoEncoder currently expects PixelFormat::kNv12";
        return false;
    }
    if (frame.native_handle == nullptr) {
        error_out = "GpuFrame::native_handle is null";
        return false;
    }
    if (frame.width != config.width || frame.height != config.height) {
        error_out = "Frame dimensions do not match initialized encoder dimensions";
        return false;
    }
    if (frame.stride < frame.width) {
        error_out = "Frame stride is smaller than frame width";
        return false;
    }
    const std::size_t min_bytes =
        static_cast<std::size_t>(frame.stride) * static_cast<std::size_t>(frame.height) * 3U / 2U;
    if (frame.data_size < min_bytes) {
        error_out = "Frame data_size is too small for NV12 planes";
        return false;
    }
    return true;
}

} // namespace

struct FFmpegVideoEncoder::Impl {
    detail::OpenedEncoderSession session{};
    detail::AVFramePtr sw_frame{};
    detail::AVFramePtr hw_frame{};
    detail::AVPacketPtr packet{};
};

FFmpegVideoEncoder::FFmpegVideoEncoder() : impl_(std::make_unique<Impl>()) {}

FFmpegVideoEncoder::~FFmpegVideoEncoder() {
    Shutdown();
}

void FFmpegVideoEncoder::Shutdown() noexcept {
    if (impl_) {
        impl_->packet.reset();
        impl_->hw_frame.reset();
        impl_->sw_frame.reset();
        impl_->session = {};
    }
    active_codec_name_.clear();
    initialized_ = false;
    used_nvenc_fallback_flags_ = false;
    last_dmabuf_rejected_ = false;
    first_frame_ = true;
    frame_index_ = 0;
    keyframe_requested_.store(false, std::memory_order_release);
}

bool FFmpegVideoEncoder::Initialize(uint32_t width,
                                    uint32_t height,
                                    uint32_t fps,
                                    uint32_t bitrate_kbps) {
    VideoEncoderConfig cfg{};
    cfg.width = width;
    cfg.height = height;
    cfg.fps = fps;
    cfg.bitrate_kbps = bitrate_kbps;
    return Initialize(cfg, nullptr);
}

bool FFmpegVideoEncoder::Initialize(const VideoEncoderConfig& config,
                                    const HardwareProber* prober) {
    Shutdown();
    last_error_.clear();
    last_probe_result_ = {};

    if (!config.IsValid()) {
        last_error_ = "Invalid VideoEncoderConfig (require even dimensions >= 16, fps > 0, bitrate_kbps > 0)";
        return false;
    }

    HardwareProber default_prober{};
    const HardwareProber& active_prober = (prober != nullptr) ? *prober : default_prober;
    ProbeResult probe = active_prober.Probe(config);
    last_probe_result_ = probe;
    if (!probe.found) {
        last_error_ = "No usable H.264 encoder found during runtime probing";
        return false;
    }

    detail::OpenedEncoderSession session{};
    std::string open_error;
    if (!detail::OpenEncoderSession(config, probe.params, session, open_error)) {
        last_error_ = open_error;
        return false;
    }

    detail::AVFramePtr sw_frame(av_frame_alloc());
    detail::AVPacketPtr packet(av_packet_alloc());
    if (!sw_frame || !packet) {
        last_error_ = "Failed to allocate AVFrame/AVPacket";
        return false;
    }

    sw_frame->format = AV_PIX_FMT_NV12;
    sw_frame->width = static_cast<int>(config.width);
    sw_frame->height = static_cast<int>(config.height);
    const int buf_ret = av_frame_get_buffer(sw_frame.get(), 32);
    if (buf_ret < 0) {
        last_error_ = "av_frame_get_buffer failed: " + detail::AvErrorString(buf_ret);
        return false;
    }

    detail::AVFramePtr hw_frame{};
    if (session.input_pix_fmt == AV_PIX_FMT_VAAPI) {
        hw_frame.reset(av_frame_alloc());
        if (!hw_frame) {
            last_error_ = "Failed to allocate VA-API AVFrame";
            return false;
        }
    }

    impl_->session = std::move(session);
    impl_->sw_frame = std::move(sw_frame);
    impl_->hw_frame = std::move(hw_frame);
    impl_->packet = std::move(packet);

    config_ = config;
    active_params_ = std::move(probe.params);
    active_backend_ = probe.backend;
    active_codec_name_ = active_params_.codec_name;
    used_nvenc_fallback_flags_ = probe.used_nvenc_fallback_flags;
    first_frame_ = true;
    frame_index_ = 0;
    keyframe_requested_.store(false, std::memory_order_release);
    initialized_ = true;
    return true;
}

void FFmpegVideoEncoder::RequestKeyframe() {
    keyframe_requested_.store(true, std::memory_order_release);
}

bool FFmpegVideoEncoder::SetBitrate(uint32_t bitrate_kbps) {
    if (bitrate_kbps == 0) {
        last_error_ = "Invalid bitrate_kbps (must be > 0)";
        return false;
    }
    if (!initialized_ || !impl_ || !impl_->session.ctx) {
        last_error_ = "FFmpegVideoEncoder is not initialized";
        return false;
    }
    if (config_.bitrate_kbps == bitrate_kbps) {
        return true;
    }

    VideoEncoderConfig new_cfg = config_;
    new_cfg.bitrate_kbps = bitrate_kbps;
    const uint64_t new_bps = new_cfg.BitrateBps();
    const int new_vbv_bits = static_cast<int>(new_cfg.VbvBufferSizeBits());

    // Try fast in-place CBR parameter update on backends that support dynamic rate control.
    if (active_backend_ == VideoEncoderBackend::kNvenc) {
        AVCodecContext* ctx = impl_->session.ctx.get();
        ctx->bit_rate = static_cast<int64_t>(new_bps);
        ctx->rc_max_rate = static_cast<int64_t>(new_bps);
        ctx->rc_min_rate = static_cast<int64_t>(new_bps);
        ctx->rc_buffer_size = new_vbv_bits;
        config_.bitrate_kbps = bitrate_kbps;
        active_params_.bit_rate_bps = static_cast<int64_t>(new_bps);
        active_params_.rc_max_rate_bps = static_cast<int64_t>(new_bps);
        active_params_.rc_min_rate_bps = static_cast<int64_t>(new_bps);
        active_params_.rc_buffer_size_bits = new_vbv_bits;
        return true;
    }

    // Backends like libx264/VA-API bake VBV/CBR options at avcodec_open2(); cleanly re-open
    // the exact active backend with the new bitrate (forces IDR on next frame, never drops portal).
    const VideoEncoderConfig saved_cfg = config_;
    const BuiltEncoderParams saved_params = active_params_;
    const VideoEncoderBackend saved_backend = active_backend_;

    new_cfg.preferred_backend = active_backend_;
    if (Initialize(new_cfg, nullptr)) {
        return true;
    }

    // Best-effort restore of previous bitrate session so streaming continues uninterrupted.
    const std::string reinit_err = last_error_;
    VideoEncoderConfig restore_cfg = saved_cfg;
    restore_cfg.preferred_backend = saved_backend;
    (void)Initialize(restore_cfg, nullptr);
    last_error_ = "SetBitrate re-init failed: " + reinit_err;
    (void)saved_params;
    return false;
}

bool FFmpegVideoEncoder::Encode(const core::GpuFrame& frame, core::EncodedPacket& out_pkt) {
    out_pkt = {};
    last_dmabuf_rejected_ = false;
    if (!initialized_ || !impl_ || !impl_->session.ctx) {
        last_error_ = "FFmpegVideoEncoder is not initialized";
        return false;
    }

    const bool force_idr =
        first_frame_ || keyframe_requested_.exchange(false, std::memory_order_acq_rel);
    AVFrame* submit_frame = nullptr;

    if (frame.format == core::PixelFormat::kDmaBuf) {
#ifdef __linux__
        if (!impl_->hw_frame) {
            impl_->hw_frame.reset(av_frame_alloc());
            if (!impl_->hw_frame) {
                last_dmabuf_rejected_ = true;
                last_error_ = "Failed to allocate VA-API AVFrame for DMA-BUF import";
                return false;
            }
        }
        std::string import_error;
        if (!ImportDmaBufToVaapiFrame(
                frame, config_, impl_->session, *impl_->hw_frame, import_error)) {
            last_dmabuf_rejected_ = true;
            last_error_ = import_error;
            if (force_idr) {
                keyframe_requested_.store(true, std::memory_order_release);
            }
            return false;
        }
        submit_frame = impl_->hw_frame.get();
#else
        last_dmabuf_rejected_ = true;
        last_error_ = "DMA-BUF zero-copy import is only supported on Linux";
        if (force_idr) {
            keyframe_requested_.store(true, std::memory_order_release);
        }
        return false;
#endif
    } else {
        std::string validation_error;
        if (!ValidateCpuNv12Frame(frame, config_, validation_error)) {
            last_error_ = validation_error;
            if (force_idr) {
                keyframe_requested_.store(true, std::memory_order_release);
            }
            return false;
        }

        const int writable_ret = av_frame_make_writable(impl_->sw_frame.get());
        if (writable_ret < 0) {
            last_error_ = "av_frame_make_writable failed: " + detail::AvErrorString(writable_ret);
            return false;
        }

        CopyNv12ToFrame(frame, *impl_->sw_frame);
        submit_frame = impl_->sw_frame.get();

        if (impl_->session.input_pix_fmt == AV_PIX_FMT_VAAPI) {
            av_frame_unref(impl_->hw_frame.get());
            int ret =
                av_hwframe_get_buffer(impl_->session.hw_frames_ctx.get(), impl_->hw_frame.get(), 0);
            if (ret < 0) {
                last_error_ = "av_hwframe_get_buffer(VAAPI) failed: " + detail::AvErrorString(ret);
                return false;
            }
            ret = av_hwframe_transfer_data(impl_->hw_frame.get(), impl_->sw_frame.get(), 0);
            if (ret < 0) {
                last_error_ =
                    "av_hwframe_transfer_data(VAAPI) failed: " + detail::AvErrorString(ret);
                return false;
            }
            submit_frame = impl_->hw_frame.get();
        }
    }

    submit_frame->pts = frame_index_++;
    if (force_idr) {
        submit_frame->pict_type = AV_PICTURE_TYPE_I;
#ifdef AV_FRAME_FLAG_KEY
        submit_frame->flags |= AV_FRAME_FLAG_KEY;
#else
        submit_frame->key_frame = 1;
#endif
    } else {
        submit_frame->pict_type = AV_PICTURE_TYPE_NONE;
#ifdef AV_FRAME_FLAG_KEY
        submit_frame->flags &= ~AV_FRAME_FLAG_KEY;
#else
        submit_frame->key_frame = 0;
#endif
    }

    const int send_ret = avcodec_send_frame(impl_->session.ctx.get(), submit_frame);
    if (send_ret < 0) {
        if (frame.format == core::PixelFormat::kDmaBuf) {
            last_dmabuf_rejected_ = true;
        }
        last_error_ = "avcodec_send_frame failed: " + detail::AvErrorString(send_ret);
        return false;
    }

    av_packet_unref(impl_->packet.get());
    const int recv_ret = avcodec_receive_packet(impl_->session.ctx.get(), impl_->packet.get());
    if (recv_ret < 0) {
        last_error_ = "avcodec_receive_packet failed: " + detail::AvErrorString(recv_ret);
        return false;
    }

    first_frame_ = false;
    const std::size_t pkt_size = static_cast<std::size_t>(impl_->packet->size);
    out_pkt.annexb_data.assign(impl_->packet->data, impl_->packet->data + pkt_size);
    out_pkt.pts_us = frame.pts_us;
    out_pkt.frame_id = frame.frame_id;

    const AccessUnitSummary summary = InspectAccessUnit(out_pkt.annexb_data);
    out_pkt.is_keyframe = ((impl_->packet->flags & AV_PKT_FLAG_KEY) != 0) || summary.has_idr;

    av_packet_unref(impl_->packet.get());

    // Mandatory LG webOS Phase 0 guardrail: verify emitted SPS matches requested profile-level-id.
    if (config_.strict_profile_check && summary.sps_profile_level.valid &&
        !summary.sps_profile_level.MatchesProfileLevelId(active_params_.expected_profile_level_id)) {
        last_error_ = "Encoded SPS profile-level-id mismatch: got " +
                      summary.sps_profile_level.ToHexString() + ", expected compatible with " +
                      active_params_.expected_profile_level_id;
        return false;
    }

    return true;
}

} // namespace llgss::codec
