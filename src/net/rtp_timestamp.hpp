#pragma once

#include <cstdint>

namespace llgss::net {

inline constexpr uint32_t kVideoRtpClockRate = 90000U;
inline constexpr uint32_t kAudioRtpClockRate = 48000U;

/// Converts a monotonic timestamp in microseconds (`pts_us`) to a 32-bit RTP timestamp
/// at `clock_rate` Hz with safe unsigned modulo-2^32 wrap-around.
[[nodiscard]] constexpr uint32_t PtsUsToRtpTimestamp(uint64_t pts_us,
                                                     uint32_t clock_rate,
                                                     uint32_t start_timestamp = 0) noexcept {
    constexpr uint64_t kMicrosPerSecond = 1000000ULL;
    const uint64_t seconds = pts_us / kMicrosPerSecond;
    const uint64_t rem_us = pts_us % kMicrosPerSecond;

    // `rem_us * clock_rate` is at most ~9e10 for 90 kHz, well within uint64_t.
    // `seconds * clock_rate` wraps cleanly modulo 2^64, which is congruent mod 2^32.
    const uint64_t sec_ticks = seconds * static_cast<uint64_t>(clock_rate);
    const uint64_t rem_ticks = (rem_us * static_cast<uint64_t>(clock_rate)) / kMicrosPerSecond;
    return static_cast<uint32_t>(start_timestamp + static_cast<uint32_t>(sec_ticks + rem_ticks));
}

/// Converts monotonic `pts_us` to a 90 kHz H.264 video RTP timestamp.
[[nodiscard]] constexpr uint32_t VideoPtsUsToRtpTimestamp(uint64_t pts_us,
                                                          uint32_t start_timestamp = 0) noexcept {
    return PtsUsToRtpTimestamp(pts_us, kVideoRtpClockRate, start_timestamp);
}

/// Converts monotonic `pts_us` to a 48 kHz Opus audio RTP timestamp.
[[nodiscard]] constexpr uint32_t AudioPtsUsToRtpTimestamp(uint64_t pts_us,
                                                          uint32_t start_timestamp = 0) noexcept {
    return PtsUsToRtpTimestamp(pts_us, kAudioRtpClockRate, start_timestamp);
}

/// RFC 3550 wrap-around-safe signed difference (`newer - older`).
[[nodiscard]] constexpr int32_t RtpTimestampDelta(uint32_t newer, uint32_t older) noexcept {
    return static_cast<int32_t>(newer - older);
}

/// Returns true if RTP timestamp `a` is strictly newer than `b` in modulo-2^32 serial space.
[[nodiscard]] constexpr bool IsRtpTimestampNewer(uint32_t a, uint32_t b) noexcept {
    return RtpTimestampDelta(a, b) > 0;
}

} // namespace llgss::net
