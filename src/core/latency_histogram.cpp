#include "core/latency_histogram.hpp"

#include <algorithm>
#include <cmath>

namespace llgss::core {
namespace {

constexpr uint64_t kBand0EndUs = 2'000ULL;
constexpr uint64_t kBand0StepUs = 50ULL;

constexpr uint64_t kBand1EndUs = 10'000ULL;
constexpr uint64_t kBand1StepUs = 100ULL;

constexpr uint64_t kBand2EndUs = 50'000ULL;
constexpr uint64_t kBand2StepUs = 500ULL;

constexpr uint64_t kBand3EndUs = 250'000ULL;
constexpr uint64_t kBand3StepUs = 2'000ULL;

constexpr std::size_t kBand1Offset = LatencyHistogram::kBand0Buckets;
constexpr std::size_t kBand2Offset = kBand1Offset + LatencyHistogram::kBand1Buckets;
constexpr std::size_t kBand3Offset = kBand2Offset + LatencyHistogram::kBand2Buckets;

double ComputePercentileFromCounts(const std::array<uint64_t, LatencyHistogram::kNumBuckets>& counts,
                                   uint64_t total,
                                   double q) noexcept {
    if (total == 0) {
        return 0.0;
    }
    const double clamped_q = std::clamp(q, 0.0, 1.0);
    const double target = clamped_q * static_cast<double>(total);
    uint64_t cumulative = 0;

    for (std::size_t i = 0; i < LatencyHistogram::kNumBuckets; ++i) {
        const uint64_t c = counts[i];
        if (c == 0) {
            continue;
        }
        const uint64_t next = cumulative + c;
        if (static_cast<double>(next) >= target) {
            const double low = LatencyHistogram::BucketLowerMs(i);
            const double high = LatencyHistogram::BucketUpperMs(i);
            if (i == LatencyHistogram::kOverflowBucket || high <= low) {
                return low;
            }
            const double frac = std::clamp(
                (target - static_cast<double>(cumulative)) / static_cast<double>(c), 0.0, 1.0);
            return low + frac * (high - low);
        }
        cumulative = next;
    }
    return LatencyHistogram::BucketLowerMs(LatencyHistogram::kOverflowBucket);
}

} // namespace

std::size_t LatencyHistogram::BucketIndexForUs(uint64_t duration_us) noexcept {
    if (duration_us < kBand0EndUs) {
        return static_cast<std::size_t>(duration_us / kBand0StepUs);
    }
    if (duration_us < kBand1EndUs) {
        return kBand1Offset + static_cast<std::size_t>((duration_us - kBand0EndUs) / kBand1StepUs);
    }
    if (duration_us < kBand2EndUs) {
        return kBand2Offset + static_cast<std::size_t>((duration_us - kBand1EndUs) / kBand2StepUs);
    }
    if (duration_us < kBand3EndUs) {
        return kBand3Offset + static_cast<std::size_t>((duration_us - kBand2EndUs) / kBand3StepUs);
    }
    return kOverflowBucket;
}

double LatencyHistogram::BucketLowerMs(std::size_t index) noexcept {
    if (index < kBand1Offset) {
        return static_cast<double>(index * kBand0StepUs) / 1000.0;
    }
    if (index < kBand2Offset) {
        return static_cast<double>(kBand0EndUs + (index - kBand1Offset) * kBand1StepUs) / 1000.0;
    }
    if (index < kBand3Offset) {
        return static_cast<double>(kBand1EndUs + (index - kBand2Offset) * kBand2StepUs) / 1000.0;
    }
    if (index < kOverflowBucket) {
        return static_cast<double>(kBand2EndUs + (index - kBand3Offset) * kBand3StepUs) / 1000.0;
    }
    return static_cast<double>(kBand3EndUs) / 1000.0;
}

double LatencyHistogram::BucketUpperMs(std::size_t index) noexcept {
    if (index >= kOverflowBucket) {
        return static_cast<double>(kBand3EndUs) / 1000.0;
    }
    return BucketLowerMs(index + 1);
}

void LatencyHistogram::RecordUs(uint64_t duration_us) noexcept {
    const std::size_t idx = BucketIndexForUs(duration_us);
    buckets_[idx].fetch_add(1, std::memory_order_relaxed);
    total_count_.fetch_add(1, std::memory_order_relaxed);
    sum_us_.fetch_add(duration_us, std::memory_order_relaxed);

    uint64_t prev_max = max_us_.load(std::memory_order_relaxed);
    while (duration_us > prev_max &&
           !max_us_.compare_exchange_weak(prev_max, duration_us, std::memory_order_relaxed)) {
    }
}

void LatencyHistogram::RecordMs(double duration_ms) noexcept {
    if (!std::isfinite(duration_ms) || duration_ms <= 0.0) {
        RecordUs(0ULL);
        return;
    }
    constexpr double kMaxRecordableMs = 1.0e9;
    const double clamped_ms = std::min(duration_ms, kMaxRecordableMs);
    RecordUs(static_cast<uint64_t>(std::llround(clamped_ms * 1000.0)));
}

LatencyPercentiles LatencyHistogram::Snapshot() const noexcept {
    std::array<uint64_t, kNumBuckets> counts{};
    uint64_t total = 0;
    for (std::size_t i = 0; i < kNumBuckets; ++i) {
        const uint64_t c = buckets_[i].load(std::memory_order_relaxed);
        counts[i] = c;
        total += c;
    }

    LatencyPercentiles out{};
    out.count = total;
    if (total > 0) {
        out.p50_ms = ComputePercentileFromCounts(counts, total, 0.50);
        out.p95_ms = ComputePercentileFromCounts(counts, total, 0.95);
        out.p99_ms = ComputePercentileFromCounts(counts, total, 0.99);
        out.max_ms = static_cast<double>(max_us_.load(std::memory_order_relaxed)) / 1000.0;
        const uint64_t sum = sum_us_.load(std::memory_order_relaxed);
        const uint64_t denom = std::max<uint64_t>(1ULL, total_count_.load(std::memory_order_relaxed));
        out.mean_ms = static_cast<double>(sum) / (1000.0 * static_cast<double>(denom));
    }
    return out;
}

double LatencyHistogram::PercentileMs(double q) const noexcept {
    std::array<uint64_t, kNumBuckets> counts{};
    uint64_t total = 0;
    for (std::size_t i = 0; i < kNumBuckets; ++i) {
        const uint64_t c = buckets_[i].load(std::memory_order_relaxed);
        counts[i] = c;
        total += c;
    }
    return ComputePercentileFromCounts(counts, total, q);
}

void LatencyHistogram::Reset() noexcept {
    for (auto& bucket : buckets_) {
        bucket.store(0, std::memory_order_relaxed);
    }
    total_count_.store(0, std::memory_order_relaxed);
    sum_us_.store(0, std::memory_order_relaxed);
    max_us_.store(0, std::memory_order_relaxed);
}

} // namespace llgss::core
