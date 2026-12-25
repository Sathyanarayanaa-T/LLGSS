#include "platform/linux/dmabuf_fallback.hpp"

#include <algorithm>

namespace llgss::platform::linux_cap {

std::string_view CaptureMemoryModeName(CaptureMemoryMode mode) noexcept {
    switch (mode) {
        case CaptureMemoryMode::kDmaBuf: return "DMA-BUF zero-copy";
        case CaptureMemoryMode::kShm: return "SHM fallback";
    }
    return "unknown";
}

std::string_view FallbackReasonName(FallbackReason reason) noexcept {
    switch (reason) {
        case FallbackReason::kNone: return "none";
        case FallbackReason::kForceShm: return "force-shm";
        case FallbackReason::kNoDmaBufOffered: return "no-dmabuf-offered";
        case FallbackReason::kModifierRejected: return "modifier-rejected";
        case FallbackReason::kDrmPrimeImportFailed: return "drm-prime-import-failed";
        case FallbackReason::kEncoderRejectedDmaBuf: return "encoder-rejected-dmabuf";
    }
    return "unknown";
}

DmaBufFallbackStateMachine::DmaBufFallbackStateMachine(bool force_shm) {
    Reset(force_shm);
}

void DmaBufFallbackStateMachine::Reset(bool force_shm) {
    std::lock_guard<std::mutex> lock(mutex_);
    mode_ = force_shm ? CaptureMemoryMode::kShm : CaptureMemoryMode::kDmaBuf;
    reason_ = force_shm ? FallbackReason::kForceShm : FallbackReason::kNone;
    zero_copy_frames_ = 0;
    shm_fallback_frames_ = 0;
    transitions_ = 0;
    needs_renegotiate_ = false;
    rejected_modifiers_.clear();
}

void DmaBufFallbackStateMachine::RecordZeroCopyFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++zero_copy_frames_;
}

void DmaBufFallbackStateMachine::RecordShmFrame() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++shm_fallback_frames_;
}

void DmaBufFallbackStateMachine::RecordRejectedModifierLocked(uint64_t modifier) {
    if (std::find(rejected_modifiers_.begin(), rejected_modifiers_.end(), modifier) ==
        rejected_modifiers_.end()) {
        rejected_modifiers_.push_back(modifier);
    }
}

bool DmaBufFallbackStateMachine::RejectModifier(uint64_t modifier,
                                                bool has_remaining_modifiers) {
    std::lock_guard<std::mutex> lock(mutex_);
    RecordRejectedModifierLocked(modifier);
    needs_renegotiate_ = true;
    if (mode_ == CaptureMemoryMode::kDmaBuf && !has_remaining_modifiers) {
        mode_ = CaptureMemoryMode::kShm;
        reason_ = FallbackReason::kModifierRejected;
        ++transitions_;
        return true;
    }
    return false;
}

bool DmaBufFallbackStateMachine::TransitionToShm(FallbackReason reason,
                                                 std::optional<uint64_t> failed_modifier) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (failed_modifier.has_value()) {
        RecordRejectedModifierLocked(*failed_modifier);
    }
    if (mode_ == CaptureMemoryMode::kShm) {
        return false;
    }
    mode_ = CaptureMemoryMode::kShm;
    reason_ = reason;
    ++transitions_;
    needs_renegotiate_ = true;
    return true;
}

bool DmaBufFallbackStateMachine::ConsumeRenegotiateFlag() {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool pending = needs_renegotiate_;
    needs_renegotiate_ = false;
    return pending;
}

CaptureMemoryMode DmaBufFallbackStateMachine::mode() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return mode_;
}

std::vector<uint64_t> DmaBufFallbackStateMachine::rejected_modifiers() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return rejected_modifiers_;
}

DmaBufFallbackSnapshot DmaBufFallbackStateMachine::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    DmaBufFallbackSnapshot snap;
    snap.mode = mode_;
    snap.reason = reason_;
    snap.zero_copy_frames = zero_copy_frames_;
    snap.shm_fallback_frames = shm_fallback_frames_;
    snap.transitions = transitions_;
    snap.needs_renegotiate = needs_renegotiate_;
    snap.rejected_modifiers = rejected_modifiers_;
    return snap;
}

} // namespace llgss::platform::linux_cap
