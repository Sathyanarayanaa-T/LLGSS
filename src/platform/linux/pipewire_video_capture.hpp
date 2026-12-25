#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "codec/ffmpeg_video_encoder.hpp"
#include "core/video_types.hpp"
#include "platform/linux/dmabuf_fallback.hpp"
#include "platform/linux/raii_fd.hpp"
#include "platform/linux/spa_format_parser.hpp"

namespace llgss::platform::linux_cap {

struct PipeWireVideoCaptureOptions {
    uint32_t node_id = 0;                 // PipeWire target stream node_id (0 = PW_ID_ANY)
    bool force_shm = false;               // Skip DMA-BUF negotiation and force MemFd/SHM
    bool allow_implicit_invalid = true;   // Allow DRM_FORMAT_MOD_INVALID fallback modifier
    std::vector<uint64_t> extra_modifiers;// Optional extra explicit DRM modifiers to advertise
};

struct PipeWireVideoStats {
    CaptureMemoryMode active_mode = CaptureMemoryMode::kDmaBuf;
    FallbackReason fallback_reason = FallbackReason::kNone;
    SpaVideoFormatKind negotiated_format = SpaVideoFormatKind::kUnknown;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t negotiated_modifier = kDrmFormatModInvalid;
    uint64_t zero_copy_frames = 0;
    uint64_t shm_fallback_frames = 0;
    uint64_t dropped_frames = 0;
    uint64_t renegotiations = 0;
};

/// PipeWire screen capture adapter implementing `llgss::core::IVideoCapture`.
///
/// Negotiates DMA-BUF with modifier discovery (`SPA_POD_PROP_FLAG_DONT_FIXATE`) first,
/// wrapping frames into zero-copy `PixelFormat::kDmaBuf` `GpuFrame` handles with `noexcept`
/// RAII deleters. Automatically falls back to MemFd/SHM (`PixelFormat::kNv12`, converting
/// RGB32 on CPU when needed) when `--force-shm` is set or a modifier/encoder import fails.
class PipeWireVideoCapture final : public core::IVideoCapture {
public:
    explicit PipeWireVideoCapture(PipeWireVideoCaptureOptions options = {});
    ~PipeWireVideoCapture() override;

    PipeWireVideoCapture(const PipeWireVideoCapture&) = delete;
    PipeWireVideoCapture& operator=(const PipeWireVideoCapture&) = delete;

    /// Supplies a PipeWire remote FD returned by `XdgPortalSession::OpenPipeWireRemote()`.
    /// Must be called before `Initialize()`. Takes ownership via move.
    void SetRemoteFd(UniqueFd remote_fd) noexcept;

    /// Updates the target PipeWire stream `node_id` before `Initialize()`.
    void SetTargetNodeId(uint32_t node_id) noexcept;

    /// Updates `--force-shm` mode before `Initialize()`.
    void SetForceShm(bool force_shm) noexcept;

    bool Initialize(const core::DisplayTarget& target) override;
    bool AcquireFrame(core::GpuFrame& out_frame, uint32_t timeout_ms) override;
    void ReleaseFrame(const core::GpuFrame& frame) override;
    void Stop() noexcept override;

    /// Called when `FFmpegVideoEncoder` rejects a DMA-BUF frame/modifier so capture
    /// transitions cleanly to another modifier or SHM/NV12 without crashing.
    /// Returns true if a renegotiation or fallback transition was triggered.
    bool NotifyDmaBufEncoderFailure(uint64_t modifier, std::string_view reason);

    [[nodiscard]] bool is_initialized() const noexcept {
        return initialized_.load(std::memory_order_acquire);
    }
    [[nodiscard]] PipeWireVideoStats Stats() const;
    [[nodiscard]] DmaBufFallbackSnapshot FallbackSnapshot() const;
    [[nodiscard]] std::string last_error() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    PipeWireVideoCaptureOptions options_;
    UniqueFd pending_remote_fd_;
    DmaBufFallbackStateMachine fallback_;

    mutable std::mutex frame_mutex_;
    std::condition_variable frame_cv_;
    std::deque<core::GpuFrame> frame_queue_;
    bool stopping_ = false;

    mutable std::mutex error_mutex_;
    std::string last_error_;

    std::atomic<bool> initialized_{false};
    std::atomic<uint64_t> frame_id_counter_{0};
    std::atomic<uint64_t> dropped_frames_{0};
    std::atomic<uint64_t> renegotiations_{0};
};

} // namespace llgss::platform::linux_cap
