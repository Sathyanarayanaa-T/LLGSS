#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include <drm_fourcc.h>
#include <spa/param/format.h>
#include <spa/param/video/raw.h>
#include <spa/pod/builder.h>
#include <spa/pod/pod.h>

#include "platform/linux/spa_format_parser.hpp"

namespace {

using namespace llgss::platform::linux_cap;

struct BuiltPod {
    alignas(8) uint8_t buffer[1024]{};
    std::size_t size = 0;
};

BuiltPod BuildFormatPod(uint32_t media_type,
                        uint32_t media_subtype,
                        uint32_t spa_video_fmt,
                        uint32_t width,
                        uint32_t height,
                        uint32_t fps_num,
                        uint32_t fps_den,
                        const std::vector<uint64_t>& modifiers,
                        bool dont_fixate) {
    BuiltPod out{};
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(out.buffer, sizeof(out.buffer));
    struct spa_pod_frame obj_frame{};
    spa_pod_builder_push_object(&b, &obj_frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_Format);

    spa_pod_builder_prop(&b, SPA_FORMAT_mediaType, 0);
    spa_pod_builder_id(&b, media_type);
    spa_pod_builder_prop(&b, SPA_FORMAT_mediaSubtype, 0);
    spa_pod_builder_id(&b, media_subtype);

    if (spa_video_fmt != SPA_VIDEO_FORMAT_UNKNOWN) {
        spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_format, 0);
        spa_pod_builder_id(&b, spa_video_fmt);
    }

    if (width > 0 && height > 0) {
        spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_size, 0);
        spa_pod_builder_rectangle(&b, width, height);
    }

    if (fps_num > 0 && fps_den > 0) {
        spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_framerate, 0);
        spa_pod_builder_fraction(&b, fps_num, fps_den);
    }

    if (modifiers.size() == 1U) {
        const uint32_t flags = dont_fixate ? SPA_POD_PROP_FLAG_DONT_FIXATE : 0U;
        spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_modifier, flags);
        spa_pod_builder_long(&b, static_cast<int64_t>(modifiers.front()));
    } else if (modifiers.size() > 1U) {
        const uint32_t flags = dont_fixate ? SPA_POD_PROP_FLAG_DONT_FIXATE : 0U;
        struct spa_pod_frame choice{};
        spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_modifier, flags);
        spa_pod_builder_push_choice(&b, &choice, SPA_CHOICE_Enum, 0);
        spa_pod_builder_long(&b, static_cast<int64_t>(modifiers.front()));
        for (uint64_t mod : modifiers) {
            spa_pod_builder_long(&b, static_cast<int64_t>(mod));
        }
        spa_pod_builder_pop(&b, &choice);
    }

    const auto* pod = static_cast<const struct spa_pod*>(spa_pod_builder_pop(&b, &obj_frame));
    out.size = sizeof(struct spa_pod) + SPA_ROUND_UP_N(pod->size, 8);
    return out;
}

TEST(SpaFormatParserTest, ParsesSingleModifierNv12) {
    const BuiltPod pod = BuildFormatPod(SPA_MEDIA_TYPE_video,
                                        SPA_MEDIA_SUBTYPE_raw,
                                        SPA_VIDEO_FORMAT_NV12,
                                        1920,
                                        1080,
                                        60,
                                        1,
                                        {kDrmFormatModLinear},
                                        /*dont_fixate=*/false);

    OfferedVideoFormat parsed{};
    ASSERT_TRUE(ParseRawVideoFormatPod(pod.buffer, pod.size, parsed));
    EXPECT_EQ(parsed.format, SpaVideoFormatKind::kNv12);
    EXPECT_EQ(parsed.width, 1920U);
    EXPECT_EQ(parsed.height, 1080U);
    EXPECT_EQ(parsed.fps_num, 60U);
    EXPECT_EQ(parsed.fps_den, 1U);
    EXPECT_EQ(parsed.min_stride, 1920U);
    EXPECT_TRUE(parsed.has_modifier);
    EXPECT_FALSE(parsed.dont_fixate);
    ASSERT_EQ(parsed.modifiers.size(), 1U);
    EXPECT_EQ(parsed.modifiers[0], kDrmFormatModLinear);
}

