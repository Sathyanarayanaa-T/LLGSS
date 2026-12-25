#include "platform/linux/pipewire_video_capture.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <iostream>
#include <vector>

#include <drm_fourcc.h>
#include <pipewire/pipewire.h>
#include <spa/buffer/buffer.h>
#include <spa/param/format.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/raw.h>
#include <spa/pod/builder.h>
#include <spa/pod/pod.h>
#include <spa/utils/result.h>

#include "core/clock.hpp"

namespace llgss::platform::linux_cap {
namespace {

constexpr std::size_t kMaxPendingFrames = 2;

struct DmaBufFramePayload {
    codec::DmaBufFrameInfo info{};
    std::array<UniqueFd, codec::kMaxDmaBufPlanes> owned_fds{};
};

void DestroyDmaBufPayload(void* native_handle, int64_t, void* context) noexcept {
    (void)native_handle;
    auto* payload = static_cast<DmaBufFramePayload*>(context);
    delete payload;
}

struct CpuNv12Payload {
    std::vector<uint8_t> bytes;
};

void DestroyCpuNv12Payload(void* native_handle, int64_t, void* context) noexcept {
    (void)native_handle;
    auto* payload = static_cast<CpuNv12Payload*>(context);
    delete payload;
}

uint32_t KindToRawSpaFormat(SpaVideoFormatKind kind) noexcept {
    switch (kind) {
        case SpaVideoFormatKind::kNv12: return SPA_VIDEO_FORMAT_NV12;
        case SpaVideoFormatKind::kBgra: return SPA_VIDEO_FORMAT_BGRA;
        case SpaVideoFormatKind::kBgrx: return SPA_VIDEO_FORMAT_BGRx;
        case SpaVideoFormatKind::kRgba: return SPA_VIDEO_FORMAT_RGBA;
        case SpaVideoFormatKind::kRgbx: return SPA_VIDEO_FORMAT_RGBx;
        case SpaVideoFormatKind::kArgb: return SPA_VIDEO_FORMAT_ARGB;
        case SpaVideoFormatKind::kXrgb: return SPA_VIDEO_FORMAT_xRGB;
        case SpaVideoFormatKind::kUnknown: return SPA_VIDEO_FORMAT_UNKNOWN;
    }
    return SPA_VIDEO_FORMAT_UNKNOWN;
}

std::vector<uint64_t> BuildCandidateModifiers(const PipeWireVideoCaptureOptions& opts,
                                              const std::vector<uint64_t>& rejected) {
    std::vector<uint64_t> raw = opts.extra_modifiers;
    raw.push_back(kDrmFormatModLinear);
    if (opts.allow_implicit_invalid) {
        raw.push_back(kDrmFormatModInvalid);
    }
    return FilterValidDmaBufModifiers(raw, rejected, opts.allow_implicit_invalid);
}

// Build a SPA format object POD cleanly without C99 compound literals.
const struct spa_pod* BuildVideoFormatPodClean(struct spa_pod_builder* b,
                                               SpaVideoFormatKind single_format,
                                               const core::DisplayTarget& target,
                                               const std::vector<uint64_t>* modifiers,
                                               bool dont_fixate,
                                               std::optional<uint64_t> fixated_modifier) {
    struct spa_pod_frame obj_frame{};
    spa_pod_builder_push_object(b, &obj_frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);

    spa_pod_builder_prop(b, SPA_FORMAT_mediaType, 0);
    spa_pod_builder_id(b, SPA_MEDIA_TYPE_video);

    spa_pod_builder_prop(b, SPA_FORMAT_mediaSubtype, 0);
    spa_pod_builder_id(b, SPA_MEDIA_SUBTYPE_raw);

    if (single_format != SpaVideoFormatKind::kUnknown) {
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_format, 0);
        spa_pod_builder_id(b, KindToRawSpaFormat(single_format));
    } else {
        struct spa_pod_frame fmt_choice{};
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_format, 0);
        spa_pod_builder_push_choice(b, &fmt_choice, SPA_CHOICE_Enum, 0);
        spa_pod_builder_id(b, SPA_VIDEO_FORMAT_NV12);
        spa_pod_builder_id(b, SPA_VIDEO_FORMAT_NV12);
        spa_pod_builder_id(b, SPA_VIDEO_FORMAT_BGRx);
        spa_pod_builder_id(b, SPA_VIDEO_FORMAT_BGRA);
        spa_pod_builder_id(b, SPA_VIDEO_FORMAT_RGBx);
        spa_pod_builder_id(b, SPA_VIDEO_FORMAT_RGBA);
        spa_pod_builder_id(b, SPA_VIDEO_FORMAT_xRGB);
        spa_pod_builder_id(b, SPA_VIDEO_FORMAT_ARGB);
        spa_pod_builder_pop(b, &fmt_choice);
    }

