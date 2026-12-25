#pragma once

#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>

namespace llgss::core {

/// Lock-free Single-Producer Single-Consumer (SPSC) ring buffer with
/// drop-oldest / overwrite-on-full semantics.
///
/// The producer never blocks and never mutates a slot currently owned by the
/// consumer. Internally, `Capacity + 2` cache-line-aligned slots are managed:
///   - 1 slot exclusively owned by the producer while staging a new item
///   - 1 slot exclusively owned by the consumer while moving an item out
///   - `Capacity` slots tracked atomically in a single packed 64-bit word
///     (FIFO queued slots followed by empty free slots)
///
/// When the queue is full (`count == Capacity`), `Push` atomically swaps its
/// staged slot into the back of the FIFO, reclaims the oldest queued slot,
/// immediately destroys that dropped item (invoking its RAII deleter on the
/// producer thread), and increments `dropped_count()` with release semantics.
template <typename T, std::size_t Capacity>
class SpscRingBuffer {
    static_assert(Capacity >= 1 && Capacity <= 14,
                  "SpscRingBuffer Capacity must be in [1, 14] for packed 64-bit lock-free state");
    static_assert(std::is_move_constructible_v<T>, "SpscRingBuffer value type must be move-constructible");

    static constexpr std::size_t kSlotCount = Capacity + 2;
    static constexpr uint64_t kBitsPerField = 4;
    static constexpr uint64_t kFieldMask = 0xFULL;

    struct QueueState {
        uint8_t count = 0;
        std::array<uint8_t, Capacity> slots{};
        // slots[0 .. count-1]         : queued items in FIFO order (0 = oldest)
        // slots[count .. Capacity-1]  : empty reusable slots
    };

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
    struct alignas(64) Slot {
        std::optional<T> value;
    };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

public:
    SpscRingBuffer() noexcept : state_(Pack(MakeInitialState())) {}

    SpscRingBuffer(const SpscRingBuffer&) = delete;
    SpscRingBuffer& operator=(const SpscRingBuffer&) = delete;
    SpscRingBuffer(SpscRingBuffer&&) = delete;
    SpscRingBuffer& operator=(SpscRingBuffer&&) = delete;

    ~SpscRingBuffer() = default;

    /// Enqueues an item without blocking. If the buffer already holds `Capacity`
    /// items, the oldest queued item is evicted and destroyed immediately.
    /// Must only be called from the single producer thread.
    template <typename U>
        requires std::constructible_from<T, U&&>
    void Push(U&& item) {
        const uint8_t staged = producer_slot_;
        slots_[staged].value.emplace(std::forward<U>(item));

        uint64_t old_packed = state_.load(std::memory_order_relaxed);
        uint8_t reclaimed_slot = 0;
        bool dropped = false;

        for (;;) {
            const QueueState cur = Unpack(old_packed);
            QueueState next = cur;

            if (cur.count < Capacity) {
                reclaimed_slot = cur.slots[cur.count];
                next.slots[cur.count] = staged;
                next.count = static_cast<uint8_t>(cur.count + 1);
                dropped = false;
            } else {
                // Full: evict oldest queued item (slots[0]), shift remaining left, append staged.
                reclaimed_slot = cur.slots[0];
                for (std::size_t i = 0; i + 1 < Capacity; ++i) {
                    next.slots[i] = cur.slots[i + 1];
                }
                next.slots[Capacity - 1] = staged;
                next.count = static_cast<uint8_t>(Capacity);
                dropped = true;
            }

            const uint64_t new_packed = Pack(next);
            if (state_.compare_exchange_weak(old_packed, new_packed,
                                             std::memory_order_acq_rel,
                                             std::memory_order_relaxed)) {
                break;
            }
        }

        producer_slot_ = reclaimed_slot;

        if (dropped) {
            // Destroy evicted item before publishing incremented dropped_count_.
            slots_[reclaimed_slot].value.reset();
            dropped_count_.fetch_add(1, std::memory_order_release);
        }
        pushed_count_.fetch_add(1, std::memory_order_release);
    }

