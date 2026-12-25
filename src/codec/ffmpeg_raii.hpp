#pragma once

#include <array>
#include <memory>
#include <string>

#include "codec/encoder_config.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
}

namespace llgss::codec::detail {

struct AVCodecContextDeleter {
    void operator()(AVCodecContext* ctx) const noexcept {
        if (ctx != nullptr) {
            avcodec_free_context(&ctx);
        }
    }
};

struct AVFrameDeleter {
    void operator()(AVFrame* frame) const noexcept {
        if (frame != nullptr) {
            av_frame_free(&frame);
        }
    }
};

struct AVPacketDeleter {
    void operator()(AVPacket* pkt) const noexcept {
        if (pkt != nullptr) {
            av_packet_free(&pkt);
        }
    }
};

struct AVBufferRefDeleter {
    void operator()(AVBufferRef* ref) const noexcept {
        if (ref != nullptr) {
            av_buffer_unref(&ref);
        }
    }
};

struct AVDictionaryDeleter {
    void operator()(AVDictionary* dict) const noexcept {
        if (dict != nullptr) {
            av_dict_free(&dict);
        }
    }
};

using AVCodecContextPtr = std::unique_ptr<AVCodecContext, AVCodecContextDeleter>;
using AVFramePtr = std::unique_ptr<AVFrame, AVFrameDeleter>;
using AVPacketPtr = std::unique_ptr<AVPacket, AVPacketDeleter>;
using AVBufferRefPtr = std::unique_ptr<AVBufferRef, AVBufferRefDeleter>;
using AVDictionaryPtr = std::unique_ptr<AVDictionary, AVDictionaryDeleter>;

inline std::string AvErrorString(int errnum) {
    std::array<char, AV_ERROR_MAX_STRING_SIZE> buf{};
    av_strerror(errnum, buf.data(), buf.size());
    return std::string(buf.data());
}

/// Opens an FFmpeg encoder context according to `config` and `params`.
/// All FFmpeg objects are RAII-managed so error paths leak zero resources.
struct OpenedEncoderSession {
    AVCodecContextPtr ctx;
    AVBufferRefPtr hw_device_ctx;
    AVBufferRefPtr hw_frames_ctx;
    AVPixelFormat input_pix_fmt = AV_PIX_FMT_NV12;
};

inline bool OpenEncoderSession(const VideoEncoderConfig& config,
                               const BuiltEncoderParams& params,
                               OpenedEncoderSession& out_session,
                               std::string& error_out) {
    out_session = {};

    const AVCodec* codec = avcodec_find_encoder_by_name(params.codec_name.c_str());
    if (codec == nullptr) {
        error_out = "FFmpeg encoder not found: " + params.codec_name;
        return false;
    }

    AVCodecContextPtr ctx(avcodec_alloc_context3(codec));
    if (!ctx) {
        error_out = "avcodec_alloc_context3 failed for " + params.codec_name;
        return false;
    }

    ctx->width = static_cast<int>(config.width);
    ctx->height = static_cast<int>(config.height);
    ctx->time_base = AVRational{1, static_cast<int>(config.fps)};
    ctx->framerate = AVRational{static_cast<int>(config.fps), 1};
    ctx->bit_rate = params.bit_rate_bps;
    ctx->rc_max_rate = params.rc_max_rate_bps;
    ctx->rc_min_rate = params.rc_min_rate_bps;
    ctx->rc_buffer_size = params.rc_buffer_size_bits;
    ctx->max_b_frames = params.max_b_frames;
    ctx->gop_size = params.gop_size;
    ctx->keyint_min = params.keyint_min;
    ctx->profile = params.profile_av;
    ctx->level = params.level_idc;
    ctx->colorspace = AVCOL_SPC_BT709;
    ctx->color_primaries = AVCOL_PRI_BT709;
    ctx->color_trc = AVCOL_TRC_BT709;
    ctx->color_range = AVCOL_RANGE_MPEG;

    // Emit Annex-B inline SPS/PPS rather than out-of-band extradata where supported.
    ctx->flags &= ~AV_CODEC_FLAG_GLOBAL_HEADER;
#ifdef AV_CODEC_FLAG_LOW_DELAY
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
#endif

    if (params.backend == VideoEncoderBackend::kVaapi) {
        AVBufferRef* raw_hw_dev = nullptr;
        const char* dev_path = config.vaapi_device.empty() ? nullptr : config.vaapi_device.c_str();
        int ret = av_hwdevice_ctx_create(&raw_hw_dev, AV_HWDEVICE_TYPE_VAAPI, dev_path, nullptr, 0);
        if (ret < 0 || raw_hw_dev == nullptr) {
            error_out = "av_hwdevice_ctx_create(VAAPI) failed: " + AvErrorString(ret);
            return false;
        }
        out_session.hw_device_ctx.reset(raw_hw_dev);

        AVBufferRefPtr hw_frames(av_hwframe_ctx_alloc(out_session.hw_device_ctx.get()));
        if (!hw_frames) {
            error_out = "av_hwframe_ctx_alloc(VAAPI) failed";
            return false;
        }
        auto* frames_ctx = reinterpret_cast<AVHWFramesContext*>(hw_frames->data);
        frames_ctx->format = AV_PIX_FMT_VAAPI;
        frames_ctx->sw_format = AV_PIX_FMT_NV12;
        frames_ctx->width = static_cast<int>(config.width);
        frames_ctx->height = static_cast<int>(config.height);
        frames_ctx->initial_pool_size = 4;

        ret = av_hwframe_ctx_init(hw_frames.get());
        if (ret < 0) {
            error_out = "av_hwframe_ctx_init(VAAPI) failed: " + AvErrorString(ret);
            return false;
        }
        out_session.hw_frames_ctx = std::move(hw_frames);

        ctx->pix_fmt = AV_PIX_FMT_VAAPI;
        ctx->hw_frames_ctx = av_buffer_ref(out_session.hw_frames_ctx.get());
        if (ctx->hw_frames_ctx == nullptr) {
            error_out = "av_buffer_ref(hw_frames_ctx) failed";
            return false;
        }
        out_session.input_pix_fmt = AV_PIX_FMT_VAAPI;
    } else {
        ctx->pix_fmt = AV_PIX_FMT_NV12;
        out_session.input_pix_fmt = AV_PIX_FMT_NV12;
    }

    AVDictionary* raw_dict = nullptr;
    for (const CodecOption& opt : params.options) {
        av_dict_set(&raw_dict, opt.key.c_str(), opt.value.c_str(), 0);
    }
    AVDictionaryPtr dict(raw_dict);

    AVDictionary* open_dict = dict.release();
    const int ret = avcodec_open2(ctx.get(), codec, &open_dict);
    dict.reset(open_dict);
    if (ret < 0) {
        error_out = "avcodec_open2(" + params.codec_name + ") failed: " + AvErrorString(ret);
        return false;
    }

    out_session.ctx = std::move(ctx);
    return true;
}

} // namespace llgss::codec::detail
