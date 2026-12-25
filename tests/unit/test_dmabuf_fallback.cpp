#include <gtest/gtest.h>

#include "platform/linux/dmabuf_fallback.hpp"

namespace {

using namespace llgss::platform::linux_cap;

TEST(DmaBufFallbackTest, NormalZeroCopyAndForceShmModes) {
    DmaBufFallbackStateMachine sm(/*force_shm=*/false);
    sm.RecordZeroCopyFrame();
    sm.RecordZeroCopyFrame();

    const auto snap = sm.Snapshot();
    EXPECT_EQ(snap.mode, CaptureMemoryMode::kDmaBuf);
    EXPECT_EQ(snap.reason, FallbackReason::kNone);
    EXPECT_EQ(snap.zero_copy_frames, 2U);
    EXPECT_EQ(snap.shm_fallback_frames, 0U);
    EXPECT_EQ(snap.transitions, 0U);

    DmaBufFallbackStateMachine forced(/*force_shm=*/true);
    forced.RecordShmFrame();
    const auto fsnap = forced.Snapshot();
    EXPECT_EQ(fsnap.mode, CaptureMemoryMode::kShm);
    EXPECT_EQ(fsnap.reason, FallbackReason::kForceShm);
    EXPECT_EQ(fsnap.shm_fallback_frames, 1U);
}

TEST(DmaBufFallbackTest, ModifierRejectionTransitionsOnlyWhenExhausted) {
    DmaBufFallbackStateMachine sm(/*force_shm=*/false);

    EXPECT_FALSE(sm.RejectModifier(0x1001ULL, /*has_remaining_modifiers=*/true));
    EXPECT_EQ(sm.mode(), CaptureMemoryMode::kDmaBuf);
    EXPECT_TRUE(sm.ConsumeRenegotiateFlag());
    EXPECT_FALSE(sm.ConsumeRenegotiateFlag());

    EXPECT_TRUE(sm.RejectModifier(0x1002ULL, /*has_remaining_modifiers=*/false));
    const auto snap = sm.Snapshot();
    EXPECT_EQ(snap.mode, CaptureMemoryMode::kShm);
    EXPECT_EQ(snap.reason, FallbackReason::kModifierRejected);
    EXPECT_EQ(snap.transitions, 1U);
    ASSERT_EQ(snap.rejected_modifiers.size(), 2U);
    EXPECT_EQ(snap.rejected_modifiers[0], 0x1001ULL);
    EXPECT_EQ(snap.rejected_modifiers[1], 0x1002ULL);
}

TEST(DmaBufFallbackTest, ImportFailureTransitionIsIdempotentAndResettable) {
    DmaBufFallbackStateMachine sm(/*force_shm=*/false);
    EXPECT_TRUE(sm.TransitionToShm(FallbackReason::kEncoderRejectedDmaBuf, 0x0ULL));
    EXPECT_FALSE(sm.TransitionToShm(FallbackReason::kDrmPrimeImportFailed, 0x1ULL));

    sm.RecordShmFrame();
    const auto snap = sm.Snapshot();
    EXPECT_EQ(snap.mode, CaptureMemoryMode::kShm);
    EXPECT_EQ(snap.reason, FallbackReason::kEncoderRejectedDmaBuf);
    EXPECT_EQ(snap.transitions, 1U);
    EXPECT_EQ(snap.shm_fallback_frames, 1U);
    EXPECT_EQ(snap.rejected_modifiers.size(), 2U);

    sm.Reset(/*force_shm=*/false);
    const auto reset_snap = sm.Snapshot();
    EXPECT_EQ(reset_snap.mode, CaptureMemoryMode::kDmaBuf);
    EXPECT_EQ(reset_snap.reason, FallbackReason::kNone);
    EXPECT_EQ(reset_snap.transitions, 0U);
    EXPECT_EQ(reset_snap.shm_fallback_frames, 0U);
    EXPECT_TRUE(reset_snap.rejected_modifiers.empty());
}

} // namespace