    if (fixated_modifier.has_value()) {
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
        spa_pod_builder_long(b, static_cast<int64_t>(*fixated_modifier));
    } else if (modifiers != nullptr && !modifiers->empty()) {
        const uint32_t flags =
            SPA_POD_PROP_FLAG_MANDATORY | (dont_fixate ? SPA_POD_PROP_FLAG_DONT_FIXATE : 0U);
        struct spa_pod_frame mod_choice{};
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, flags);
        spa_pod_builder_push_choice(b, &mod_choice, SPA_CHOICE_Enum, 0);
        spa_pod_builder_long(b, static_cast<int64_t>(modifiers->front()));
        for (uint64_t mod : *modifiers) {
            spa_pod_builder_long(b, static_cast<int64_t>(mod));
        }
        spa_pod_builder_pop(b, &mod_choice);
    }

    {
        struct spa_pod_frame rect_choice{};
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_size, 0);
        spa_pod_builder_push_choice(b, &rect_choice, SPA_CHOICE_Range, 0);
        spa_pod_builder_rectangle(b, target.width, target.height);
        spa_pod_builder_rectangle(b, 16U, 16U);
        spa_pod_builder_rectangle(b, 7680U, 4320U);
        spa_pod_builder_pop(b, &rect_choice);
    }

    {
        const uint32_t fps = target.fps > 0 ? target.fps : 60U;
        struct spa_pod_frame fps_choice{};
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_framerate, 0);
        spa_pod_builder_push_choice(b, &fps_choice, SPA_CHOICE_Range, 0);
        spa_pod_builder_fraction(b, fps, 1U);
        // Allow 0/1 variable/damage-driven framerate offered by Wayland ScreenCast portals.
        spa_pod_builder_fraction(b, 0U, 1U);
        spa_pod_builder_fraction(b, 240U, 1U);
        spa_pod_builder_pop(b, &fps_choice);
    }

    {
        const uint32_t fps = target.fps > 0 ? target.fps : 60U;
        struct spa_pod_frame max_fps_choice{};
        spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_maxFramerate, 0);
        spa_pod_builder_push_choice(b, &max_fps_choice, SPA_CHOICE_Range, 0);
        spa_pod_builder_fraction(b, fps, 1U);
        spa_pod_builder_fraction(b, 0U, 1U);
        spa_pod_builder_fraction(b, 240U, 1U);
        spa_pod_builder_pop(b, &max_fps_choice);
    }

    return static_cast<const struct spa_pod*>(spa_pod_builder_pop(b, &obj_frame));
}

} // namespace

struct PipeWireVideoCapture::Impl {
    PipeWireVideoCapture* owner = nullptr;
    core::DisplayTarget target{};
    struct pw_thread_loop* loop = nullptr;
    struct pw_context* context = nullptr;
    struct pw_core* core = nullptr;
    struct pw_stream* stream = nullptr;
    struct spa_hook core_listener{};
    struct spa_hook stream_listener{};
    bool pw_initialized = false;
    bool logged_first_frame = false;
    bool logged_process_drop = false;

    mutable std::mutex meta_mutex;
    SpaVideoFormatKind negotiated_format = SpaVideoFormatKind::kUnknown;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t negotiated_modifier = kDrmFormatModInvalid;
    bool using_dmabuf_params = false;

    void PushFrame(core::GpuFrame&& frame) {
        std::lock_guard<std::mutex> lock(owner->frame_mutex_);
        if (owner->stopping_) {
            return;
        }
        while (owner->frame_queue_.size() >= kMaxPendingFrames) {
            owner->frame_queue_.pop_front();
            owner->dropped_frames_.fetch_add(1, std::memory_order_relaxed);
        }
        owner->frame_queue_.push_back(std::move(frame));
        owner->frame_cv_.notify_one();
    }

