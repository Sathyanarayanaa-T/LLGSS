#include "platform/linux/pipewire_audio_capture.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/audio/raw.h>
#include <spa/param/format.h>
#include <spa/pod/builder.h>
#include <spa/utils/result.h>

#include "core/clock.hpp"

namespace llgss::platform::linux_cap {
namespace {

constexpr std::size_t kMaxPendingAudioFrames = 16;
constexpr uint64_t kAudioPtsReanchorThresholdUs = 50000ULL; // Re-anchor on >50 ms stall/underrun

int16_t FloatToS16(float s) noexcept {
    if (!std::isfinite(s)) {
        return 0;
    }
    const float clamped = std::clamp(s, -1.0f, 1.0f);
    return static_cast<int16_t>(std::lrintf(clamped * 32767.0f));
}

bool EndsWith(const std::string& str, const char* suffix) {
    const std::size_t len = std::strlen(suffix);
    return str.size() >= len && str.compare(str.size() - len, len, suffix) == 0;
}

} // namespace

struct PipeWireAudioCapture::Impl {
    PipeWireAudioCapture* owner = nullptr;
    struct pw_thread_loop* loop = nullptr;
    struct pw_context* context = nullptr;
    struct pw_core* core = nullptr;
    struct pw_stream* stream = nullptr;
    struct spa_hook core_listener{};
    struct spa_hook stream_listener{};

    mutable std::mutex info_mutex;
    uint32_t sample_rate = 48000;
    uint16_t channels = 2;
    bool using_float32 = true;
    bool format_supported = true;
    bool logged_first_buffer = false;
    bool logged_format_mismatch = false;
    std::vector<int16_t> accum_pcm;
    uint64_t next_frame_pts_us_ = 0;

    void PushCompletedFrames() {
        const std::size_t samples_per_frame =
            static_cast<std::size_t>(owner->format_.frame_samples) * owner->format_.channels;
        if (samples_per_frame == 0) {
            accum_pcm.clear();
            next_frame_pts_us_ = 0;
            return;
        }

        const uint64_t now_us = core::NowUs();
        const uint64_t frame_duration_us =
            (static_cast<uint64_t>(owner->format_.frame_samples) * 1000000ULL) /
            std::max<uint32_t>(owner->format_.sample_rate, 1U);

        // Anchor to monotonic clock on start or after an underrun/stall, then advance
        // by exact sample duration so multiple frames sliced from one PipeWire quantum
        // (e.g. 1024 samples -> 2x480) get distinct, evenly spaced RTP timestamps.
        if (next_frame_pts_us_ == 0 ||
            now_us > next_frame_pts_us_ + kAudioPtsReanchorThresholdUs ||
            next_frame_pts_us_ > now_us + kAudioPtsReanchorThresholdUs) {
            next_frame_pts_us_ = now_us;
        }

        while (accum_pcm.size() >= samples_per_frame) {
            core::AudioFrame frame;
            frame.pcm_s16.assign(accum_pcm.begin(),
                                 accum_pcm.begin() + static_cast<std::ptrdiff_t>(samples_per_frame));
            accum_pcm.erase(accum_pcm.begin(),
                            accum_pcm.begin() + static_cast<std::ptrdiff_t>(samples_per_frame));
            frame.pts_us = next_frame_pts_us_;
            next_frame_pts_us_ += frame_duration_us;
            frame.sample_rate = owner->format_.sample_rate;
            frame.channels = owner->format_.channels;
            frame.num_samples = owner->format_.frame_samples;

            std::lock_guard<std::mutex> lock(owner->frame_mutex_);
            if (owner->stopping_) {
                return;
            }
            while (owner->frame_queue_.size() >= kMaxPendingAudioFrames) {
                owner->frame_queue_.pop_front();
                owner->frames_dropped_.fetch_add(1, std::memory_order_relaxed);
            }
            owner->frame_queue_.push_back(std::move(frame));
            owner->frames_captured_.fetch_add(1, std::memory_order_relaxed);
            owner->frame_cv_.notify_one();
        }
    }

    void HandleCoreError(uint32_t id, int seq, int res, const char* message) {
        (void)id;
        (void)seq;
        std::lock_guard<std::mutex> lock(owner->error_mutex_);
        owner->last_error_ = std::string("PipeWire audio core error (") + std::to_string(res) +
                             "): " + (message != nullptr ? message : spa_strerror(res));
    }

