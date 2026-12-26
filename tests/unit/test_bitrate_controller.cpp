#include <gtest/gtest.h>

#include <limits>

#include "core/bitrate_controller.hpp"

namespace llgss::core {
namespace {

TEST(BitrateControllerTest, StepsDownOnElevatedRttAndRespectsCooldown) {
    BitrateControllerConfig cfg;
    cfg.initial_bitrate_kbps = 18000;
    cfg.min_bitrate_kbps = 4000;
    cfg.max_bitrate_kbps = 20000;
    BitrateController ctrl(cfg);

    // RTT > 25 ms triggers moderate step-down (-20%: 18000 -> 14400).
    const auto first = ctrl.Update(/*rtt_ms=*/30.0, /*loss_pct=*/0.0, /*now_us=*/1'000'000ULL);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(*first, 14400U);
    EXPECT_TRUE(ctrl.in_congestion());

    // Within 1 s cooldown -> no step-down.
    EXPECT_FALSE(ctrl.Update(35.0, 0.0, 1'500'000ULL).has_value());
    EXPECT_EQ(ctrl.current_bitrate_kbps(), 14400U);

    // After 1 s cooldown -> steps down again (14400 * 0.8 = 11520).
    const auto second = ctrl.Update(35.0, 0.0, 2'100'000ULL);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(*second, 11520U);
    EXPECT_EQ(ctrl.step_down_count(), 2U);
}

TEST(BitrateControllerTest, SeverePacketLossStepsDownAggressivelyAndClampsAtFloor) {
    BitrateControllerConfig cfg;
    cfg.initial_bitrate_kbps = 18000;
    cfg.min_bitrate_kbps = 4000;
    cfg.max_bitrate_kbps = 18000;
    BitrateController ctrl(cfg);

    // 5% loss triggers severe step-down (-35%: 18000 -> 11700).
    const auto d1 = ctrl.Update(10.0, 5.0, 1'000'000ULL);
    ASSERT_TRUE(d1.has_value());
    EXPECT_EQ(*d1, 11700U);

    // Keep feeding severe loss; must clamp cleanly at floor 4000.
    uint64_t t = 2'500'000ULL;
    for (int i = 0; i < 10; ++i, t += 1'500'000ULL) {
        (void)ctrl.Update(10.0, 8.0, t);
    }
    EXPECT_EQ(ctrl.current_bitrate_kbps(), 4000U);
    EXPECT_FALSE(ctrl.Update(80.0, 10.0, t).has_value());
}

TEST(BitrateControllerTest, HysteresisDeadbandPreventsOscillation) {
    BitrateControllerConfig cfg;
    cfg.initial_bitrate_kbps = 18000;
    cfg.min_bitrate_kbps = 4000;
    cfg.max_bitrate_kbps = 18000;
    BitrateController ctrl(cfg);

    // Trigger one step-down.
    ASSERT_TRUE(ctrl.Update(10.0, 3.0, 1'000'000ULL).has_value());
    const uint32_t reduced = ctrl.current_bitrate_kbps();

    // Metrics inside deadband (RTT 22 ms between 18 and 25 ms; loss 1.0% between 0.5 and 2.0%).
    EXPECT_FALSE(ctrl.Update(22.0, 1.0, 3'000'000ULL).has_value());
    EXPECT_FALSE(ctrl.Update(22.0, 1.0, 15'000'000ULL).has_value());
    EXPECT_EQ(ctrl.current_bitrate_kbps(), reduced);
}

TEST(BitrateControllerTest, ConservativeRecoveryOnlyAfterSustainedCleanWindow) {
    BitrateControllerConfig cfg;
    cfg.initial_bitrate_kbps = 18000;
    cfg.min_bitrate_kbps = 4000;
    cfg.max_bitrate_kbps = 18000;
    BitrateController ctrl(cfg);

    ASSERT_TRUE(ctrl.Update(10.0, 5.0, 1'000'000ULL).has_value());
    const uint32_t reduced = ctrl.current_bitrate_kbps();
    EXPECT_EQ(reduced, 11700U);

    // Start clean window at t = 0? Use t = 2s; must wait full 5s clean window.
    EXPECT_FALSE(ctrl.Update(5.0, 0.0, 2'000'000ULL).has_value());
    EXPECT_FALSE(ctrl.Update(5.0, 0.0, 6'999'999ULL).has_value());

    // Brief spike resets clean window.
    EXPECT_FALSE(ctrl.Update(20.0, 0.0, 7'000'000ULL).has_value());
    EXPECT_FALSE(ctrl.Update(5.0, 0.0, 7'500'000ULL).has_value());
    EXPECT_FALSE(ctrl.Update(5.0, 0.0, 12'000'000ULL).has_value());

    // Full 5 s clean window elapsed since 7.5 s -> conservative step-up.
    const auto up1 = ctrl.Update(5.0, 0.0, 12'500'000ULL);
    ASSERT_TRUE(up1.has_value());
    EXPECT_GT(*up1, reduced);
    EXPECT_LE(*up1, 18000U);

    // Respects 3 s step-up cooldown.
    EXPECT_FALSE(ctrl.Update(5.0, 0.0, 14'000'000ULL).has_value());
    const auto up2 = ctrl.Update(5.0, 0.0, 15'600'000ULL);
    ASSERT_TRUE(up2.has_value());
    EXPECT_GT(*up2, *up1);
}

TEST(BitrateControllerTest, HandlesZeroTimestampAndResetAndNonFiniteInputs) {
    BitrateControllerConfig cfg;
    cfg.initial_bitrate_kbps = 12000;
    cfg.min_bitrate_kbps = 4000;
    cfg.max_bitrate_kbps = 16000;
    BitrateController ctrl(cfg);

    // Clean window starting at exact now_us == 0.
    EXPECT_FALSE(ctrl.Update(4.0, 0.0, 0ULL).has_value());
    const auto up = ctrl.Update(4.0, 0.0, 5'000'000ULL);
    ASSERT_TRUE(up.has_value());
    EXPECT_GT(*up, 12000U);

    // NaN/Inf sanitized safely.
    EXPECT_FALSE(ctrl.Update(std::numeric_limits<double>::quiet_NaN(),
                             std::numeric_limits<double>::infinity(),
                             6'000'000ULL)
                     .has_value());

    ctrl.Reset();
    EXPECT_EQ(ctrl.current_bitrate_kbps(), 12000U);
    EXPECT_EQ(ctrl.step_down_count(), 0U);
    EXPECT_EQ(ctrl.step_up_count(), 0U);
    EXPECT_FALSE(ctrl.in_congestion());
}

} // namespace
} // namespace llgss::core