    void UpdateStreamParams(bool allow_dmabuf,
                            std::optional<uint64_t> fixated_modifier,
                            SpaVideoFormatKind fixated_format) {
        if (stream == nullptr) {
            return;
        }

        alignas(8) uint8_t buf_dmabuf[2048]{};
        alignas(8) uint8_t buf_shm[1024]{};
        struct spa_pod_builder b_dmabuf = SPA_POD_BUILDER_INIT(buf_dmabuf, sizeof(buf_dmabuf));
        struct spa_pod_builder b_shm = SPA_POD_BUILDER_INIT(buf_shm, sizeof(buf_shm));

        std::array<const struct spa_pod*, 2> params{};
        uint32_t param_count = 0;

        if (allow_dmabuf && owner->fallback_.mode() == CaptureMemoryMode::kDmaBuf) {
            const auto rejected = owner->fallback_.rejected_modifiers();
            const auto mods = BuildCandidateModifiers(owner->options_, rejected);
            if (!mods.empty()) {
                params[param_count++] = BuildVideoFormatPodClean(&b_dmabuf,
                                                                 fixated_format,
                                                                 target,
                                                                 &mods,
                                                                 !fixated_modifier.has_value(),
                                                                 fixated_modifier);
            } else {
                (void)owner->fallback_.TransitionToShm(FallbackReason::kModifierRejected);
            }
        }

        params[param_count++] = BuildVideoFormatPodClean(&b_shm,
                                                         SpaVideoFormatKind::kUnknown,
                                                         target,
                                                         nullptr,
                                                         false,
                                                         std::nullopt);

        (void)pw_stream_update_params(stream, params.data(), param_count);
        owner->renegotiations_.fetch_add(1, std::memory_order_relaxed);
    }

    void HandleCoreError(uint32_t id, int seq, int res, const char* message) {
        (void)id;
        (void)seq;
        std::string msg = std::string("PipeWire core error (") + std::to_string(res) +
                          "): " + (message != nullptr ? message : spa_strerror(res));
        std::cerr << "[llgss][pw-video] " << msg << '\n';
        std::lock_guard<std::mutex> lock(owner->error_mutex_);
        owner->last_error_ = std::move(msg);
    }

    void HandleStateChanged(enum pw_stream_state old_state,
                            enum pw_stream_state new_state,
                            const char* error) {
        std::cout << "[llgss][pw-video] state: " << pw_stream_state_as_string(old_state)
                  << " -> " << pw_stream_state_as_string(new_state);
        if (error != nullptr && error[0] != '\0') {
            std::cout << " (error: " << error << ')';
            std::lock_guard<std::mutex> lock(owner->error_mutex_);
            owner->last_error_ = std::string("PipeWire stream error: ") + error;
        }
        std::cout << '\n';
        std::cout.flush();
    }

    void HandleParamChanged(uint32_t id, const struct spa_pod* param) {
        if (param == nullptr || id != SPA_PARAM_Format) {
            return;
        }

        OfferedVideoFormat offered{};
        const std::size_t pod_bytes = sizeof(struct spa_pod) + SPA_ROUND_UP_N(param->size, 8);
        if (!ParseRawVideoFormatPod(reinterpret_cast<const uint8_t*>(param), pod_bytes, offered)) {
            std::cerr << "[llgss][pw-video] failed to parse offered SPA_PARAM_Format pod ("
                      << pod_bytes << " bytes)\n";
            return;
        }

        const bool prefer_dmabuf = owner->fallback_.mode() == CaptureMemoryMode::kDmaBuf;
        const auto selected = SelectNegotiatedVideoFormat(
            {offered},
            target.width,
            target.height,
            prefer_dmabuf,
            owner->fallback_.rejected_modifiers(),
            owner->options_.allow_implicit_invalid);

        if (!selected.found) {
            std::cerr << "[llgss][pw-video] no usable format selected from offered fmt="
                      << SpaFormatToName(offered.format) << " " << offered.width << 'x'
                      << offered.height << '\n';
            return;
        }

        std::cout << "[llgss][pw-video] format: " << SpaFormatToName(selected.format)
                  << ' ' << selected.width << 'x' << selected.height
                  << " fps=" << selected.fps_num << '/' << selected.fps_den
                  << " dmabuf=" << (selected.use_dmabuf ? "yes" : "no")
                  << " has_mod=" << (offered.has_modifier ? "yes" : "no")
                  << " dont_fixate=" << (offered.dont_fixate ? "yes" : "no")
                  << " needs_fixation=" << (selected.needs_fixation ? "yes" : "no");
        if (selected.chosen_modifier.has_value()) {
            std::cout << " mod=0x" << std::hex << *selected.chosen_modifier << std::dec;
        }
        std::cout << '\n';
        std::cout.flush();

        {
            std::lock_guard<std::mutex> lock(meta_mutex);
            negotiated_format = selected.format;
            width = selected.width;
            height = selected.height;
            using_dmabuf_params = selected.use_dmabuf;
            negotiated_modifier = selected.chosen_modifier.value_or(kDrmFormatModInvalid);
        }

        // Two-phase DMA-BUF modifier fixation when compositor returns DONT_FIXATE.
        if (selected.use_dmabuf && selected.needs_fixation && selected.chosen_modifier.has_value()) {
            UpdateStreamParams(true, selected.chosen_modifier, selected.format);
            return;
        }

        if (prefer_dmabuf && !offered.has_modifier) {
            (void)owner->fallback_.TransitionToShm(FallbackReason::kNoDmaBufOffered);
        }

        // Advertise matching buffer data types.
        alignas(8) uint8_t buf[512]{};
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
        uint32_t data_types = (1U << SPA_DATA_MemFd) | (1U << SPA_DATA_MemPtr);
        if (selected.use_dmabuf) {
            data_types |= (1U << SPA_DATA_DmaBuf);
        }

        struct spa_pod_frame buf_frame{};
        spa_pod_builder_push_object(&b, &buf_frame, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers);
        spa_pod_builder_prop(&b, SPA_PARAM_BUFFERS_dataType, 0);
        spa_pod_builder_int(&b, static_cast<int32_t>(data_types));
        const struct spa_pod* buf_param = static_cast<const struct spa_pod*>(spa_pod_builder_pop(&b, &buf_frame));

        (void)pw_stream_update_params(stream, &buf_param, 1);
    }

