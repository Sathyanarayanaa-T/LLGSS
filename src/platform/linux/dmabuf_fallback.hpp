#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

namespace llgss::platform::linux_cap {

enum class CaptureMemoryMode : uint8_t {
    kDmaBuf = 0,
    kShm = 1,
};

enum class FallbackReason : uint8_t {
    kNone = 0,
    kForceShm,
    kNoDmaBufOffered,
    kModifierRejected,
    kDrmPrimeImportFailed,
    kEncoderRejectedDmaBuf,
};

[[nodiscard]] std::string_view CaptureMemoryModeName(CaptureMemoryMode mode) noexcept;
[[nodiscard]] std::string_view FallbackReasonName(FallbackReason reason) noexcept;

struct DmaBufFallbackSnapshot {
    CaptureMemoryMode mode = CaptureMemoryMode::kDmaBuf;
    FallbackReason reason = FallbackReason::kNone;
    uint64_t zero_copy_frames = 0;
    uint64_t shm_fallback_frames = 0;
    uint64_t transitions = 0;
    bool needs_renegotiate = false;
    std::vector<uint64_t> rejected_modifiers;
};

/// Thread-safe state machine managing zero-copy DMA-BUF -> SHM fallback transitions.
class DmaBufFallbackStateMachine {
public:
    explicit DmaBufFallbackStateMachine(bool force_shm = false);

    /// Resets counters and restores initial mode (`kShm` when `force_shm == true`).
    void Reset(bool force_shm = false);

    void RecordZeroCopyFrame();
    void RecordShmFrame();

    /// Marks `modifier` as rejected. If `has_remaining_modifiers` is false, transitions to `kShm`.
    /// Returns true if a mode transition to `kShm` occurred.
    bool RejectModifier(uint64_t modifier, bool has_remaining_modifiers);

    /// Transitions cleanly from `kDmaBuf` -> `kShm` on unrecoverable import/encoder failure.
    /// Returns true if this call triggered the transition.
    bool TransitionToShm(FallbackReason reason,
                         std::optional<uint64_t> failed_modifier = std::nullopt);

    /// Returns and clears the pending stream renegotiation flag.
    [[nodiscard]] bool ConsumeRenegotiateFlag();

    [[nodiscard]] CaptureMemoryMode mode() const;
    [[nodiscard]] std::vector<uint64_t> rejected_modifiers() const;
    [[nodiscard]] DmaBufFallbackSnapshot Snapshot() const;

private:
    void RecordRejectedModifierLocked(uint64_t modifier);

    mutable std::mutex mutex_;
    CaptureMemoryMode mode_ = CaptureMemoryMode::kDmaBuf;
    FallbackReason reason_ = FallbackReason::kNone;
    uint64_t zero_copy_frames_ = 0;
    uint64_t shm_fallback_frames_ = 0;
    uint64_t transitions_ = 0;
    bool needs_renegotiate_ = false;
    std::vector<uint64_t> rejected_modifiers_;
};

} // namespace llgss::platform::linux_cap
