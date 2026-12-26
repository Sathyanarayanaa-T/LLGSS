#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "core/clock.hpp"
#include "core/video_types.hpp"

namespace llgss::fakes {

/// Headless deterministic NV12 video source emitting SMPTE-style color bars and
/// a top-left high-contrast binary barcode encoding a magic header, 32-bit
/// `frame_id`, and 64-bit monotonic `pts_us`.
class SyntheticVideoCapture final : public core::IVideoCapture {
public:
    static constexpr uint32_t kBarcodeMagic = 0x4C475353u; // "LGSS"
    static constexpr uint32_t kBarcodeCellSize = 8;
    static constexpr uint32_t kBarcodeMarginX = 8;
    static constexpr uint32_t kBarcodeMarginY = 8;
    static constexpr uint32_t kBarcodeRowSpacing = 16; // 8px cell + 8px vertical gap
    static constexpr uint32_t kBarcodeBitsPerRow = 32;
    static constexpr uint32_t kBarcodeRows = 4;
    static constexpr uint32_t kBarcodeBoxWidth =
        kBarcodeMarginX * 2 + kBarcodeBitsPerRow * kBarcodeCellSize; // 272 px
    static constexpr uint32_t kBarcodeBoxHeight =
        kBarcodeMarginY * 2 + (kBarcodeRows - 1) * kBarcodeRowSpacing + kBarcodeCellSize; // 72 px

    struct DecodedBarcode {
        uint32_t magic = 0;
        uint32_t frame_id = 0;
        uint64_t pts_us = 0;
        bool valid = false;
    };

    explicit SyntheticVideoCapture(bool realtime_pacing = true);
    ~SyntheticVideoCapture() override;

    SyntheticVideoCapture(const SyntheticVideoCapture&) = delete;
    SyntheticVideoCapture& operator=(const SyntheticVideoCapture&) = delete;

    bool Initialize(const core::DisplayTarget& target) override;
    bool AcquireFrame(core::GpuFrame& out_frame, uint32_t timeout_ms) override;
    void ReleaseFrame(const core::GpuFrame& frame) override;
    void Stop() noexcept override;
    [[nodiscard]] uint64_t LastCaptureWorkUs() const noexcept override {
        return last_capture_work_us_.load(std::memory_order_relaxed);
    }

    void set_realtime_pacing(bool enabled) noexcept { realtime_pacing_ = enabled; }

    [[nodiscard]] uint64_t acquired_count() const noexcept;
    [[nodiscard]] uint64_t released_count() const noexcept;
    [[nodiscard]] uint64_t active_count() const noexcept;

    /// Encodes `frame_id` and `pts_us` into the top-left barcode region of an NV12 buffer.
    static void WriteBarcode(std::span<uint8_t> nv12_buffer,
                             uint32_t width,
                             uint32_t height,
                             uint32_t stride,
                             uint32_t frame_id,
                             uint64_t pts_us);

    /// Decodes the top-left barcode from an NV12 Y plane (samples inner 4x4 cell average).
    [[nodiscard]] static DecodedBarcode DecodeBarcode(std::span<const uint8_t> nv12_y_plane,
                                                      uint32_t width,
                                                      uint32_t height,
                                                      uint32_t stride);

private:
    struct BufferPool {
        std::mutex mutex;
        std::vector<std::vector<uint8_t>> free_buffers;
        std::size_t buffer_size = 0;
        std::atomic<uint64_t> acquired{0};
        std::atomic<uint64_t> released{0};
        std::atomic<uint64_t> active{0};
    };

    struct FrameAllocation {
        std::vector<uint8_t> bytes;
        std::shared_ptr<BufferPool> pool;
    };

    static void FrameDeleter(void* native_handle, int64_t native_fd, void* context) noexcept;
    void BuildColorBarsTemplate();

    core::DisplayTarget target_{};
    bool initialized_ = false;
    bool realtime_pacing_ = true;

    std::mutex state_mutex_;
    std::condition_variable cv_;
    bool stop_requested_ = false;

    core::TimePoint start_time_{};
    uint64_t next_frame_index_ = 0;

    std::vector<uint8_t> template_nv12_;
    std::shared_ptr<BufferPool> pool_;
    std::atomic<uint64_t> last_capture_work_us_{0};
};

} // namespace llgss::fakes
