#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace llgss::platform::linux_cap {

// Matches DRM_FORMAT_MOD_INVALID / DRM_FORMAT_MOD_LINEAR without requiring drm_fourcc.h in headers.
inline constexpr uint64_t kDrmFormatModLinear = 0x0000000000000000ULL;
inline constexpr uint64_t kDrmFormatModInvalid = 0x00ffffffffffffffULL;

enum class SpaVideoFormatKind : uint8_t {
    kUnknown = 0,
    kNv12,
    kBgra,
    kBgrx,
    kRgba,
    kRgbx,
    kArgb,
    kXrgb,
};

struct OfferedVideoFormat {
    SpaVideoFormatKind format = SpaVideoFormatKind::kUnknown;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps_num = 0;
    uint32_t fps_den = 1;
    uint32_t min_stride = 0;
    bool has_modifier = false;
    bool dont_fixate = false;
    std::vector<uint64_t> modifiers;
};

struct SelectedVideoFormat {
    bool found = false;
    SpaVideoFormatKind format = SpaVideoFormatKind::kUnknown;
    uint32_t drm_fourcc = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps_num = 0;
    uint32_t fps_den = 1;
    bool use_dmabuf = false;
    bool needs_fixation = false;
    std::optional<uint64_t> chosen_modifier;
    std::vector<uint64_t> candidate_modifiers;
};

/// Returns the human-readable name for a parsed SPA video format.
[[nodiscard]] std::string_view SpaFormatToName(SpaVideoFormatKind fmt) noexcept;

/// Maps a supported SPA video format to its DRM fourcc code (0 if unsupported).
[[nodiscard]] uint32_t SpaFormatToDrmFourcc(SpaVideoFormatKind fmt) noexcept;

/// Maps a raw `spa_video_format` enum integer to `SpaVideoFormatKind`.
[[nodiscard]] SpaVideoFormatKind FromRawSpaVideoFormat(uint32_t spa_video_format) noexcept;

/// Parses a serialized SPA `Format` object POD (`struct spa_pod*` bytes).
/// Pure, bounds-checked, and requires zero live PipeWire daemon.
[[nodiscard]] bool ParseRawVideoFormatPod(const uint8_t* data,
                                          std::size_t size,
                                          OfferedVideoFormat& out_format);

/// Deduplicates and orders DRM format modifiers for DMA-BUF negotiation:
/// explicit vendor modifiers first, `DRM_FORMAT_MOD_LINEAR` next, and
/// `DRM_FORMAT_MOD_INVALID` only when `allow_implicit_invalid` is true.
[[nodiscard]] std::vector<uint64_t> FilterValidDmaBufModifiers(
    const std::vector<uint64_t>& offered,
    const std::vector<uint64_t>& rejected = {},
    bool allow_implicit_invalid = true);

/// Selects the best video format and modifier strategy from offered SPA formats.
/// Prefers NV12 over RGB32 formats and DMA-BUF over SHM when `prefer_dmabuf` is true.
[[nodiscard]] SelectedVideoFormat SelectNegotiatedVideoFormat(
    const std::vector<OfferedVideoFormat>& offered,
    uint32_t target_width,
    uint32_t target_height,
    bool prefer_dmabuf,
    const std::vector<uint64_t>& rejected_modifiers = {},
    bool allow_implicit_invalid = true);

/// Converts packed 32-bit RGB formats (BGRA/BGRx/RGBA/RGBx/ARGB/xRGB) to BT.709 limited-range NV12.
[[nodiscard]] bool ConvertRgb32ToNv12(const uint8_t* src,
                                      uint32_t src_stride,
                                      uint32_t width,
                                      uint32_t height,
                                      SpaVideoFormatKind src_fmt,
                                      uint8_t* dst_nv12,
                                      uint32_t dst_stride) noexcept;

} // namespace llgss::platform::linux_cap
