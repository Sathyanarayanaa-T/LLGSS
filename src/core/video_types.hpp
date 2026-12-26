#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace llgss::core {

struct DisplayTarget {
    std::string id; // Physical output name or future virtual monitor ID
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
};

enum class PixelFormat : uint8_t {
    kUnknown = 0,
    kNv12,   // CPU-accessible NV12 (YUV 4:2:0 semi-planar)
    kDmaBuf, // Linux DMA-BUF handle (stored in GpuFrame::native_fd)
    kD3D11,  // Windows ID3D11Texture2D* handle (stored in GpuFrame::native_handle)
    kBgra8   // Optional CPU BGRA buffer
};

/// Move-only RAII frame wrapper supporting DMA-BUF FD, D3D11 texture, or CPU buffers.
///
/// The owning capture adapter supplies a noexcept deleter that runs automatically
/// when the frame is destroyed, reset, or dropped/overwritten inside an SPSC ring buffer.
struct GpuFrame {
    using Deleter = void (*)(void* native_handle, int64_t native_fd, void* context) noexcept;

    void* native_handle = nullptr; // ID3D11Texture2D* (Windows) or CPU buffer pointer
    int64_t native_fd = -1;        // DMA-BUF fd (Linux) or -1 if unused
    uint64_t pts_us = 0;           // Monotonic capture timestamp in microseconds
    uint64_t frame_id = 0;         // Monotonic capture sequence number
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;           // Row stride in bytes (Y plane for NV12 / CPU frames)
    std::size_t data_size = 0;     // Byte size for CPU-accessible buffers (0 for GPU handles)
    PixelFormat format = PixelFormat::kUnknown;
    bool is_zero_copy = false;

    Deleter deleter = nullptr;
    void* deleter_context = nullptr;

    GpuFrame() noexcept = default;

    GpuFrame(const GpuFrame&) = delete;
    GpuFrame& operator=(const GpuFrame&) = delete;

    GpuFrame(GpuFrame&& other) noexcept
        : native_handle(std::exchange(other.native_handle, nullptr)),
          native_fd(std::exchange(other.native_fd, -1)),
          pts_us(std::exchange(other.pts_us, 0)),
          frame_id(std::exchange(other.frame_id, 0)),
          width(std::exchange(other.width, 0)),
          height(std::exchange(other.height, 0)),
          stride(std::exchange(other.stride, 0)),
          data_size(std::exchange(other.data_size, 0)),
          format(std::exchange(other.format, PixelFormat::kUnknown)),
          is_zero_copy(std::exchange(other.is_zero_copy, false)),
          deleter(std::exchange(other.deleter, nullptr)),
          deleter_context(std::exchange(other.deleter_context, nullptr)) {}

    GpuFrame& operator=(GpuFrame&& other) noexcept {
        if (this != &other) {
            Reset();
            native_handle = std::exchange(other.native_handle, nullptr);
            native_fd = std::exchange(other.native_fd, -1);
            pts_us = std::exchange(other.pts_us, 0);
            frame_id = std::exchange(other.frame_id, 0);
            width = std::exchange(other.width, 0);
            height = std::exchange(other.height, 0);
            stride = std::exchange(other.stride, 0);
            data_size = std::exchange(other.data_size, 0);
            format = std::exchange(other.format, PixelFormat::kUnknown);
            is_zero_copy = std::exchange(other.is_zero_copy, false);
            deleter = std::exchange(other.deleter, nullptr);
            deleter_context = std::exchange(other.deleter_context, nullptr);
        }
        return *this;
    }

    ~GpuFrame() noexcept { Reset(); }

    [[nodiscard]] explicit operator bool() const noexcept {
        return native_handle != nullptr || native_fd >= 0;
    }

    void Reset() noexcept {
        Deleter fn = std::exchange(deleter, nullptr);
        void* handle = std::exchange(native_handle, nullptr);
        const int64_t fd = std::exchange(native_fd, -1);
        void* ctx = std::exchange(deleter_context, nullptr);
        pts_us = 0;
        frame_id = 0;
        width = 0;
        height = 0;
        stride = 0;
        data_size = 0;
        format = PixelFormat::kUnknown;
        is_zero_copy = false;
        if (fn != nullptr) {
            fn(handle, fd, ctx);
        }
    }
};

class IVideoCapture {
public:
    virtual ~IVideoCapture() = default;
    virtual bool Initialize(const DisplayTarget& target) = 0;
    /// Populates out_frame (typically with an RAII deleter attached) or returns false on timeout/stop.
    virtual bool AcquireFrame(GpuFrame& out_frame, uint32_t timeout_ms) = 0;
    /// Explicit release hook for adapters or callers not relying solely on GpuFrame's deleter.
    virtual void ReleaseFrame(const GpuFrame& frame) = 0;
    /// Optional cooperative unblock hook invoked before joining the capture thread.
    virtual void Stop() noexcept {}
    /// Optional per-frame capture work duration in microseconds (excluding pacing/wait sleep).
    /// Returns 0 when not separately tracked by the capture adapter.
    [[nodiscard]] virtual uint64_t LastCaptureWorkUs() const noexcept { return 0; }
};

struct EncodedPacket {
    std::vector<uint8_t> annexb_data; // H.264 Annex-B NAL units
    uint64_t pts_us = 0;
    uint64_t frame_id = 0;
    bool is_keyframe = false;
};

class IVideoEncoder {
public:
    virtual ~IVideoEncoder() = default;
    virtual bool Initialize(uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps) = 0;
    virtual bool Encode(const GpuFrame& frame, EncodedPacket& out_pkt) = 0;
    virtual void RequestKeyframe() = 0; // Triggered on WebRTC PLI/FIR
    /// Optional runtime CBR bitrate update in kbps. Returns false if unsupported or failed.
    virtual bool SetBitrate(uint32_t /*bitrate_kbps*/) { return false; }
    /// Returns true if the most recent `Encode()` failure was a recoverable format/DMA-BUF
    /// rejection (not a fatal GPU reset or codec error that requires encoder re-init).
    [[nodiscard]] virtual bool IsRecoverableError() const noexcept { return false; }
};

} // namespace llgss::core