    void HandleParamChanged(uint32_t id, const struct spa_pod* param) {
        if (param == nullptr || id != SPA_PARAM_Format) {
            return;
        }

        struct spa_audio_info info{};
        if (spa_format_parse(param, &info.media_type, &info.media_subtype) < 0) {
            return;
        }
        if (info.media_type != SPA_MEDIA_TYPE_audio ||
            info.media_subtype != SPA_MEDIA_SUBTYPE_raw) {
            return;
        }
        if (spa_format_audio_raw_parse(param, &info.info.raw) < 0) {
            return;
        }

        const bool is_f32 = (info.info.raw.format == SPA_AUDIO_FORMAT_F32);
        const bool is_s16 = (info.info.raw.format == SPA_AUDIO_FORMAT_S16);
        const bool ok = (is_f32 || is_s16) &&
                        info.info.raw.rate == owner->format_.sample_rate &&
                        info.info.raw.channels == owner->format_.channels;

        std::cout << "[llgss][pw-audio] format: "
                  << (is_f32 ? "F32" : (is_s16 ? "S16" : ("other(" + std::to_string(info.info.raw.format) + ")")))
                  << " rate=" << info.info.raw.rate
                  << " ch=" << info.info.raw.channels
                  << (ok ? "" : " [UNSUPPORTED]") << '\n';
        std::cout.flush();

        std::lock_guard<std::mutex> lock(info_mutex);
        sample_rate = info.info.raw.rate;
        channels = static_cast<uint16_t>(info.info.raw.channels);
        using_float32 = is_f32;
        format_supported = ok;
    }

    void HandleProcess() {
        if (stream == nullptr) {
            return;
        }
        struct pw_buffer* pw_buf = pw_stream_dequeue_buffer(stream);
        if (pw_buf == nullptr) {
            return;
        }
        struct spa_buffer* spa_buf = pw_buf->buffer;
        if (spa_buf == nullptr || spa_buf->n_datas == 0 ||
            spa_buf->datas[0].data == nullptr || spa_buf->datas[0].chunk == nullptr) {
            pw_stream_queue_buffer(stream, pw_buf);
            return;
        }

        const auto& d0 = spa_buf->datas[0];
        const uint8_t* ptr = static_cast<const uint8_t*>(d0.data) + d0.chunk->offset;
        const std::size_t n_bytes = d0.chunk->size;

        bool is_f32 = true;
        bool supported = true;
        uint16_t ch = owner->format_.channels;
        {
            std::lock_guard<std::mutex> lock(info_mutex);
            is_f32 = using_float32;
            supported = format_supported;
            ch = channels > 0 ? channels : owner->format_.channels;
        }

        if (!supported || ch != owner->format_.channels) {
            if (!logged_format_mismatch) {
                logged_format_mismatch = true;
                std::cerr << "[llgss][pw-audio] dropping audio buffer due to unsupported negotiated format\n";
            }
            pw_stream_queue_buffer(stream, pw_buf);
            return;
        }

        const std::size_t sample_bytes = is_f32 ? sizeof(float) : sizeof(int16_t);
        const std::size_t frame_bytes = sample_bytes * ch;
        const std::size_t n_frames = frame_bytes > 0 ? (n_bytes / frame_bytes) : 0;
        const std::size_t n_samples = n_frames * ch;

        if (!logged_first_buffer && n_frames > 0) {
            logged_first_buffer = true;
            std::cout << "[llgss][pw-audio] first buffer: bytes=" << n_bytes
                      << " frames=" << n_frames
                      << " ch=" << ch
                      << " fmt=" << (is_f32 ? "F32" : "S16") << '\n';
            std::cout.flush();
        }

        if (is_f32) {
            const auto* floats = reinterpret_cast<const float*>(ptr);
            accum_pcm.reserve(accum_pcm.size() + n_samples);
            for (std::size_t i = 0; i < n_samples; ++i) {
                accum_pcm.push_back(FloatToS16(floats[i]));
            }
        } else {
            const auto* samples = reinterpret_cast<const int16_t*>(ptr);
            accum_pcm.insert(accum_pcm.end(), samples, samples + n_samples);
        }

        pw_stream_queue_buffer(stream, pw_buf);
        PushCompletedFrames();
    }

    static void OnCoreError(void* data, uint32_t id, int seq, int res, const char* message) {
        static_cast<Impl*>(data)->HandleCoreError(id, seq, res, message);
    }

