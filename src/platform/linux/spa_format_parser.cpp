#include "platform/linux/spa_format_parser.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

#include <drm_fourcc.h>
#include <spa/param/format.h>
#include <spa/param/video/raw.h>
#include <spa/pod/iter.h>
#include <spa/pod/pod.h>
#include <spa/utils/type.h>

namespace llgss::platform::linux_cap {
namespace {

static_assert(kDrmFormatModLinear == DRM_FORMAT_MOD_LINEAR);
static_assert(kDrmFormatModInvalid == DRM_FORMAT_MOD_INVALID);

bool IsAligned8(std::size_t value) noexcept {
    return (value & 7U) == 0U;
}

bool PodFitsInBuffer(const struct spa_pod* pod, const uint8_t* end) noexcept {
    if (pod == nullptr) {
        return false;
    }
    const auto* base = reinterpret_cast<const uint8_t*>(pod);
    if (base >= end || static_cast<std::size_t>(end - base) < sizeof(struct spa_pod)) {
        return false;
    }
    const std::size_t total = sizeof(struct spa_pod) + SPA_ROUND_UP_N(pod->size, 8);
    if (total < sizeof(struct spa_pod) || total > static_cast<std::size_t>(end - base)) {
        return false;
    }
    return true;
}

void AppendUniqueModifier(std::vector<uint64_t>& dst, uint64_t mod) {
    if (std::find(dst.begin(), dst.end(), mod) == dst.end()) {
        dst.push_back(mod);
    }
}

bool ExtractUint32Id(const struct spa_pod* pod, const uint8_t* end, uint32_t& out_id) noexcept {
    if (!PodFitsInBuffer(pod, end)) {
        return false;
    }
    if (pod->type == SPA_TYPE_Id && pod->size >= sizeof(uint32_t)) {
        out_id = *reinterpret_cast<const uint32_t*>(SPA_POD_BODY_CONST(pod));
        return true;
    }
    if (pod->type == SPA_TYPE_Choice && pod->size >= sizeof(struct spa_pod_choice_body)) {
        const auto* choice = reinterpret_cast<const struct spa_pod_choice*>(pod);
        if (choice->body.child.type == SPA_TYPE_Id && choice->body.child.size >= sizeof(uint32_t)) {
            const auto* vals = reinterpret_cast<const uint32_t*>(
                reinterpret_cast<const uint8_t*>(&choice->body.child) + sizeof(struct spa_pod));
            const std::size_t avail = choice->pod.size - sizeof(struct spa_pod_choice_body);
            if (avail >= sizeof(uint32_t)) {
                out_id = vals[0];
                return true;
            }
        }
    }
    return false;
}

bool ExtractRectangle(const struct spa_pod* pod,
                      const uint8_t* end,
                      uint32_t& out_w,
                      uint32_t& out_h) noexcept {
    if (!PodFitsInBuffer(pod, end)) {
        return false;
    }
    if (pod->type == SPA_TYPE_Rectangle && pod->size >= sizeof(struct spa_rectangle)) {
        const auto* rect = reinterpret_cast<const struct spa_rectangle*>(SPA_POD_BODY_CONST(pod));
        out_w = rect->width;
        out_h = rect->height;
        return out_w > 0 && out_h > 0;
    }
    if (pod->type == SPA_TYPE_Choice && pod->size >= sizeof(struct spa_pod_choice_body)) {
        const auto* choice = reinterpret_cast<const struct spa_pod_choice*>(pod);
        if (choice->body.child.type == SPA_TYPE_Rectangle &&
            choice->body.child.size >= sizeof(struct spa_rectangle)) {
            const std::size_t avail = choice->pod.size - sizeof(struct spa_pod_choice_body);
            if (avail >= sizeof(struct spa_rectangle)) {
                const auto* rect = reinterpret_cast<const struct spa_rectangle*>(
                    reinterpret_cast<const uint8_t*>(&choice->body.child) + sizeof(struct spa_pod));
                out_w = rect->width;
                out_h = rect->height;
                return out_w > 0 && out_h > 0;
            }
        }
    }
    return false;
}

bool ExtractFraction(const struct spa_pod* pod,
                     const uint8_t* end,
                     uint32_t& out_num,
                     uint32_t& out_den) noexcept {
    if (!PodFitsInBuffer(pod, end)) {
        return false;
    }
    if (pod->type == SPA_TYPE_Fraction && pod->size >= sizeof(struct spa_fraction)) {
        const auto* frac = reinterpret_cast<const struct spa_fraction*>(SPA_POD_BODY_CONST(pod));
        if (frac->denom > 0) {
            out_num = frac->num;
            out_den = frac->denom;
            return true;
        }
        return false;
    }
    if (pod->type == SPA_TYPE_Choice && pod->size >= sizeof(struct spa_pod_choice_body)) {
        const auto* choice = reinterpret_cast<const struct spa_pod_choice*>(pod);
        if (choice->body.child.type == SPA_TYPE_Fraction &&
            choice->body.child.size >= sizeof(struct spa_fraction)) {
            const std::size_t avail = choice->pod.size - sizeof(struct spa_pod_choice_body);
            if (avail >= sizeof(struct spa_fraction)) {
                const auto* frac = reinterpret_cast<const struct spa_fraction*>(
                    reinterpret_cast<const uint8_t*>(&choice->body.child) + sizeof(struct spa_pod));
                if (frac->denom > 0) {
                    out_num = frac->num;
                    out_den = frac->denom;
                    return true;
                }
            }
        }
    }
    return false;
}

bool ExtractModifiers(const struct spa_pod* pod,
                      const uint8_t* end,
                      std::vector<uint64_t>& out_mods) {
    if (!PodFitsInBuffer(pod, end)) {
        return false;
    }
    if (pod->type == SPA_TYPE_Long && pod->size >= sizeof(int64_t)) {
        int64_t raw = 0;
        std::memcpy(&raw, SPA_POD_BODY_CONST(pod), sizeof(raw));
        AppendUniqueModifier(out_mods, static_cast<uint64_t>(raw));
        return true;
    }
    if (pod->type == SPA_TYPE_Choice && pod->size >= sizeof(struct spa_pod_choice_body)) {
        const auto* choice = reinterpret_cast<const struct spa_pod_choice*>(pod);
        if (choice->body.child.type != SPA_TYPE_Long ||
            choice->body.child.size != sizeof(int64_t)) {
            return false;
        }
        const std::size_t avail = choice->pod.size - sizeof(struct spa_pod_choice_body);
        const std::size_t count = avail / sizeof(int64_t);
        if (count == 0) {
            return false;
        }
        const auto* body = reinterpret_cast<const uint8_t*>(choice) +
                           sizeof(struct spa_pod) + sizeof(struct spa_pod_choice_body);
        // For SPA_CHOICE_Enum, element 0 is default followed by alternatives.
        // For SPA_CHOICE_None, element 0 is the single value.
        if (choice->body.type == SPA_CHOICE_Range || choice->body.type == SPA_CHOICE_Step) {
            return false;
        }
        for (std::size_t i = 0; i < count; ++i) {
            int64_t raw = 0;
            std::memcpy(&raw, body + i * sizeof(int64_t), sizeof(raw));
            AppendUniqueModifier(out_mods, static_cast<uint64_t>(raw));
        }
        return !out_mods.empty();
    }
    return false;
}

int FormatPreferenceScore(SpaVideoFormatKind fmt) noexcept {
    switch (fmt) {
        case SpaVideoFormatKind::kNv12: return 100;
        case SpaVideoFormatKind::kBgrx: return 80;
        case SpaVideoFormatKind::kBgra: return 75;
        case SpaVideoFormatKind::kRgbx: return 70;
        case SpaVideoFormatKind::kRgba: return 65;
        case SpaVideoFormatKind::kXrgb: return 60;
        case SpaVideoFormatKind::kArgb: return 55;
        case SpaVideoFormatKind::kUnknown: return -1;
    }
    return -1;
}

uint8_t ClampU8(int v) noexcept {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return static_cast<uint8_t>(v);
}

void UnpackRgb32(const uint8_t* p,
                 SpaVideoFormatKind fmt,
                 int& r,
                 int& g,
                 int& b) noexcept {
    switch (fmt) {
        case SpaVideoFormatKind::kBgra:
        case SpaVideoFormatKind::kBgrx:
            b = p[0];
            g = p[1];
            r = p[2];
            break;
        case SpaVideoFormatKind::kRgba:
        case SpaVideoFormatKind::kRgbx:
            r = p[0];
            g = p[1];
            b = p[2];
            break;
        case SpaVideoFormatKind::kArgb:
        case SpaVideoFormatKind::kXrgb:
            r = p[1];
            g = p[2];
            b = p[3];
            break;
        case SpaVideoFormatKind::kNv12:
        case SpaVideoFormatKind::kUnknown:
            r = g = b = 0;
            break;
    }
}

} // namespace

std::string_view SpaFormatToName(SpaVideoFormatKind fmt) noexcept {
    switch (fmt) {
        case SpaVideoFormatKind::kNv12: return "NV12";
        case SpaVideoFormatKind::kBgra: return "BGRA";
        case SpaVideoFormatKind::kBgrx: return "BGRx";
        case SpaVideoFormatKind::kRgba: return "RGBA";
        case SpaVideoFormatKind::kRgbx: return "RGBx";
        case SpaVideoFormatKind::kArgb: return "ARGB";
        case SpaVideoFormatKind::kXrgb: return "xRGB";
        case SpaVideoFormatKind::kUnknown: return "unknown";
    }
    return "unknown";
}

uint32_t SpaFormatToDrmFourcc(SpaVideoFormatKind fmt) noexcept {
    switch (fmt) {
        case SpaVideoFormatKind::kNv12: return DRM_FORMAT_NV12;
        case SpaVideoFormatKind::kBgra: return DRM_FORMAT_ARGB8888;
        case SpaVideoFormatKind::kBgrx: return DRM_FORMAT_XRGB8888;
        case SpaVideoFormatKind::kRgba: return DRM_FORMAT_ABGR8888;
        case SpaVideoFormatKind::kRgbx: return DRM_FORMAT_XBGR8888;
        case SpaVideoFormatKind::kArgb: return DRM_FORMAT_BGRA8888;
        case SpaVideoFormatKind::kXrgb: return DRM_FORMAT_BGRX8888;
        case SpaVideoFormatKind::kUnknown: return 0;
    }
    return 0;
}

SpaVideoFormatKind FromRawSpaVideoFormat(uint32_t spa_video_format) noexcept {
    switch (spa_video_format) {
        case SPA_VIDEO_FORMAT_NV12: return SpaVideoFormatKind::kNv12;
        case SPA_VIDEO_FORMAT_BGRA: return SpaVideoFormatKind::kBgra;
        case SPA_VIDEO_FORMAT_BGRx: return SpaVideoFormatKind::kBgrx;
        case SPA_VIDEO_FORMAT_RGBA: return SpaVideoFormatKind::kRgba;
        case SPA_VIDEO_FORMAT_RGBx: return SpaVideoFormatKind::kRgbx;
        case SPA_VIDEO_FORMAT_ARGB: return SpaVideoFormatKind::kArgb;
        case SPA_VIDEO_FORMAT_xRGB: return SpaVideoFormatKind::kXrgb;
        default: return SpaVideoFormatKind::kUnknown;
    }
}

bool ParseRawVideoFormatPod(const uint8_t* data,
                            std::size_t size,
                            OfferedVideoFormat& out_format) {
    out_format = {};
    if (data == nullptr || size < sizeof(struct spa_pod_object) || !IsAligned8(reinterpret_cast<std::uintptr_t>(data))) {
        return false;
    }

    const uint8_t* end = data + size;
    const auto* pod = reinterpret_cast<const struct spa_pod*>(data);
    if (!PodFitsInBuffer(pod, end) || pod->type != SPA_TYPE_Object) {
        return false;
    }

    const auto* obj = reinterpret_cast<const struct spa_pod_object*>(pod);
    if (obj->body.type != SPA_TYPE_OBJECT_Format) {
        return false;
    }

    uint32_t media_type = 0;
    uint32_t media_subtype = 0;
    bool has_media_type = false;
    bool has_media_subtype = false;

    const auto* prop_base = data + sizeof(struct spa_pod_object);
    const auto* obj_end = data + sizeof(struct spa_pod) + obj->pod.size;
    if (obj_end > end) {
        return false;
    }

    std::size_t offset = 0;
    const std::size_t props_bytes = static_cast<std::size_t>(obj_end - prop_base);
    while (offset < props_bytes) {
        if (props_bytes - offset < sizeof(struct spa_pod_prop)) {
            return false;
        }
        const auto* prop = reinterpret_cast<const struct spa_pod_prop*>(prop_base + offset);
        const std::size_t prop_size = sizeof(struct spa_pod_prop) + SPA_ROUND_UP_N(prop->value.size, 8);
        if (prop_size < sizeof(struct spa_pod_prop) || prop_size > props_bytes - offset) {
            return false;
        }
        if (!PodFitsInBuffer(&prop->value, obj_end)) {
            return false;
        }

        switch (prop->key) {
            case SPA_FORMAT_mediaType:
                has_media_type = ExtractUint32Id(&prop->value, obj_end, media_type);
                break;
            case SPA_FORMAT_mediaSubtype:
                has_media_subtype = ExtractUint32Id(&prop->value, obj_end, media_subtype);
                break;
            case SPA_FORMAT_VIDEO_format: {
                uint32_t fmt_id = 0;
                if (ExtractUint32Id(&prop->value, obj_end, fmt_id)) {
                    out_format.format = FromRawSpaVideoFormat(fmt_id);
                }
                break;
            }
            case SPA_FORMAT_VIDEO_size:
                (void)ExtractRectangle(&prop->value, obj_end, out_format.width, out_format.height);
                break;
            case SPA_FORMAT_VIDEO_framerate:
                (void)ExtractFraction(&prop->value, obj_end, out_format.fps_num, out_format.fps_den);
                break;
            case SPA_FORMAT_VIDEO_modifier: {
                out_format.has_modifier = true;
                if ((prop->flags & SPA_POD_PROP_FLAG_DONT_FIXATE) != 0) {
                    out_format.dont_fixate = true;
                }
                if (!ExtractModifiers(&prop->value, obj_end, out_format.modifiers)) {
                    return false;
                }
                break;
            }
            default:
                break;
        }

        offset += prop_size;
    }

    if (!has_media_type || media_type != SPA_MEDIA_TYPE_video) {
        return false;
    }
    if (!has_media_subtype || media_subtype != SPA_MEDIA_SUBTYPE_raw) {
        return false;
    }
    if (out_format.format == SpaVideoFormatKind::kUnknown) {
        return false;
    }
    if (out_format.width == 0 || out_format.height == 0) {
        return false;
    }
    out_format.min_stride = (out_format.format == SpaVideoFormatKind::kNv12)
                                ? out_format.width
                                : out_format.width * 4U;
    return true;
}

std::vector<uint64_t> FilterValidDmaBufModifiers(const std::vector<uint64_t>& offered,
                                                 const std::vector<uint64_t>& rejected,
                                                 bool allow_implicit_invalid) {
    auto is_rejected = [&rejected](uint64_t m) {
        return std::find(rejected.begin(), rejected.end(), m) != rejected.end();
    };

    std::vector<uint64_t> explicit_mods;
    bool saw_linear = false;
    bool saw_invalid = false;

    for (uint64_t mod : offered) {
        if (is_rejected(mod)) {
            continue;
        }
        if (mod == kDrmFormatModInvalid) {
            saw_invalid = true;
        } else if (mod == kDrmFormatModLinear) {
            saw_linear = true;
        } else {
            AppendUniqueModifier(explicit_mods, mod);
        }
    }

    if (saw_linear) {
        explicit_mods.push_back(kDrmFormatModLinear);
    }
    if (allow_implicit_invalid && saw_invalid) {
        explicit_mods.push_back(kDrmFormatModInvalid);
    }
    return explicit_mods;
}

SelectedVideoFormat SelectNegotiatedVideoFormat(const std::vector<OfferedVideoFormat>& offered,
                                                uint32_t target_width,
                                                uint32_t target_height,
                                                bool prefer_dmabuf,
                                                const std::vector<uint64_t>& rejected_modifiers,
                                                bool allow_implicit_invalid) {
    SelectedVideoFormat best{};
    int best_rank = -1;

    for (const OfferedVideoFormat& item : offered) {
        const int fmt_score = FormatPreferenceScore(item.format);
        if (fmt_score < 0 || item.width == 0 || item.height == 0) {
            continue;
        }

        std::vector<uint64_t> usable_mods;
        bool use_dmabuf = false;
        if (prefer_dmabuf && item.has_modifier) {
            usable_mods = FilterValidDmaBufModifiers(item.modifiers, rejected_modifiers, allow_implicit_invalid);
            use_dmabuf = !usable_mods.empty();
        }

        int rank = fmt_score;
        if (use_dmabuf) {
            rank += 1000;
        }
        if (item.width == target_width && item.height == target_height) {
            rank += 100;
        }

        if (rank > best_rank) {
            best_rank = rank;
            best = {};
            best.found = true;
            best.format = item.format;
            best.drm_fourcc = SpaFormatToDrmFourcc(item.format);
            best.width = item.width;
            best.height = item.height;
            best.fps_num = item.fps_num;
            best.fps_den = item.fps_den > 0 ? item.fps_den : 1U;
            best.use_dmabuf = use_dmabuf;
            if (use_dmabuf) {
                best.candidate_modifiers = usable_mods;
                best.chosen_modifier = usable_mods.front();
                best.needs_fixation = item.dont_fixate || item.modifiers.size() > 1U;
            }
        }
    }

    return best;
}

bool ConvertRgb32ToNv12(const uint8_t* src,
                        uint32_t src_stride,
                        uint32_t width,
                        uint32_t height,
                        SpaVideoFormatKind src_fmt,
                        uint8_t* dst_nv12,
                        uint32_t dst_stride) noexcept {
    if (src == nullptr || dst_nv12 == nullptr || width == 0 || height == 0) {
        return false;
    }
    if ((width & 1U) != 0U || (height & 1U) != 0U) {
        return false;
    }
    if (src_fmt == SpaVideoFormatKind::kUnknown || src_fmt == SpaVideoFormatKind::kNv12) {
        return false;
    }
    if (src_stride < width * 4U || dst_stride < width) {
        return false;
    }

    uint8_t* dst_y = dst_nv12;
    uint8_t* dst_uv = dst_nv12 + static_cast<std::size_t>(dst_stride) * height;

    // Single-pass BT.709 limited-range (MPEG) conversion in 2x2 blocks to halve memory reads.
    for (uint32_t y = 0; y < height; y += 2U) {
        const uint8_t* row0 = src + static_cast<std::size_t>(y) * src_stride;
        const uint8_t* row1 = src + static_cast<std::size_t>(y + 1U) * src_stride;
        uint8_t* y_row0 = dst_y + static_cast<std::size_t>(y) * dst_stride;
        uint8_t* y_row1 = dst_y + static_cast<std::size_t>(y + 1U) * dst_stride;
        uint8_t* uv_row = dst_uv + static_cast<std::size_t>(y / 2U) * dst_stride;

        for (uint32_t x = 0; x < width; x += 2U) {
            const std::size_t sx0 = static_cast<std::size_t>(x) * 4U;
            const std::size_t sx1 = sx0 + 4U;

            int r00 = 0, g00 = 0, b00 = 0;
            int r01 = 0, g01 = 0, b01 = 0;
            int r10 = 0, g10 = 0, b10 = 0;
            int r11 = 0, g11 = 0, b11 = 0;
            UnpackRgb32(row0 + sx0, src_fmt, r00, g00, b00);
            UnpackRgb32(row0 + sx1, src_fmt, r01, g01, b01);
            UnpackRgb32(row1 + sx0, src_fmt, r10, g10, b10);
            UnpackRgb32(row1 + sx1, src_fmt, r11, g11, b11);

            y_row0[x] = ClampU8(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16);
            y_row0[x + 1U] = ClampU8(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16);
            y_row1[x] = ClampU8(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16);
            y_row1[x + 1U] = ClampU8(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16);

            const int r = (r00 + r01 + r10 + r11) >> 2;
            const int g = (g00 + g01 + g10 + g11) >> 2;
            const int b = (b00 + b01 + b10 + b11) >> 2;
            uv_row[x] = ClampU8(((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
            uv_row[x + 1U] = ClampU8(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
        }
    }

    return true;
}

} // namespace llgss::platform::linux_cap