    void HandleProcess() {
        if (stream == nullptr) {
            return;
        }

        struct pw_buffer* pw_buf = pw_stream_dequeue_buffer(stream);
        if (pw_buf == nullptr) {
            return;
        }

        auto requeue = [&]() {
            pw_stream_queue_buffer(stream, pw_buf);
        };

        struct spa_buffer* spa_buf = pw_buf->buffer;
        if (spa_buf == nullptr || spa_buf->n_datas == 0) {
            requeue();
            return;
        }

        SpaVideoFormatKind fmt = SpaVideoFormatKind::kUnknown;
        uint32_t w = 0;
        uint32_t h = 0;
        uint64_t mod = kDrmFormatModInvalid;
        {
            std::lock_guard<std::mutex> lock(meta_mutex);
            fmt = negotiated_format;
            w = width;
            h = height;
            mod = negotiated_modifier;
        }

        if (fmt == SpaVideoFormatKind::kUnknown || w == 0 || h == 0) {
            requeue();
            return;
        }

        const struct spa_data& d0 = spa_buf->datas[0];
        const uint64_t pts_us = core::NowUs();
        const uint64_t fid = owner->frame_id_counter_.fetch_add(1, std::memory_order_relaxed) + 1ULL;

        if (!logged_first_frame) {
            logged_first_frame = true;
            std::cout << "[llgss][pw-video] first buffer: type=" << d0.type
                      << " fd=" << d0.fd
                      << " data=" << (d0.data != nullptr ? "mapped" : "null")
                      << " fmt=" << SpaFormatToName(fmt)
                      << ' ' << w << 'x' << h
                      << " n_datas=" << spa_buf->n_datas
                      << " maxsize=" << d0.maxsize
                      << " chunk_size=" << (d0.chunk != nullptr ? d0.chunk->size : 0U)
                      << " stride=" << (d0.chunk != nullptr ? d0.chunk->stride : 0)
                      << '\n';
            std::cout.flush();
        }

        // Zero-copy DMA-BUF path.
        if (d0.type == SPA_DATA_DmaBuf && d0.fd >= 0 &&
            owner->fallback_.mode() == CaptureMemoryMode::kDmaBuf) {
            auto payload = std::make_unique<DmaBufFramePayload>();
            payload->info.drm_fourcc = SpaFormatToDrmFourcc(fmt);
            payload->info.modifier = mod;
            const uint32_t n_planes = std::min<uint32_t>(spa_buf->n_datas, static_cast<uint32_t>(codec::kMaxDmaBufPlanes));
            payload->info.num_planes = n_planes;

            bool dup_ok = true;
            for (uint32_t i = 0; i < n_planes; ++i) {
                const struct spa_data& di = spa_buf->datas[i];
                if (di.type != SPA_DATA_DmaBuf || di.fd < 0) {
                    dup_ok = false;
                    break;
                }
                UniqueFd dup_fd(::dup(di.fd));
                if (!dup_fd.valid()) {
                    dup_ok = false;
                    break;
                }
                payload->info.planes[i].fd = dup_fd.get();
                payload->info.planes[i].offset = di.chunk != nullptr ? di.chunk->offset : di.mapoffset;
                payload->info.planes[i].pitch = di.chunk != nullptr ? static_cast<uint32_t>(di.chunk->stride) : 0U;
                payload->info.planes[i].size = di.maxsize;
                payload->owned_fds[i] = std::move(dup_fd);
            }

            requeue();

            if (!dup_ok) {
                (void)owner->fallback_.TransitionToShm(FallbackReason::kDrmPrimeImportFailed, mod);
                UpdateStreamParams(false, std::nullopt, SpaVideoFormatKind::kUnknown);
                return;
            }

            core::GpuFrame frame;
            frame.native_fd = payload->info.planes[0].fd;
            frame.native_handle = &payload->info;
            frame.pts_us = pts_us;
            frame.frame_id = fid;
            frame.width = w;
            frame.height = h;
            frame.stride = payload->info.planes[0].pitch;
            frame.data_size = 0;
            frame.format = core::PixelFormat::kDmaBuf;
            frame.is_zero_copy = true;
            frame.deleter = &DestroyDmaBufPayload;
            frame.deleter_context = payload.release();

            owner->fallback_.RecordZeroCopyFrame();
            PushFrame(std::move(frame));
            return;
        }

        // SHM fallback path (MemFd or MemPtr) -> CPU NV12 frame.
        uint8_t* mapped_base = nullptr;
        std::size_t mapped_len = 0;
        bool need_munmap = false;

        if (d0.data != nullptr && d0.chunk != nullptr && d0.chunk->size > 0) {
            mapped_base = static_cast<uint8_t*>(d0.data) + d0.chunk->offset;
            mapped_len = d0.chunk->size;
        } else if (d0.type == SPA_DATA_MemFd && d0.fd >= 0 && d0.chunk != nullptr && d0.maxsize > 0) {
            void* ptr = ::mmap(nullptr, d0.maxsize, PROT_READ, MAP_SHARED, d0.fd, static_cast<off_t>(d0.mapoffset));
            if (ptr != MAP_FAILED) {
                mapped_base = static_cast<uint8_t*>(ptr) + d0.chunk->offset;
                mapped_len = d0.chunk->size;
                mapped_len = std::min<std::size_t>(mapped_len, d0.maxsize > d0.chunk->offset ? d0.maxsize - d0.chunk->offset : 0);
                need_munmap = true;
                mapped_len = d0.chunk->size;
                // Store original base for munmap.
                auto payload = std::make_unique<CpuNv12Payload>();
                const uint32_t src_stride = d0.chunk->stride > 0
                                                ? static_cast<uint32_t>(d0.chunk->stride)
                                                : (fmt == SpaVideoFormatKind::kNv12 ? w : w * 4U);
                const std::size_t dst_size = static_cast<std::size_t>(w) * h * 3U / 2U;
                payload->bytes.resize(dst_size);

                bool converted = false;
                if (fmt == SpaVideoFormatKind::kNv12) {
                    const std::size_t min_src = static_cast<std::size_t>(src_stride) * h * 3U / 2U;
                    if (d0.chunk->offset + min_src <= d0.maxsize) {
                        for (uint32_t row = 0; row < h; ++row) {
                            std::memcpy(payload->bytes.data() + static_cast<std::size_t>(row) * w,
                                        mapped_base + static_cast<std::size_t>(row) * src_stride,
                                        w);
                        }
                        const uint8_t* src_uv = mapped_base + static_cast<std::size_t>(src_stride) * h;
                        uint8_t* dst_uv = payload->bytes.data() + static_cast<std::size_t>(w) * h;
                        for (uint32_t row = 0; row < h / 2U; ++row) {
                            std::memcpy(dst_uv + static_cast<std::size_t>(row) * w,
                                        src_uv + static_cast<std::size_t>(row) * src_stride,
                                        w);
                        }
                        converted = true;
                    }
                } else {
                    const std::size_t min_src = static_cast<std::size_t>(src_stride) * h;
                    if (d0.chunk->offset + min_src <= d0.maxsize) {
                        converted = ConvertRgb32ToNv12(
                            mapped_base, src_stride, w, h, fmt, payload->bytes.data(), w);
                    }
                }

                ::munmap(ptr, d0.maxsize);
                requeue();

                if (!converted) {
                    return;
                }

                core::GpuFrame frame;
                frame.native_handle = payload->bytes.data();
                frame.native_fd = -1;
                frame.pts_us = pts_us;
                frame.frame_id = fid;
                frame.width = w;
                frame.height = h;
                frame.stride = w;
                frame.data_size = payload->bytes.size();
                frame.format = core::PixelFormat::kNv12;
                frame.is_zero_copy = false;
                frame.deleter = &DestroyCpuNv12Payload;
                frame.deleter_context = payload.release();

                owner->fallback_.RecordShmFrame();
                PushFrame(std::move(frame));
                return;
            }
        }
        (void)need_munmap;

        if (mapped_base == nullptr || mapped_len == 0 || d0.chunk == nullptr) {
            if (!logged_process_drop) {
                logged_process_drop = true;
                std::cerr << "[llgss][pw-video] dropping empty/unmapped SHM buffer (type="
                          << d0.type << " fd=" << d0.fd
                          << " maxsize=" << d0.maxsize
                          << " chunk=" << (d0.chunk != nullptr ? "ok" : "null")
                          << " chunk_size=" << (d0.chunk != nullptr ? d0.chunk->size : 0U)
                          << ")\n";
            }
            requeue();
            return;
        }

        const uint32_t src_stride = d0.chunk->stride > 0
                                        ? static_cast<uint32_t>(d0.chunk->stride)
                                        : (fmt == SpaVideoFormatKind::kNv12 ? w : w * 4U);
        auto payload = std::make_unique<CpuNv12Payload>();
        const std::size_t dst_size = static_cast<std::size_t>(w) * h * 3U / 2U;
        payload->bytes.resize(dst_size);

        bool converted = false;
        if (fmt == SpaVideoFormatKind::kNv12) {
            const std::size_t min_src = static_cast<std::size_t>(src_stride) * h * 3U / 2U;
            if (mapped_len >= min_src) {
                for (uint32_t row = 0; row < h; ++row) {
                    std::memcpy(payload->bytes.data() + static_cast<std::size_t>(row) * w,
                                mapped_base + static_cast<std::size_t>(row) * src_stride,
                                w);
                }
                const uint8_t* src_uv = mapped_base + static_cast<std::size_t>(src_stride) * h;
                uint8_t* dst_uv = payload->bytes.data() + static_cast<std::size_t>(w) * h;
                for (uint32_t row = 0; row < h / 2U; ++row) {
                    std::memcpy(dst_uv + static_cast<std::size_t>(row) * w,
                                src_uv + static_cast<std::size_t>(row) * src_stride,
                                w);
                }
                converted = true;
            }
        } else {
            const std::size_t min_src = static_cast<std::size_t>(src_stride) * h;
            if (mapped_len >= min_src) {
                converted = ConvertRgb32ToNv12(
                    mapped_base, src_stride, w, h, fmt, payload->bytes.data(), w);
            }
        }

        requeue();
        if (!converted) {
            if (!logged_process_drop) {
                logged_process_drop = true;
                std::cerr << "[llgss][pw-video] SHM frame conversion failed (fmt="
                          << SpaFormatToName(fmt) << " " << w << 'x' << h
                          << " stride=" << src_stride << " mapped_len=" << mapped_len << ")\n";
            }
            return;
        }

        core::GpuFrame frame;
        frame.native_handle = payload->bytes.data();
        frame.native_fd = -1;
        frame.pts_us = pts_us;
        frame.frame_id = fid;
        frame.width = w;
        frame.height = h;
        frame.stride = w;
        frame.data_size = payload->bytes.size();
        frame.format = core::PixelFormat::kNv12;
        frame.is_zero_copy = false;
        frame.deleter = &DestroyCpuNv12Payload;
        frame.deleter_context = payload.release();

        owner->fallback_.RecordShmFrame();
        PushFrame(std::move(frame));
    }