    static void OnParamChanged(void* data, uint32_t id, const struct spa_pod* param) {
        static_cast<Impl*>(data)->HandleParamChanged(id, param);
    }

    static void OnProcess(void* data) {
        static_cast<Impl*>(data)->HandleProcess();
    }
};

PipeWireAudioCapture::PipeWireAudioCapture(PipeWireAudioCaptureOptions options)
    : options_(std::move(options)) {}

PipeWireAudioCapture::~PipeWireAudioCapture() {
    Stop();
}

bool PipeWireAudioCapture::Initialize(const core::AudioFormat& format) {
    Stop();

    {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        stopping_ = false;
        frame_queue_.clear();
    }
    {
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_.clear();
    }

    format_ = format;
    if (format_.sample_rate == 0) format_.sample_rate = 48000;
    if (format_.channels == 0) format_.channels = 2;
    if (format_.frame_samples == 0) format_.frame_samples = 480;

    frames_captured_.store(0, std::memory_order_release);
    frames_dropped_.store(0, std::memory_order_release);

    auto impl = std::make_unique<Impl>();
    impl->owner = this;
    impl->sample_rate = format_.sample_rate;
    impl->channels = format_.channels;

    pw_init(nullptr, nullptr);

    impl->loop = pw_thread_loop_new("llgss-pw-audio", nullptr);
    if (impl->loop == nullptr) {
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_ = "pw_thread_loop_new failed for audio";
        return false;
    }

    impl->context = pw_context_new(pw_thread_loop_get_loop(impl->loop), nullptr, 0);
    if (impl->context == nullptr) {
        pw_thread_loop_destroy(impl->loop);
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_ = "pw_context_new failed for audio";
        return false;
    }

    auto destroy_partial = [&impl]() {
        if (impl->stream != nullptr) {
            pw_stream_destroy(impl->stream);
            impl->stream = nullptr;
        }
        if (impl->core != nullptr) {
            pw_core_disconnect(impl->core);
            impl->core = nullptr;
        }
        if (impl->context != nullptr) {
            pw_context_destroy(impl->context);
            impl->context = nullptr;
        }
        if (impl->loop != nullptr) {
            pw_thread_loop_destroy(impl->loop);
            impl->loop = nullptr;
        }
    };

    impl->core = pw_context_connect(impl->context, nullptr, 0);
    if (impl->core == nullptr) {
        destroy_partial();
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_ = "pw_context_connect failed for audio (is PipeWire running?)";
        return false;
    }

    static const struct pw_core_events kCoreEvents = {
        PW_VERSION_CORE_EVENTS,
        nullptr,
        nullptr,
        nullptr,
        &Impl::OnCoreError,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
    };
    pw_core_add_listener(impl->core, &impl->core_listener, &kCoreEvents, impl.get());

    const bool is_monitor_source = EndsWith(options_.target_node, ".monitor");
    const bool capture_sink = options_.capture_sink && !is_monitor_source;

    struct pw_properties* props = pw_properties_new(
        PW_KEY_MEDIA_TYPE,
        "Audio",
        PW_KEY_MEDIA_CATEGORY,
        "Capture",
        PW_KEY_MEDIA_ROLE,
        "Game",
        PW_KEY_STREAM_CAPTURE_SINK,
        capture_sink ? "true" : "false",
        nullptr);

    const std::string latency_val =
        std::to_string(format_.frame_samples) + "/" + std::to_string(format_.sample_rate);
    pw_properties_set(props, PW_KEY_NODE_LATENCY, latency_val.c_str());

    if (!options_.target_node.empty()) {
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, options_.target_node.c_str());
    }

    impl->stream = pw_stream_new(impl->core, "llgss-audio-capture", props);
    if (impl->stream == nullptr) {
        destroy_partial();
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_ = "pw_stream_new failed for audio";
        return false;
    }

    static const struct pw_stream_events kStreamEvents = {
        PW_VERSION_STREAM_EVENTS,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        &Impl::OnParamChanged,
        nullptr,
        nullptr,
        &Impl::OnProcess,
        nullptr,
        nullptr,
        nullptr,
    };
    pw_stream_add_listener(impl->stream, &impl->stream_listener, &kStreamEvents, impl.get());