    /// Removes and returns the oldest queued item, or `std::nullopt` if empty.
    /// Must only be called from the single consumer thread.
    [[nodiscard]] std::optional<T> Pop() {
        const uint8_t empty_return_slot = consumer_slot_;

        uint64_t old_packed = state_.load(std::memory_order_relaxed);
        uint8_t acquired_slot = 0;

        for (;;) {
            const QueueState cur = Unpack(old_packed);
            if (cur.count == 0) {
                return std::nullopt;
            }

            QueueState next = cur;
            acquired_slot = cur.slots[0];
            for (std::size_t i = 0; i + 1 < cur.count; ++i) {
                next.slots[i] = cur.slots[i + 1];
            }
            next.slots[cur.count - 1] = empty_return_slot;
            next.count = static_cast<uint8_t>(cur.count - 1);

            const uint64_t new_packed = Pack(next);
            if (state_.compare_exchange_weak(old_packed, new_packed,
                                             std::memory_order_acq_rel,
                                             std::memory_order_relaxed)) {
                break;
            }
        }

        consumer_slot_ = acquired_slot;
        T out = std::move(*slots_[acquired_slot].value);
        // Reset moved-from optional so this slot is empty before it is later returned.
        slots_[acquired_slot].value.reset();
        popped_count_.fetch_add(1, std::memory_order_release);
        return out;
    }

    /// Drains all currently queued items (consumer-thread safe).
    void Drain() {
        while (Pop().has_value()) {
        }
    }

    /// Resets queued items and all counters. Caller must guarantee neither producer
    /// nor consumer is concurrently accessing the buffer.
    void Reset() {
        Drain();
        dropped_count_.store(0, std::memory_order_release);
        pushed_count_.store(0, std::memory_order_release);
        popped_count_.store(0, std::memory_order_release);
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept { return Capacity; }

    [[nodiscard]] std::size_t size() const noexcept {
        return static_cast<std::size_t>(Unpack(state_.load(std::memory_order_acquire)).count);
    }

    [[nodiscard]] bool empty() const noexcept { return size() == 0; }

    [[nodiscard]] uint64_t dropped_count() const noexcept {
        return dropped_count_.load(std::memory_order_acquire);
    }

    [[nodiscard]] uint64_t pushed_count() const noexcept {
        return pushed_count_.load(std::memory_order_acquire);
    }

    [[nodiscard]] uint64_t popped_count() const noexcept {
        return popped_count_.load(std::memory_order_acquire);
    }

private:
    static constexpr QueueState MakeInitialState() noexcept {
        QueueState s{};
        s.count = 0;
        for (std::size_t i = 0; i < Capacity; ++i) {
            // Slot 0 starts owned by producer, slot 1 by consumer, slots 2..Capacity+1 start free.
            s.slots[i] = static_cast<uint8_t>(i + 2);
        }
        return s;
    }

    static constexpr uint64_t Pack(const QueueState& s) noexcept {
        uint64_t packed = static_cast<uint64_t>(s.count) & kFieldMask;
        for (std::size_t i = 0; i < Capacity; ++i) {
            packed |= (static_cast<uint64_t>(s.slots[i]) & kFieldMask) << (kBitsPerField * (i + 1));
        }
        return packed;
    }

    static constexpr QueueState Unpack(uint64_t packed) noexcept {
        QueueState s{};
        s.count = static_cast<uint8_t>(packed & kFieldMask);
        for (std::size_t i = 0; i < Capacity; ++i) {
            s.slots[i] = static_cast<uint8_t>((packed >> (kBitsPerField * (i + 1))) & kFieldMask);
        }
        return s;
    }

    std::array<Slot, kSlotCount> slots_{};
    std::atomic<uint64_t> state_{0};

    // Exclusive per-thread slot indices (aligned to prevent false sharing).
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
    alignas(64) uint8_t producer_slot_ = 0;
    alignas(64) uint8_t consumer_slot_ = 1;
    alignas(64) std::atomic<uint64_t> dropped_count_{0};
    std::atomic<uint64_t> pushed_count_{0};
    std::atomic<uint64_t> popped_count_{0};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
};

} // namespace llgss::core