    static void OnCoreError(void* data, uint32_t id, int seq, int res, const char* message) {
        static_cast<Impl*>(data)->HandleCoreError(id, seq, res, message);
    }

    static void OnStateChanged(void* data,
                               enum pw_stream_state old_state,
                               enum pw_stream_state new_state,
                               const char* error) {
        static_cast<Impl*>(data)->HandleStateChanged(old_state, new_state, error);
    }

    static void OnParamChanged(void* data, uint32_t id, const struct spa_pod* param) {
        static_cast<Impl*>(data)->HandleParamChanged(id, param);
    }

    static void OnProcess(void* data) {
        static_cast<Impl*>(data)->HandleProcess();
    }
};

PipeWireVideoCapture::PipeWireVideoCapture(PipeWireVideoCaptureOptions options)
    : options_(std::move(options)), fallback_(options_.force_shm) {}

PipeWireVideoCapture::~PipeWireVideoCapture() {
    Stop();
}

void PipeWireVideoCapture::SetRemoteFd(UniqueFd remote_fd) noexcept {
    pending_remote_fd_ = std::move(remote_fd);
}

void PipeWireVideoCapture::SetTargetNodeId(uint32_t node_id) noexcept {
    options_.node_id = node_id;
}

void PipeWireVideoCapture::SetForceShm(bool force_shm) noexcept {
    options_.force_shm = force_shm;
    fallback_.Reset(force_shm);
}