TEST(SpaFormatParserTest, ParsesModifierEnumWithDontFixateAndDeduplicates) {
    constexpr uint64_t kVendorTiled = 0x0100000000000004ULL;
    const BuiltPod pod = BuildFormatPod(SPA_MEDIA_TYPE_video,
                                        SPA_MEDIA_SUBTYPE_raw,
                                        SPA_VIDEO_FORMAT_BGRx,
                                        1920,
                                        1080,
                                        60,
                                        1,
                                        {kVendorTiled, kDrmFormatModLinear, kDrmFormatModInvalid},
                                        /*dont_fixate=*/true);

    OfferedVideoFormat parsed{};
    ASSERT_TRUE(ParseRawVideoFormatPod(pod.buffer, pod.size, parsed));
    EXPECT_EQ(parsed.format, SpaVideoFormatKind::kBgrx);
    EXPECT_TRUE(parsed.has_modifier);
    EXPECT_TRUE(parsed.dont_fixate);
    ASSERT_EQ(parsed.modifiers.size(), 3U);
    EXPECT_EQ(parsed.modifiers[0], kVendorTiled);
    EXPECT_EQ(parsed.modifiers[1], kDrmFormatModLinear);
    EXPECT_EQ(parsed.modifiers[2], kDrmFormatModInvalid);
    EXPECT_EQ(parsed.min_stride, 1920U * 4U);
}

TEST(SpaFormatParserTest, RejectsNonVideoAndMalformedPods) {
    const BuiltPod audio_pod = BuildFormatPod(SPA_MEDIA_TYPE_audio,
                                              SPA_MEDIA_SUBTYPE_raw,
                                              SPA_VIDEO_FORMAT_NV12,
                                              1920,
                                              1080,
                                              60,
                                              1,
                                              {},
                                              false);
    OfferedVideoFormat out{};
    EXPECT_FALSE(ParseRawVideoFormatPod(audio_pod.buffer, audio_pod.size, out));
    EXPECT_FALSE(ParseRawVideoFormatPod(nullptr, 0, out));
    EXPECT_FALSE(ParseRawVideoFormatPod(audio_pod.buffer, 4, out));

    // Truncated valid video pod.
    const BuiltPod valid = BuildFormatPod(SPA_MEDIA_TYPE_video,
                                          SPA_MEDIA_SUBTYPE_raw,
                                          SPA_VIDEO_FORMAT_NV12,
                                          1280,
                                          720,
                                          60,
                                          1,
                                          {kDrmFormatModLinear},
                                          false);
    EXPECT_FALSE(ParseRawVideoFormatPod(valid.buffer, valid.size - 8, out));

    // Unaligned pointer rejected.
    alignas(8) uint8_t unaligned[64]{};
    EXPECT_FALSE(ParseRawVideoFormatPod(unaligned + 1, 32, out));
}

TEST(SpaFormatParserTest, FiltersModifiersAndHandlesImplicitInvalid) {
    constexpr uint64_t kModA = 0x0200000000000001ULL;
    constexpr uint64_t kModB = 0x0200000000000002ULL;
    const std::vector<uint64_t> offered = {
        kDrmFormatModInvalid, kDrmFormatModLinear, kModA, kModA, kModB};

    const auto filtered = FilterValidDmaBufModifiers(offered, {kModA}, /*allow_implicit_invalid=*/true);
    ASSERT_EQ(filtered.size(), 3U);
    EXPECT_EQ(filtered[0], kModB);
    EXPECT_EQ(filtered[1], kDrmFormatModLinear);
    EXPECT_EQ(filtered[2], kDrmFormatModInvalid);

    const auto strict = FilterValidDmaBufModifiers(offered, {kModA}, /*allow_implicit_invalid=*/false);
    ASSERT_EQ(strict.size(), 2U);
    EXPECT_EQ(strict[0], kModB);
    EXPECT_EQ(strict[1], kDrmFormatModLinear);
}

