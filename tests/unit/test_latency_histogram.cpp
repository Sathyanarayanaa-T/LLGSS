#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <thread>
#include <vector>

#include "core/latency_histogram.hpp"

namespace llgss::core {
namespace {

TEST(LatencyHistogramTest, EmptyHistogramReturnsZeros) {
    LatencyHistogram hist;
    const auto snap = hist.Snapshot();
    EXPECT_EQ(snap.count, 0U);
    EXPECT_DOUBLE_EQ(snap.p50_ms, 0.0);
    EXPECT_DOUBLE_EQ(snap.p95_ms, 0.0);
    EXPECT_DOUBLE_EQ(snap.p99_ms, 0.0);
    EXPECT_DOUBLE_EQ(snap.max_ms, 0.0);
    EXPECT_DOUBLE_EQ(snap.mean_ms, 0.0);
    EXPECT_EQ(hist.Count(), 0U);
}

TEST(LatencyHistogramTest, KnownUniformDistributionAccuratePercentiles) {
    LatencyHistogram hist;
    // 1000 samples linearly spaced from 100 us (0.1 ms) to 10,000 us (10.0 ms).
    for (int i = 1; i <= 1000; ++i) {
        hist.RecordUs(static_cast<uint64_t>(i * 10));
    }

    const auto snap = hist.Snapshot();
    EXPECT_EQ(snap.count, 1000U);
    EXPECT_NEAR(snap.p50_ms, 5.0, 0.15);
    EXPECT_NEAR(snap.p95_ms, 9.5, 0.15);
    EXPECT_NEAR(snap.p99_ms, 9.9, 0.15);
    EXPECT_NEAR(snap.mean_ms, 5.005, 0.01);
    EXPECT_NEAR(snap.max_ms, 10.0, 0.001);
}

TEST(LatencyHistogramTest, HighResolutionSubTwoMsBand) {
    LatencyHistogram hist;
    for (int i = 0; i < 200; ++i) {
        // 0..1990 us in 10 us steps
        hist.RecordUs(static_cast<uint64_t>(i * 10));
    }
    const auto snap = hist.Snapshot();
    EXPECT_EQ(snap.count, 200U);
    EXPECT_NEAR(snap.p50_ms, 1.0, 0.08);
    EXPECT_NEAR(snap.p95_ms, 1.9, 0.08);
    EXPECT_NEAR(snap.p99_ms, 1.98, 0.08);
}

TEST(LatencyHistogramTest, OverflowClampsPercentilesAndSanitizesNonFinite) {
    LatencyHistogram hist;
    hist.RecordMs(-5.0);
    hist.RecordMs(std::numeric_limits<double>::quiet_NaN());
    hist.RecordMs(std::numeric_limits<double>::infinity());
    for (int i = 0; i < 97; ++i) {
        hist.RecordMs(500.0); // Exceeds 250 ms overflow bucket
    }

    const auto snap = hist.Snapshot();
    EXPECT_EQ(snap.count, 100U);
    EXPECT_DOUBLE_EQ(snap.p50_ms, 250.0);
    EXPECT_DOUBLE_EQ(snap.p95_ms, 250.0);
    EXPECT_DOUBLE_EQ(snap.p99_ms, 250.0);
    EXPECT_DOUBLE_EQ(snap.max_ms, 500.0);
}

TEST(LatencyHistogramTest, BoundedMemoryOver100kSamplesAndReset) {
    static_assert(sizeof(LatencyHistogram) <= 4096,
                  "LatencyHistogram must remain compact fixed-size bounded memory");
    LatencyHistogram hist;
    constexpr uint64_t kSamples = 120'000ULL;
    for (uint64_t i = 0; i < kSamples; ++i) {
        hist.RecordUs(500ULL + (i % 4000ULL));
    }

    const auto snap = hist.Snapshot();
    EXPECT_EQ(snap.count, kSamples);
    EXPECT_NEAR(snap.p50_ms, 2.5, 0.15);
    EXPECT_NEAR(snap.p95_ms, 4.3, 0.15);
    EXPECT_NEAR(snap.p99_ms, 4.46, 0.15);

    hist.Reset();
    const auto cleared = hist.Snapshot();
    EXPECT_EQ(cleared.count, 0U);
    EXPECT_DOUBLE_EQ(cleared.p50_ms, 0.0);
    EXPECT_DOUBLE_EQ(cleared.max_ms, 0.0);
}

TEST(LatencyHistogramTest, ConcurrentWritersAndReaderAreRaceFree) {
    LatencyHistogram hist;
    constexpr int kWriters = 4;
    constexpr int kPerThread = 10'000;
    std::atomic<bool> done{false};

    std::vector<std::thread> threads;
    for (int t = 0; t < kWriters; ++t) {
        threads.emplace_back([&hist, t]() {
            for (int i = 0; i < kPerThread; ++i) {
                hist.RecordUs(static_cast<uint64_t>(200 + ((i + t * 37) % 5000)));
            }
        });
    }

    std::thread reader([&hist, &done]() {
        while (!done.load(std::memory_order_acquire)) {
            const auto s = hist.Snapshot();
            EXPECT_LE(s.p50_ms, s.p95_ms + 1e-9);
            EXPECT_LE(s.p95_ms, s.p99_ms + 1e-9);
        }
    });

    for (auto& th : threads) {
        th.join();
    }
    done.store(true, std::memory_order_release);
    reader.join();

    EXPECT_EQ(hist.Count(), static_cast<uint64_t>(kWriters * kPerThread));
}

} // namespace
} // namespace llgss::core
