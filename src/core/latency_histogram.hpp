#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace llgss::core {

struct LatencyPercentiles {
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double max_ms = 0.0;
    double mean_ms = 0.0;
    uint64_t count = 0;
};

/// Bounded-memory, lock-free fixed-bucket latency histogram.
///
/// Bucket layout (301 buckets, ~2.4 KiB static array, zero heap growth):
///   - [0,    2)   ms : 40 buckets @  0.05 ms ( 50 us)
///   - [2,   10)   ms : 80 buckets @  0.10 ms (100 us)
///   - [10,  50)   ms : 80 buckets @  0.50 ms (500 us)
///   - [50, 250)   ms : 100 buckets @ 2.00 ms (2000 us)
///   - [250, +inf) ms :  1 overflow bucket (clamped to 250.0 ms for percentiles)
///
/// Recording is wait-free (relaxed atomic increment + max CAS).
/// Snapshots compute percentiles from the summed bucket counts in a single pass.
class LatencyHistogram {
public:
    static constexpr std::size_t kBand0Buckets = 40;  // 0..2 ms   @ 50 us
    static constexpr std::size_t kBand1Buckets = 80;  // 2..10 ms  @ 100 us
    static constexpr std::size_t kBand2Buckets = 80;  // 10..50 ms @ 500 us
    static constexpr std::size_t kBand3Buckets = 100; // 50..250 ms @ 2000 us
    static constexpr std::size_t kOverflowBucket =
        kBand0Buckets + kBand1Buckets + kBand2Buckets + kBand3Buckets;
    static constexpr std::size_t kNumBuckets = kOverflowBucket + 1;
    static constexpr uint64_t kMaxTrackedUs = 250'000ULL;

    LatencyHistogram() noexcept = default;

    LatencyHistogram(const LatencyHistogram&) = delete;
    LatencyHistogram& operator=(const LatencyHistogram&) = delete;

    /// Records a sample duration in microseconds (wait-free).
    void RecordUs(uint64_t duration_us) noexcept;

    /// Records a sample duration in milliseconds (non-finite / negative values clamped to 0).
    void RecordMs(double duration_ms) noexcept;

    /// Computes p50/p95/p99/max/mean in milliseconds from the current bounded buckets.
    [[nodiscard]] LatencyPercentiles Snapshot() const noexcept;

    /// Computes a single percentile `q` in [0.0, 1.0] (milliseconds).
    [[nodiscard]] double PercentileMs(double q) const noexcept;

    /// Returns total recorded sample count.
    [[nodiscard]] uint64_t Count() const noexcept {
        return total_count_.load(std::memory_order_relaxed);
    }

    /// Resets all buckets and summary counters to zero.
    void Reset() noexcept;

    [[nodiscard]] static std::size_t BucketIndexForUs(uint64_t duration_us) noexcept;
    [[nodiscard]] static double BucketLowerMs(std::size_t index) noexcept;
    [[nodiscard]] static double BucketUpperMs(std::size_t index) noexcept;

private:
    std::array<std::atomic<uint64_t>, kNumBuckets> buckets_{};
    std::atomic<uint64_t> total_count_{0};
    std::atomic<uint64_t> sum_us_{0};
    std::atomic<uint64_t> max_us_{0};
};

} // namespace llgss::core
