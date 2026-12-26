#include "core/bitrate_controller.hpp"

#include <algorithm>
#include <cmath>

namespace llgss::core {

BitrateController::BitrateController(BitrateControllerConfig config) noexcept
    : config_(config) {
    if (config_.min_bitrate_kbps == 0) {
        config_.min_bitrate_kbps = 1;
    }
    if (config_.max_bitrate_kbps < config_.min_bitrate_kbps) {
        config_.max_bitrate_kbps = config_.min_bitrate_kbps;
    }
    initial_bitrate_kbps_ = std::clamp(
        config_.initial_bitrate_kbps, config_.min_bitrate_kbps, config_.max_bitrate_kbps);
    config_.initial_bitrate_kbps = initial_bitrate_kbps_;
    config_.step_down_factor = std::clamp(config_.step_down_factor, 0.1, 0.99);
    config_.severe_step_down_factor =
        std::clamp(config_.severe_step_down_factor, 0.1, config_.step_down_factor);
    config_.step_up_factor = std::max(1.01, config_.step_up_factor);
    current_bitrate_kbps_ = initial_bitrate_kbps_;
}

void BitrateController::Reset() noexcept {
    current_bitrate_kbps_ = initial_bitrate_kbps_;
    has_last_change_ = false;
    last_change_us_ = 0;
    has_clean_since_ = false;
    clean_since_us_ = 0;
    in_congestion_ = false;
    step_down_count_ = 0;
    step_up_count_ = 0;
}

std::optional<uint32_t> BitrateController::Update(double rtt_ms,
                                                  double packet_loss_pct,
                                                  uint64_t now_us) noexcept {
    const double clean_rtt = std::isfinite(rtt_ms) ? std::max(0.0, rtt_ms) : 0.0;
    const double clean_loss =
        std::isfinite(packet_loss_pct) ? std::clamp(packet_loss_pct, 0.0, 100.0) : 0.0;

    const bool severe =
        (clean_loss >= config_.loss_severe_pct) || (clean_rtt > config_.rtt_severe_ms);
    const bool moderate =
        (clean_loss >= config_.loss_step_down_pct) || (clean_rtt > config_.rtt_step_down_ms);

    if (severe || moderate) {
        in_congestion_ = true;
        has_clean_since_ = false;
        clean_since_us_ = 0;

        if (current_bitrate_kbps_ <= config_.min_bitrate_kbps) {
            return std::nullopt;
        }
        if (has_last_change_ &&
            (now_us < last_change_us_ ||
             (now_us - last_change_us_) < config_.step_down_cooldown_us)) {
            return std::nullopt;
        }

        const double factor = severe ? config_.severe_step_down_factor : config_.step_down_factor;
        uint32_t next = static_cast<uint32_t>(
            std::floor(static_cast<double>(current_bitrate_kbps_) * factor));
        if (next >= current_bitrate_kbps_) {
            next = current_bitrate_kbps_ > config_.min_step_kbps
                       ? current_bitrate_kbps_ - config_.min_step_kbps
                       : config_.min_bitrate_kbps;
        }
        next = std::clamp(next, config_.min_bitrate_kbps, config_.max_bitrate_kbps);

        const uint32_t delta = current_bitrate_kbps_ - next;
        if (delta == 0 || (delta < config_.min_step_kbps && next != config_.min_bitrate_kbps)) {
            return std::nullopt;
        }

        current_bitrate_kbps_ = next;
        has_last_change_ = true;
        last_change_us_ = now_us;
        ++step_down_count_;
        return next;
    }

    const bool clean = (clean_loss <= config_.loss_recovery_max_pct) &&
                       (clean_rtt <= config_.rtt_recovery_max_ms);
    if (!clean) {
        // Hysteresis deadband: hold bitrate steady and reset the clean recovery timer.
        has_clean_since_ = false;
        clean_since_us_ = 0;
        return std::nullopt;
    }

    in_congestion_ = false;
    if (current_bitrate_kbps_ >= config_.max_bitrate_kbps) {
        has_clean_since_ = true;
        clean_since_us_ = now_us;
        return std::nullopt;
    }

    if (!has_clean_since_) {
        has_clean_since_ = true;
        clean_since_us_ = now_us;
        return std::nullopt;
    }

    if (now_us < clean_since_us_ ||
        (now_us - clean_since_us_) < config_.recovery_clean_window_us) {
        return std::nullopt;
    }

    if (has_last_change_ &&
        (now_us < last_change_us_ || (now_us - last_change_us_) < config_.step_up_cooldown_us)) {
        return std::nullopt;
    }

    const double scaled =
        std::ceil(static_cast<double>(current_bitrate_kbps_) * config_.step_up_factor);
    uint32_t next = static_cast<uint32_t>(std::max<double>(
        scaled, static_cast<double>(current_bitrate_kbps_) + static_cast<double>(config_.min_step_kbps)));
    next = std::clamp(next, config_.min_bitrate_kbps, config_.max_bitrate_kbps);

    if (next <= current_bitrate_kbps_) {
        return std::nullopt;
    }

    current_bitrate_kbps_ = next;
    has_last_change_ = true;
    last_change_us_ = now_us;
    ++step_up_count_;
    return next;
}

} // namespace llgss::core