    alignas(8) uint8_t pod_buf[1024]{};
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    struct spa_pod_frame obj_frame{};
    spa_pod_builder_push_object(&b, &obj_frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_prop(&b, SPA_FORMAT_mediaType, 0);
    spa_pod_builder_id(&b, SPA_MEDIA_TYPE_audio);
    spa_pod_builder_prop(&b, SPA_FORMAT_mediaSubtype, 0);
    spa_pod_builder_id(&b, SPA_MEDIA_SUBTYPE_raw);

    {
        struct spa_pod_frame fmt_choice{};
        spa_pod_builder_prop(&b, SPA_FORMAT_AUDIO_format, 0);
        spa_pod_builder_push_choice(&b, &fmt_choice, SPA_CHOICE_Enum, 0);
        spa_pod_builder_id(&b, SPA_AUDIO_FORMAT_S16);
        spa_pod_builder_id(&b, SPA_AUDIO_FORMAT_S16);
        spa_pod_builder_id(&b, SPA_AUDIO_FORMAT_F32);
        spa_pod_builder_pop(&b, &fmt_choice);
    }

    spa_pod_builder_prop(&b, SPA_FORMAT_AUDIO_rate, 0);
    spa_pod_builder_int(&b, static_cast<int32_t>(format_.sample_rate));

    spa_pod_builder_prop(&b, SPA_FORMAT_AUDIO_channels, 0);
    spa_pod_builder_int(&b, static_cast<int32_t>(format_.channels));

    const struct spa_pod* param =
        static_cast<const struct spa_pod*>(spa_pod_builder_pop(&b, &obj_frame));

    const auto flags = static_cast<enum pw_stream_flags>(
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS);
    const int rc = pw_stream_connect(impl->stream,
                                     PW_DIRECTION_INPUT,
                                     PW_ID_ANY,
                                     flags,
                                     &param,
                                     1);
    if (rc < 0) {
        destroy_partial();
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_ = std::string("pw_stream_connect failed for audio: ") + spa_strerror(rc);
        return false;
    }

    if (pw_thread_loop_start(impl->loop) < 0) {
        destroy_partial();
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_ = "pw_thread_loop_start failed for audio";
        return false;
    }

    impl_ = std::move(impl);
    initialized_.store(true, std::memory_order_release);
    return true;
}

bool PipeWireAudioCapture::AcquireFrame(core::AudioFrame& out_frame, uint32_t timeout_ms) {
    out_frame = {};
    std::unique_lock<std::mutex> lock(frame_mutex_);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    frame_cv_.wait_until(lock, deadline, [this]() {
        return stopping_ || !frame_queue_.empty();
    });
    if (stopping_ || frame_queue_.empty()) {
        return false;
    }
    out_frame = std::move(frame_queue_.front());
    frame_queue_.pop_front();
    return true;
}

void PipeWireAudioCapture::Stop() noexcept {
    {
        std::lock_guard<std::mutex> lock(frame_mutex_);
        stopping_ = true;
        frame_cv_.notify_all();
    }

    initialized_.store(false, std::memory_order_release);

    if (impl_) {
        if (impl_->loop != nullptr) {
            pw_thread_loop_lock(impl_->loop);
            if (impl_->stream != nullptr) {
                pw_stream_destroy(impl_->stream);
                impl_->stream = nullptr;
            }
            if (impl_->core != nullptr) {
                pw_core_disconnect(impl_->core);
                impl_->core = nullptr;
            }
            pw_thread_loop_unlock(impl_->loop);
            pw_thread_loop_stop(impl_->loop);
        }
        if (impl_->context != nullptr) {
            pw_context_destroy(impl_->context);
            impl_->context = nullptr;
        }
        if (impl_->loop != nullptr) {
            pw_thread_loop_destroy(impl_->loop);
            impl_->loop = nullptr;
        }
        impl_.reset();
    }

    std::lock_guard<std::mutex> lock(frame_mutex_);
    frame_queue_.clear();
}

PipeWireAudioStats PipeWireAudioCapture::Stats() const {
    PipeWireAudioStats s;
    s.frames_captured = frames_captured_.load(std::memory_order_relaxed);
    s.frames_dropped = frames_dropped_.load(std::memory_order_relaxed);
    s.sample_rate = format_.sample_rate;
    s.channels = format_.channels;
    if (impl_) {
        std::lock_guard<std::mutex> lock(impl_->info_mutex);
        s.sample_rate = impl_->sample_rate;
        s.channels = impl_->channels;
        s.using_float32 = impl_->using_float32;
    }
    return s;
}

std::string PipeWireAudioCapture::last_error() const {
    std::lock_guard<std::mutex> lock(error_mutex_);
    return last_error_;
}

} // namespace llgss::platform::linux_cap
