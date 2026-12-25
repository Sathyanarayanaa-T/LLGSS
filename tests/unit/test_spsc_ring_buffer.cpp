#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "core/clock.hpp"
#include "core/spsc_ring_buffer.hpp"
#include "core/video_types.hpp"

namespace {

struct DeleterCounters {
    std::atomic<uint64_t> created{0};
    std::atomic<uint64_t> destroyed{0};
    std::atomic<uint64_t> last_destroyed_fd{0};
};

void TrackedFrameDeleter(void* native_handle, int64_t native_fd, void* context) noexcept {
    (void)native_handle;
    auto* counters = static_cast<DeleterCounters*>(context);
    counters->last_destroyed_fd.store(static_cast<uint64_t>(native_fd), std::memory_order_release);
    counters->destroyed.fetch_add(1, std::memory_order_release);
}

llgss::core::GpuFrame MakeTrackedFrame(uint64_t id, DeleterCounters& counters) {
    counters.created.fetch_add(1, std::memory_order_release);
    llgss::core::GpuFrame frame;
    frame.native_fd = static_cast<int64_t>(id);
    frame.frame_id = id;
    frame.pts_us = llgss::core::NowUs();
    frame.format = llgss::core::PixelFormat::kDmaBuf;
    frame.is_zero_copy = true;
    frame.deleter = &TrackedFrameDeleter;
    frame.deleter_context = &counters;
    return frame;
}

TEST(MonotonicClockTest, TimestampIsMonotonicallyNonDecreasing) {
    llgss::core::MonotonicClock clk;
    const uint64_t t0 = llgss::core::NowUs();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const uint64_t t1 = llgss::core::NowUs();
    EXPECT_GE(t1, t0);
    EXPECT_GE(clk.ElapsedUs(), 1000u);

    clk.Reset();
    EXPECT_LE(clk.ElapsedUs(), 50000u);
}

TEST(SpscRingBufferTest, CapacityOneOverwritesOldestAndInvokesDeleter) {
    llgss::core::SpscRingBuffer<llgss::core::GpuFrame, 1> rb;
    DeleterCounters counters;

    EXPECT_TRUE(rb.empty());
    EXPECT_EQ(rb.capacity(), 1u);
    EXPECT_FALSE(rb.Pop().has_value());

    rb.Push(MakeTrackedFrame(1, counters));
    EXPECT_EQ(rb.size(), 1u);
    EXPECT_EQ(rb.dropped_count(), 0u);
    EXPECT_EQ(counters.destroyed.load(), 0u);

    // Second push evicts frame 1 immediately.
    rb.Push(MakeTrackedFrame(2, counters));
    EXPECT_EQ(rb.size(), 1u);
    EXPECT_EQ(rb.dropped_count(), 1u);
    EXPECT_EQ(counters.destroyed.load(), 1u);
    EXPECT_EQ(counters.last_destroyed_fd.load(), 1u);

    // Third push evicts frame 2 immediately.
    rb.Push(MakeTrackedFrame(3, counters));
    EXPECT_EQ(rb.size(), 1u);
    EXPECT_EQ(rb.dropped_count(), 2u);
    EXPECT_EQ(counters.destroyed.load(), 2u);
    EXPECT_EQ(counters.last_destroyed_fd.load(), 2u);

    {
        auto popped = rb.Pop();
        ASSERT_TRUE(popped.has_value());
        EXPECT_EQ(popped->frame_id, 3u);
        EXPECT_EQ(counters.destroyed.load(), 2u);
    }
    EXPECT_EQ(counters.destroyed.load(), 3u);
    EXPECT_TRUE(rb.empty());
    EXPECT_FALSE(rb.Pop().has_value());
}

TEST(SpscRingBufferTest, CapacityTwoPreservesFifoAndDropsOldestOnOverflow) {
    llgss::core::SpscRingBuffer<llgss::core::GpuFrame, 2> rb;
    DeleterCounters counters;

    rb.Push(MakeTrackedFrame(10, counters));
    rb.Push(MakeTrackedFrame(11, counters));
    EXPECT_EQ(rb.size(), 2u);
    EXPECT_EQ(rb.dropped_count(), 0u);

    // Pushing 12 evicts 10, keeps [11, 12].
    rb.Push(MakeTrackedFrame(12, counters));
    EXPECT_EQ(rb.size(), 2u);
    EXPECT_EQ(rb.dropped_count(), 1u);
    EXPECT_EQ(counters.destroyed.load(), 1u);
    EXPECT_EQ(counters.last_destroyed_fd.load(), 10u);

    // Pushing 13 evicts 11, keeps [12, 13].
    rb.Push(MakeTrackedFrame(13, counters));
    EXPECT_EQ(rb.size(), 2u);
    EXPECT_EQ(rb.dropped_count(), 2u);
    EXPECT_EQ(counters.destroyed.load(), 2u);
    EXPECT_EQ(counters.last_destroyed_fd.load(), 11u);

    auto f12 = rb.Pop();
    auto f13 = rb.Pop();
    ASSERT_TRUE(f12.has_value());
    ASSERT_TRUE(f13.has_value());
    EXPECT_EQ(f12->frame_id, 12u);
    EXPECT_EQ(f13->frame_id, 13u);
    EXPECT_TRUE(rb.empty());
    f12.reset();
    f13.reset();
    EXPECT_EQ(counters.destroyed.load(), 4u);
}

TEST(SpscRingBufferTest, WrapAroundAndStalledConsumerNeverBlockProducer) {
    llgss::core::SpscRingBuffer<llgss::core::GpuFrame, 2> rb;
    DeleterCounters counters;

    // Interleaved wrap-around cycles.
    for (uint64_t i = 1; i <= 50; ++i) {
        rb.Push(MakeTrackedFrame(i, counters));
        auto popped = rb.Pop();
        ASSERT_TRUE(popped.has_value());
        EXPECT_EQ(popped->frame_id, i);
    }
    EXPECT_EQ(rb.dropped_count(), 0u);
    EXPECT_EQ(counters.created.load(), 50u);
    EXPECT_EQ(counters.destroyed.load(), 50u);

    // Stall consumer completely: producer pushes 1,000 frames without blocking.
    constexpr uint64_t kStalledPushes = 1000;
    for (uint64_t i = 1; i <= kStalledPushes; ++i) {
        rb.Push(MakeTrackedFrame(100 + i, counters));
    }
    EXPECT_EQ(rb.size(), 2u);
    EXPECT_EQ(rb.dropped_count(), kStalledPushes - 2);
    EXPECT_EQ(counters.destroyed.load(), 50u + kStalledPushes - 2);

    auto second_last = rb.Pop();
    auto last = rb.Pop();
    ASSERT_TRUE(second_last.has_value());
    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(second_last->frame_id, 100 + kStalledPushes - 1);
    EXPECT_EQ(last->frame_id, 100 + kStalledPushes);
    second_last.reset();
    last.reset();
    EXPECT_EQ(counters.destroyed.load(), counters.created.load());
}

TEST(SpscRingBufferTest, DestructorReleasesRemainingOwnedFrames) {
    DeleterCounters counters;
    {
        llgss::core::SpscRingBuffer<llgss::core::GpuFrame, 2> rb;
        rb.Push(MakeTrackedFrame(1, counters));
        rb.Push(MakeTrackedFrame(2, counters));
        EXPECT_EQ(counters.destroyed.load(), 0u);
    }
    EXPECT_EQ(counters.destroyed.load(), 2u);
}

TEST(SpscRingBufferSanitizerTest, ConcurrentStress150kCapacityOne) {
    constexpr uint64_t kTotalItems = 150000;
    llgss::core::SpscRingBuffer<llgss::core::GpuFrame, 1> rb;
    DeleterCounters counters;
    std::atomic<bool> producer_done{false};
    std::atomic<uint64_t> consumed{0};
    std::atomic<bool> order_ok{true};

    std::thread producer([&]() {
        for (uint64_t i = 1; i <= kTotalItems; ++i) {
            rb.Push(MakeTrackedFrame(i, counters));
        }
        producer_done.store(true, std::memory_order_release);
    });

    std::thread consumer([&]() {
        uint64_t last_id = 0;
        for (;;) {
            if (auto item = rb.Pop(); item.has_value()) {
                if (item->frame_id <= last_id) {
                    order_ok.store(false, std::memory_order_release);
                }
                last_id = item->frame_id;
                consumed.fetch_add(1, std::memory_order_relaxed);
            } else if (producer_done.load(std::memory_order_acquire) && rb.empty()) {
                break;
            } else {
                std::this_thread::yield();
            }
        }
    });

    producer.join();
    consumer.join();

    // Drain any item pushed concurrently with the exit check.
    while (auto item = rb.Pop()) {
        consumed.fetch_add(1, std::memory_order_relaxed);
    }

    EXPECT_TRUE(order_ok.load());
    EXPECT_EQ(rb.pushed_count(), kTotalItems);
    EXPECT_EQ(consumed.load() + rb.dropped_count(), kTotalItems);
    EXPECT_EQ(counters.created.load(), kTotalItems);
    EXPECT_EQ(counters.destroyed.load(), kTotalItems);
}

TEST(SpscRingBufferSanitizerTest, ConcurrentStress150kCapacityTwo) {
    constexpr uint64_t kTotalItems = 150000;
    llgss::core::SpscRingBuffer<llgss::core::GpuFrame, 2> rb;
    DeleterCounters counters;
    std::atomic<bool> producer_done{false};
    std::atomic<uint64_t> consumed{0};
    std::atomic<bool> order_ok{true};

    std::thread producer([&]() {
        for (uint64_t i = 1; i <= kTotalItems; ++i) {
            rb.Push(MakeTrackedFrame(i, counters));
        }
        producer_done.store(true, std::memory_order_release);
    });

    std::thread consumer([&]() {
        uint64_t last_id = 0;
        for (;;) {
            if (auto item = rb.Pop(); item.has_value()) {
                if (item->frame_id <= last_id) {
                    order_ok.store(false, std::memory_order_release);
                }
                last_id = item->frame_id;
                consumed.fetch_add(1, std::memory_order_relaxed);
            } else if (producer_done.load(std::memory_order_acquire) && rb.empty()) {
                break;
            } else {
                std::this_thread::yield();
            }
        }
    });

    producer.join();
    consumer.join();

    while (auto item = rb.Pop()) {
        consumed.fetch_add(1, std::memory_order_relaxed);
    }

    EXPECT_TRUE(order_ok.load());
    EXPECT_EQ(rb.pushed_count(), kTotalItems);
    EXPECT_EQ(consumed.load() + rb.dropped_count(), kTotalItems);
    EXPECT_EQ(counters.created.load(), kTotalItems);
    EXPECT_EQ(counters.destroyed.load(), kTotalItems);
}

TEST(SpscRingBufferTest, GpuFrameMoveSemanticsAndDoubleResetSafety) {
    DeleterCounters counters;
    {
        llgss::core::GpuFrame a = MakeTrackedFrame(42, counters);
        EXPECT_TRUE(static_cast<bool>(a));

        llgss::core::GpuFrame b = std::move(a);
        EXPECT_FALSE(static_cast<bool>(a));
        EXPECT_TRUE(static_cast<bool>(b));
        EXPECT_EQ(b.native_fd, 42);
        EXPECT_EQ(counters.destroyed.load(), 0u);

        a.Reset(); // Moved-from reset must be a no-op.
        EXPECT_EQ(counters.destroyed.load(), 0u);

        b = MakeTrackedFrame(99, counters); // Move-assign must destroy previous frame 42.
        EXPECT_EQ(counters.destroyed.load(), 1u);
        EXPECT_EQ(counters.last_destroyed_fd.load(), 42u);
    }
    EXPECT_EQ(counters.destroyed.load(), 2u);
    EXPECT_EQ(counters.last_destroyed_fd.load(), 99u);
}

} // namespace