TEST(SpaFormatParserTest, SelectsBestFormatAndFallsBackWhenModifiersRejected) {
    OfferedVideoFormat shm_nv12{};
    shm_nv12.format = SpaVideoFormatKind::kNv12;
    shm_nv12.width = 1920;
    shm_nv12.height = 1080;

    OfferedVideoFormat dmabuf_bgrx{};
    dmabuf_bgrx.format = SpaVideoFormatKind::kBgrx;
    dmabuf_bgrx.width = 1920;
    dmabuf_bgrx.height = 1080;
    dmabuf_bgrx.has_modifier = true;
    dmabuf_bgrx.dont_fixate = true;
    dmabuf_bgrx.modifiers = {0x1234ULL, kDrmFormatModLinear};

    const auto sel = SelectNegotiatedVideoFormat(
        {shm_nv12, dmabuf_bgrx}, 1920, 1080, /*prefer_dmabuf=*/true);
    ASSERT_TRUE(sel.found);
    EXPECT_TRUE(sel.use_dmabuf);
    EXPECT_TRUE(sel.needs_fixation);
    EXPECT_EQ(sel.format, SpaVideoFormatKind::kBgrx);
    EXPECT_EQ(sel.drm_fourcc, static_cast<uint32_t>(DRM_FORMAT_XRGB8888));
    EXPECT_EQ(sel.chosen_modifier, 0x1234ULL);

    // Reject all modifiers -> seamlessly selects SHM NV12.
    const auto fallback = SelectNegotiatedVideoFormat(
        {shm_nv12, dmabuf_bgrx}, 1920, 1080, /*prefer_dmabuf=*/true, {0x1234ULL, kDrmFormatModLinear});
    ASSERT_TRUE(fallback.found);
    EXPECT_FALSE(fallback.use_dmabuf);
    EXPECT_EQ(fallback.format, SpaVideoFormatKind::kNv12);
}

TEST(SpaFormatParserTest, ConvertsRgb32ToNv12AndValidatesArgs) {
    constexpr uint32_t kW = 4;
    constexpr uint32_t kH = 4;
    std::vector<uint8_t> bgrx(kW * kH * 4U, 0);
    // Pure white pixel in BGRx.
    for (std::size_t i = 0; i < kW * kH; ++i) {
        bgrx[i * 4U + 0] = 255;
        bgrx[i * 4U + 1] = 255;
        bgrx[i * 4U + 2] = 255;
        bgrx[i * 4U + 3] = 0;
    }

    std::vector<uint8_t> nv12(kW * kH * 3U / 2U, 0);
    ASSERT_TRUE(ConvertRgb32ToNv12(
        bgrx.data(), kW * 4U, kW, kH, SpaVideoFormatKind::kBgrx, nv12.data(), kW));

    // BT.709 limited-range white: Y ~ 235, U ~ 128, V ~ 128.
    EXPECT_NEAR(nv12[0], 235, 2);
    EXPECT_NEAR(nv12[kW * kH + 0], 128, 2);
    EXPECT_NEAR(nv12[kW * kH + 1], 128, 2);

    // Odd dimensions rejected.
    EXPECT_FALSE(ConvertRgb32ToNv12(
        bgrx.data(), kW * 4U, 3, kH, SpaVideoFormatKind::kBgrx, nv12.data(), kW));
    EXPECT_FALSE(ConvertRgb32ToNv12(
        bgrx.data(), kW * 4U, kW, kH, SpaVideoFormatKind::kNv12, nv12.data(), kW));
}

} // namespace
