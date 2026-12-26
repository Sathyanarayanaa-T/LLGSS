#include "fakes/synthetic_video_capture.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>

namespace llgss::fakes {
namespace {

struct YuvColor {
    uint8_t y;
    uint8_t u;
    uint8_t v;
};

// Standard 8-bar SMPTE-style color bars (BT.601 studio swing).
constexpr std::array<YuvColor, 8> kSmpteBars{{
    {235, 128, 128}, // White (75%+)
    {210, 16, 146},  // Yellow
    {170, 166, 16},  // Cyan
    {145, 54, 34},   // Green
    {106, 202, 222}, // Magenta
    {81, 90, 240},   // Red
    {41, 240, 110},  // Blue
    {16, 128, 128},  // Black
}};

constexpr uint8_t kBarcodeBlackY = 16;
constexpr uint8_t kBarcodeWhiteY = 235;
constexpr uint8_t kBarcodeThresholdY = 125;
constexpr uint8_t kNeutralChroma = 128;
constexpr std::size_t kMaxPooledBuffers = 8;

void WriteRowBits(std::span<uint8_t> y_plane, uint32_t stride, uint32_t row_y, uint32_t value) {
    for (uint32_t bit = 0; bit < SyntheticVideoCapture::kBarcodeBitsPerRow; ++bit) {
        const bool is_one = ((value >> (31u - bit)) & 1u) != 0u;
        const uint8_t luma = is_one ? kBarcodeWhiteY : kBarcodeBlackY;
        const uint32_t start_x =
            SyntheticVideoCapture::kBarcodeMarginX + bit * SyntheticVideoCapture::kBarcodeCellSize;
        for (uint32_t dy = 0; dy < SyntheticVideoCapture::kBarcodeCellSize; ++dy) {
            uint8_t* dst = y_plane.data() + static_cast<std::size_t>(row_y + dy) * stride + start_x;
            std::memset(dst, luma, SyntheticVideoCapture::kBarcodeCellSize);
        }
    }
}

uint32_t ReadRowBits(std::span<const uint8_t> y_plane, uint32_t stride, uint32_t row_y) {
    uint32_t value = 0;
    for (uint32_t bit = 0; bit < SyntheticVideoCapture::kBarcodeBitsPerRow; ++bit) {
        const uint32_t start_x =
            SyntheticVideoCapture::kBarcodeMarginX + bit * SyntheticVideoCapture::kBarcodeCellSize;
        // Sample inner 4x4 region of each 8x8 cell for resilience to lossy ringing.
        uint32_t sum = 0;
        for (uint32_t dy = 2; dy < 6; ++dy) {
            const uint8_t* row = y_plane.data() + static_cast<std::size_t>(row_y + dy) * stride + start_x;
            for (uint32_t dx = 2; dx < 6; ++dx) {
                sum += row[dx];
            }
        }
        const uint32_t avg = sum / 16u;
        value = (value << 1u) | (avg >= kBarcodeThresholdY ? 1u : 0u);
    }
    return value;
}

} // namespace

SyntheticVideoCapture::SyntheticVideoCapture(bool realtime_pacing)
    : realtime_pacing_(realtime_pacing), pool_(std::make_shared<BufferPool>()) {}

SyntheticVideoCapture::~SyntheticVideoCapture() {
    Stop();
}

bool SyntheticVideoCapture::Initialize(const core::DisplayTarget& target) {
    if (target.width < kBarcodeBoxWidth || target.height < kBarcodeBoxHeight || target.fps == 0) {
        return false;
    }
    if ((target.width % 2) != 0 || (target.height % 2) != 0) {
        return false;
    }

    std::lock_guard<std::mutex> lock(state_mutex_);
    target_ = target;
    stop_requested_ = false;
    next_frame_index_ = 0;
    start_time_ = core::Clock::now();

    const std::size_t y_size = static_cast<std::size_t>(target_.width) * target_.height;
    const std::size_t uv_size = y_size / 2;
    const std::size_t total_size = y_size + uv_size;

    {
        std::lock_guard<std::mutex> pool_lock(pool_->mutex);
        if (pool_->buffer_size != total_size) {
            pool_->free_buffers.clear();
            pool_->buffer_size = total_size;
        }
        pool_->acquired.store(0, std::memory_order_release);
        pool_->released.store(0, std::memory_order_release);
        pool_->active.store(0, std::memory_order_release);
    }

    BuildColorBarsTemplate();
    initialized_ = true;
    return true;
}

bool SyntheticVideoCapture::AcquireFrame(core::GpuFrame& out_frame, uint32_t timeout_ms) {
    std::unique_lock<std::mutex> lock(state_mutex_);
    if (!initialized_ || stop_requested_) {
        return false;
    }

    const uint64_t frame_index = next_frame_index_;
    const auto frame_offset =
        std::chrono::nanoseconds((frame_index * 1'000'000'000ULL) / static_cast<uint64_t>(target_.fps));
    const core::TimePoint target_time = start_time_ + frame_offset;

    if (realtime_pacing_) {
        const core::TimePoint now = core::Clock::now();
        if (target_time > now) {
            const core::TimePoint deadline = now + std::chrono::milliseconds(timeout_ms);
            const core::TimePoint wait_until = std::min(target_time, deadline);
            cv_.wait_until(lock, wait_until, [this]() { return stop_requested_; });
            if (stop_requested_) {
                return false;
            }
            if (core::Clock::now() < target_time) {
                return false; // Timed out before next frame slot.
            }
        }
    }

    ++next_frame_index_;
    const uint64_t pts_us =
        realtime_pacing_
            ? core::NowUs()
            : core::ToMicroseconds(target_time);
    const uint32_t width = target_.width;
    const uint32_t height = target_.height;
    const std::size_t frame_size = template_nv12_.size();
    const auto pool = pool_;
    lock.unlock();

    const auto work_start = core::Clock::now();
    auto* alloc = new FrameAllocation();
    alloc->pool = pool;
    {
        std::lock_guard<std::mutex> pool_lock(pool->mutex);
        if (!pool->free_buffers.empty() && pool->free_buffers.back().size() == frame_size) {
            alloc->bytes = std::move(pool->free_buffers.back());
            pool->free_buffers.pop_back();
        } else {
            alloc->bytes.resize(frame_size);
        }
    }

    std::memcpy(alloc->bytes.data(), template_nv12_.data(), frame_size);
    const uint32_t frame_id = static_cast<uint32_t>(frame_index);
    WriteBarcode(alloc->bytes, width, height, width, frame_id, pts_us);

    pool->acquired.fetch_add(1, std::memory_order_release);
    pool->active.fetch_add(1, std::memory_order_release);

    core::GpuFrame frame;
    frame.native_handle = alloc->bytes.data();
    frame.native_fd = -1;
    frame.pts_us = pts_us;
    frame.frame_id = frame_index;
    frame.width = width;
    frame.height = height;
    frame.stride = width;
    frame.data_size = frame_size;
    frame.format = core::PixelFormat::kNv12;
    frame.is_zero_copy = false;
    frame.deleter = &SyntheticVideoCapture::FrameDeleter;
    frame.deleter_context = alloc;

    const auto work_us = std::chrono::duration_cast<std::chrono::microseconds>(
                             core::Clock::now() - work_start)
                             .count();
    last_capture_work_us_.store(work_us > 0 ? static_cast<uint64_t>(work_us) : 1ULL,
                                std::memory_order_relaxed);
    out_frame = std::move(frame);
    return true;
}

void SyntheticVideoCapture::ReleaseFrame(const core::GpuFrame& frame) {
    // RAII-managed GpuFrame instances automatically release via FrameDeleter.
    (void)frame;
}

void SyntheticVideoCapture::Stop() noexcept {
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        stop_requested_ = true;
    }
    cv_.notify_all();
}

uint64_t SyntheticVideoCapture::acquired_count() const noexcept {
    return pool_->acquired.load(std::memory_order_acquire);
}

uint64_t SyntheticVideoCapture::released_count() const noexcept {
    return pool_->released.load(std::memory_order_acquire);
}

uint64_t SyntheticVideoCapture::active_count() const noexcept {
    return pool_->active.load(std::memory_order_acquire);
}

void SyntheticVideoCapture::WriteBarcode(std::span<uint8_t> nv12_buffer,
                                         uint32_t width,
                                         uint32_t height,
                                         uint32_t stride,
                                         uint32_t frame_id,
                                         uint64_t pts_us) {
    if (width < kBarcodeBoxWidth || height < kBarcodeBoxHeight || stride < width) {
        return;
    }
    const std::size_t y_size = static_cast<std::size_t>(stride) * height;
    const std::size_t uv_size = static_cast<std::size_t>(stride) * (height / 2u);
    if (nv12_buffer.size() < y_size + uv_size) {
        return;
    }

    std::span<uint8_t> y_plane = nv12_buffer.subspan(0, y_size);
    std::span<uint8_t> uv_plane = nv12_buffer.subspan(y_size, uv_size);

    // Clear top-left quiet zone to black / neutral chroma.
    for (uint32_t y = 0; y < kBarcodeBoxHeight; ++y) {
        std::memset(y_plane.data() + static_cast<std::size_t>(y) * stride,
                    kBarcodeBlackY, kBarcodeBoxWidth);
    }
    for (uint32_t y = 0; y < kBarcodeBoxHeight / 2u; ++y) {
        std::memset(uv_plane.data() + static_cast<std::size_t>(y) * stride,
                    kNeutralChroma, kBarcodeBoxWidth);
    }

    WriteRowBits(y_plane, stride, kBarcodeMarginY + 0u * kBarcodeRowSpacing, kBarcodeMagic);
    WriteRowBits(y_plane, stride, kBarcodeMarginY + 1u * kBarcodeRowSpacing, frame_id);
    WriteRowBits(y_plane, stride, kBarcodeMarginY + 2u * kBarcodeRowSpacing,
                 static_cast<uint32_t>(pts_us >> 32u));
    WriteRowBits(y_plane, stride, kBarcodeMarginY + 3u * kBarcodeRowSpacing,
                 static_cast<uint32_t>(pts_us & 0xFFFFFFFFULL));
}

SyntheticVideoCapture::DecodedBarcode SyntheticVideoCapture::DecodeBarcode(
    std::span<const uint8_t> nv12_y_plane, uint32_t width, uint32_t height, uint32_t stride) {
    DecodedBarcode out{};
    if (width < kBarcodeBoxWidth || height < kBarcodeBoxHeight || stride < width) {
        return out;
    }
    if (nv12_y_plane.size() < static_cast<std::size_t>(stride) * height) {
        return out;
    }

    out.magic = ReadRowBits(nv12_y_plane, stride, kBarcodeMarginY + 0u * kBarcodeRowSpacing);
    out.frame_id = ReadRowBits(nv12_y_plane, stride, kBarcodeMarginY + 1u * kBarcodeRowSpacing);
    const uint32_t pts_hi =
        ReadRowBits(nv12_y_plane, stride, kBarcodeMarginY + 2u * kBarcodeRowSpacing);
    const uint32_t pts_lo =
        ReadRowBits(nv12_y_plane, stride, kBarcodeMarginY + 3u * kBarcodeRowSpacing);
    out.pts_us = (static_cast<uint64_t>(pts_hi) << 32u) | static_cast<uint64_t>(pts_lo);
    out.valid = (out.magic == kBarcodeMagic);
    return out;
}

void SyntheticVideoCapture::FrameDeleter(void* native_handle,
                                         int64_t native_fd,
                                         void* context) noexcept {
    (void)native_handle;
    (void)native_fd;
    auto* alloc = static_cast<FrameAllocation*>(context);
    if (alloc == nullptr) {
        return;
    }
    if (alloc->pool != nullptr) {
        {
            std::lock_guard<std::mutex> pool_lock(alloc->pool->mutex);
            if (alloc->bytes.size() == alloc->pool->buffer_size &&
                alloc->pool->free_buffers.size() < kMaxPooledBuffers) {
                alloc->pool->free_buffers.push_back(std::move(alloc->bytes));
            }
        }
        alloc->pool->active.fetch_sub(1, std::memory_order_release);
        alloc->pool->released.fetch_add(1, std::memory_order_release);
    }
    delete alloc;
}

void SyntheticVideoCapture::BuildColorBarsTemplate() {
    const uint32_t w = target_.width;
    const uint32_t h = target_.height;
    const std::size_t y_size = static_cast<std::size_t>(w) * h;
    const std::size_t uv_size = y_size / 2;

    template_nv12_.assign(y_size + uv_size, 0);
    uint8_t* y_plane = template_nv12_.data();
    uint8_t* uv_plane = template_nv12_.data() + y_size;

    // Precompute one luma row and one interleaved UV row for SMPTE color bars.
    std::vector<uint8_t> y_row(w);
    std::vector<uint8_t> uv_row(w);
    for (uint32_t x = 0; x < w; ++x) {
        const std::size_t bar = std::min<std::size_t>(
            (static_cast<std::size_t>(x) * kSmpteBars.size()) / w, kSmpteBars.size() - 1);
        y_row[x] = kSmpteBars[bar].y;
        if ((x % 2) == 0) {
            uv_row[x] = kSmpteBars[bar].u;
            uv_row[x + 1] = kSmpteBars[bar].v;
        }
    }

    for (uint32_t y = 0; y < h; ++y) {
        std::memcpy(y_plane + static_cast<std::size_t>(y) * w, y_row.data(), w);
    }
    for (uint32_t y = 0; y < h / 2; ++y) {
        std::memcpy(uv_plane + static_cast<std::size_t>(y) * w, uv_row.data(), w);
    }
}

} // namespace llgss::fakes