bool PipeWireVideoCapture::Initialize(const core::DisplayTarget& target) {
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

    fallback_.Reset(options_.force_shm);
    frame_id_counter_.store(0, std::memory_order_release);
    dropped_frames_.store(0, std::memory_order_release);
    renegotiations_.store(0, std::memory_order_release);

    auto impl = std::make_unique<Impl>();
    impl->owner = this;
    impl->target = target;
    if (impl->target.width == 0) impl->target.width = 1920;
    if (impl->target.height == 0) impl->target.height = 1080;
    if (impl->target.fps == 0) impl->target.fps = 60;

    pw_init(nullptr, nullptr);
    impl->pw_initialized = true;

    impl->loop = pw_thread_loop_new("llgss-pw-video", nullptr);
    if (impl->loop == nullptr) {
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_ = "pw_thread_loop_new failed";
        return false;
    }

    impl->context = pw_context_new(pw_thread_loop_get_loop(impl->loop), nullptr, 0);
    if (impl->context == nullptr) {
        pw_thread_loop_destroy(impl->loop);
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_ = "pw_context_new failed";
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

    if (pending_remote_fd_.valid()) {
        // pw_context_connect_fd takes ownership of the FD on success.
        const int fd = pending_remote_fd_.Release();
        impl->core = pw_context_connect_fd(impl->context, fd, nullptr, 0);
        if (impl->core == nullptr) {
            ::close(fd);
            destroy_partial();
            std::lock_guard<std::mutex> lock(error_mutex_);
            last_error_ = "pw_context_connect_fd failed";
            return false;
        }
    } else {
        impl->core = pw_context_connect(impl->context, nullptr, 0);
        if (impl->core == nullptr) {
            destroy_partial();
            std::lock_guard<std::mutex> lock(error_mutex_);
            last_error_ = "pw_context_connect failed (is PipeWire running?)";
            return false;
        }
    }

    static const struct pw_core_events kCoreEvents = {
        PW_VERSION_CORE_EVENTS,
        nullptr, // info
        nullptr, // done
        nullptr, // ping
        &Impl::OnCoreError,
        nullptr, // remove_id
        nullptr, // bound_id
        nullptr, // add_mem
        nullptr, // remove_mem
        nullptr, // bound_props
    };
    pw_core_add_listener(impl->core, &impl->core_listener, &kCoreEvents, impl.get());

    struct pw_properties* props = pw_properties_new(
        PW_KEY_MEDIA_TYPE,
        "Video",
        PW_KEY_MEDIA_CATEGORY,
        "Capture",
        PW_KEY_MEDIA_ROLE,
        "Screen",
        nullptr);

    impl->stream = pw_stream_new(impl->core, "llgss-video-capture", props);
    if (impl->stream == nullptr) {
        destroy_partial();
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_ = "pw_stream_new failed";
        return false;
    }

    static const struct pw_stream_events kStreamEvents = {
        PW_VERSION_STREAM_EVENTS,
        nullptr, // destroy
        &Impl::OnStateChanged,
        nullptr, // control_info
        nullptr, // io_changed
        &Impl::OnParamChanged,
        nullptr, // add_buffer
        nullptr, // remove_buffer
        &Impl::OnProcess,
        nullptr, // drained
        nullptr, // command
        nullptr, // trigger_done
    };
    pw_stream_add_listener(impl->stream, &impl->stream_listener, &kStreamEvents, impl.get());

    alignas(8) uint8_t buf_dmabuf[2048]{};
    alignas(8) uint8_t buf_shm[1024]{};
    struct spa_pod_builder b_dmabuf = SPA_POD_BUILDER_INIT(buf_dmabuf, sizeof(buf_dmabuf));
    struct spa_pod_builder b_shm = SPA_POD_BUILDER_INIT(buf_shm, sizeof(buf_shm));

    std::array<const struct spa_pod*, 2> params{};
    uint32_t param_count = 0;

    if (!options_.force_shm) {
        const auto mods = BuildCandidateModifiers(options_, {});
        if (!mods.empty()) {
            params[param_count++] = BuildVideoFormatPodClean(&b_dmabuf,
                                                             SpaVideoFormatKind::kUnknown,
                                                             impl->target,
                                                             &mods,
                                                             /*dont_fixate=*/true,
                                                             std::nullopt);
            impl->using_dmabuf_params = true;
        }
    }

    params[param_count++] = BuildVideoFormatPodClean(&b_shm,
                                                     SpaVideoFormatKind::kUnknown,
                                                     impl->target,
                                                     nullptr,
                                                     false,
                                                     std::nullopt);

    const uint32_t target_id = options_.node_id > 0 ? options_.node_id : PW_ID_ANY;
    const auto flags = static_cast<enum pw_stream_flags>(
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS);
    const int rc = pw_stream_connect(impl->stream,
                                     PW_DIRECTION_INPUT,
                                     target_id,
                                     flags,
                                     params.data(),
                                     param_count);
    if (rc < 0) {
        destroy_partial();
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_ = std::string("pw_stream_connect failed: ") + spa_strerror(rc);
        return false;
    }

    if (pw_thread_loop_start(impl->loop) < 0) {
        destroy_partial();
        std::lock_guard<std::mutex> lock(error_mutex_);
        last_error_ = "pw_thread_loop_start failed";
        return false;
    }

    impl_ = std::move(impl);
    initialized_.store(true, std::memory_order_release);
    return true;
}

bool PipeWireVideoCapture::AcquireFrame(core::GpuFrame& out_frame, uint32_t timeout_ms) {
    out_frame.Reset();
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

void PipeWireVideoCapture::ReleaseFrame(const core::GpuFrame& frame) {
    // Ownership is managed by GpuFrame's noexcept RAII deleter.
    (void)frame;
}

bool PipeWireVideoCapture::NotifyDmaBufEncoderFailure(uint64_t modifier, std::string_view reason) {
    (void)reason;
    const bool transitioned = fallback_.TransitionToShm(FallbackReason::kEncoderRejectedDmaBuf, modifier);
    if (!transitioned && !fallback_.ConsumeRenegotiateFlag()) {
        return false;
    }
    if (impl_ && impl_->loop != nullptr && impl_->stream != nullptr) {
        pw_thread_loop_lock(impl_->loop);
        impl_->UpdateStreamParams(false, std::nullopt, SpaVideoFormatKind::kUnknown);
        pw_thread_loop_unlock(impl_->loop);
    }
    return true;
}

void PipeWireVideoCapture::Stop() noexcept {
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

    pending_remote_fd_.Reset();

    std::lock_guard<std::mutex> lock(frame_mutex_);
    frame_queue_.clear();
}

PipeWireVideoStats PipeWireVideoCapture::Stats() const {
    const auto fb = fallback_.Snapshot();
    PipeWireVideoStats s;
    s.active_mode = fb.mode;
    s.fallback_reason = fb.reason;
    s.zero_copy_frames = fb.zero_copy_frames;
    s.shm_fallback_frames = fb.shm_fallback_frames;
    s.dropped_frames = dropped_frames_.load(std::memory_order_relaxed);
    s.renegotiations = renegotiations_.load(std::memory_order_relaxed);
    if (impl_) {
        std::lock_guard<std::mutex> lock(impl_->meta_mutex);
        s.negotiated_format = impl_->negotiated_format;
        s.width = impl_->width;
        s.height = impl_->height;
        s.negotiated_modifier = impl_->negotiated_modifier;
    }
    return s;
}

DmaBufFallbackSnapshot PipeWireVideoCapture::FallbackSnapshot() const {
    return fallback_.Snapshot();
}

std::string PipeWireVideoCapture::last_error() const {
    std::lock_guard<std::mutex> lock(error_mutex_);
    return last_error_;
}

} // namespace llgss::platform::linux_cap
