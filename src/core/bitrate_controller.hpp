#pragma once

#include <cstdint>
#include <optional>

namespace llgss::core {

/// Configuration for the deterministic adaptive bitrate state machine.
/// Default thresholds align with HLD.tex (step down when RTT > 25 ms or loss >= 2%;
/// recover conservatively only after a sustained clean window with hysteresis).
struct BitrateControllerConfig {
    uint32_t initial_bitrate_kbps = 18000;
    uint32_t min_bitrate_kbps = 4000;
    uint32_t max_bitrate_kbps = 20000;

    double rtt_step_down_ms = 25.0;
    double rtt_severe_ms = 60.0;
    double rtt_recovery_max_ms = 18.0; // Hysteresis deadband below rtt_step_down_ms

    double loss_step_down_pct = 2.0;
    double loss_severe_pct = 5.0;
    double loss_recovery_max_pct = 0.5; // Hysteresis deadband below loss_step_down_pct

    double step_down_factor = 0.80;        // -20% on moderate congestion
    double severe_step_down_factor = 0.65; // -35% on severe congestion
    double step_up_factor = 1.08;          // +8% on sustained clean recovery
    uint32_t min_step_kbps = 500;          // Ignore tiny adjustments unless hitting min/max

    uint64_t step_down_cooldown_us = 1'000'000ULL;    // 1 s
    uint64_t recovery_clean_window_us = 5'000'000ULL; // 5 s sustained clean window
    uint64_t step_up_cooldown_us = 3'000'000ULL;      // 3 s between step-ups
};

/// Pure, deterministic adaptive bitrate controller with congestion hysteresis.
/// Thread-safety: not internally synchronized; serialize calls with a mutex if shared.
class BitrateController {
public:
    explicit BitrateController(BitrateControllerConfig config = {}) noexcept;

    /// Evaluates latest network metrics at monotonic timestamp `now_us`.
    /// Returns a new bitrate in kbps only when a meaningful step change should be applied.
    [[nodiscard]] std::optional<uint32_t> Update(double rtt_ms,
                                                 double packet_loss_pct,
                                                 uint64_t now_us) noexcept;

    /// Resets bitrate to the clamped initial target and clears congestion/recovery timers.
    void Reset() noexcept;

    [[nodiscard]] const BitrateControllerConfig& config() const noexcept { return config_; }
    [[nodiscard]] uint32_t current_bitrate_kbps() const noexcept { return current_bitrate_kbps_; }
    [[nodiscard]] uint32_t target_bitrate_kbps() const noexcept { return initial_bitrate_kbps_; }
    [[nodiscard]] uint32_t min_bitrate_kbps() const noexcept { return config_.min_bitrate_kbps; }
    [[nodiscard]] uint32_t max_bitrate_kbps() const noexcept { return config_.max_bitrate_kbps; }
    [[nodiscard]] bool in_congestion() const noexcept { return in_congestion_; }
    [[nodiscard]] uint64_t step_down_count() const noexcept { return step_down_count_; }
    [[nodiscard]] uint64_t step_up_count() const noexcept { return step_up_count_; }

private:
    BitrateControllerConfig config_{};
    uint32_t initial_bitrate_kbps_ = 18000;
    uint32_t current_bitrate_kbps_ = 18000;
    bool has_last_change_ = false;
    uint64_t last_change_us_ = 0;
    bool has_clean_since_ = false;
    uint64_t clean_since_us_ = 0;
    bool in_congestion_ = false;
    uint64_t step_down_count_ = 0;
    uint64_t step_up_count_ = 0;
};

} // namespace llgss::core
