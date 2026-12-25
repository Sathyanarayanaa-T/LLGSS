#pragma once

#include <chrono>
#include <cstdint>

namespace llgss::core {

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

/// Converts a steady_clock time_point to monotonically non-decreasing microseconds.
inline uint64_t ToMicroseconds(TimePoint tp) noexcept {
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(tp.time_since_epoch()).count();
    return us > 0 ? static_cast<uint64_t>(us) : 0ULL;
}

/// Returns the current monotonic timestamp in microseconds (shared across all pipeline stages).
inline uint64_t NowUs() noexcept {
    return ToMicroseconds(Clock::now());
}

/// Thin monotonic clock wrapper providing elapsed-time helpers around std::chrono::steady_clock.
class MonotonicClock {
public:
    MonotonicClock() noexcept : start_(Clock::now()) {}

    [[nodiscard]] static TimePoint Now() noexcept { return Clock::now(); }

    [[nodiscard]] static uint64_t TimestampUs() noexcept { return NowUs(); }

    [[nodiscard]] uint64_t ElapsedUs() const noexcept {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start_).count();
        return us > 0 ? static_cast<uint64_t>(us) : 0ULL;
    }

    void Reset() noexcept { start_ = Clock::now(); }

private:
    TimePoint start_;
};

} // namespace llgss::core
