#include "raid/health_monitor.h"

#include <algorithm>

namespace raid {

PathHealthMonitor::PathHealthMonitor(HealthConfig config, ClockFn clock_fn)
    : config_(config), clock_(std::move(clock_fn)) {
    if (config_.error_threshold == 0) {
        config_.error_threshold = 1;
    }
    if (config_.initial_cooldown_ms == 0) {
        config_.initial_cooldown_ms = 100;
    }
    if (config_.max_cooldown_ms < config_.initial_cooldown_ms) {
        config_.max_cooldown_ms = config_.initial_cooldown_ms;
    }
    if (config_.upgrade_success_threshold == 0) {
        config_.upgrade_success_threshold = 1;
    }
}

bool PathHealthMonitor::IsHealthy() const {
    std::lock_guard<std::mutex> lock(mu_);
    return state_ == PathState::kHealthy;
}

PathState PathHealthMonitor::State() const {
    std::lock_guard<std::mutex> lock(mu_);
    return state_;
}

bool PathHealthMonitor::RecordFailure() {
    std::lock_guard<std::mutex> lock(mu_);
    if (state_ != PathState::kHealthy) {
        // Already Open/Half-Open: do not re-trip on a burst of in-flight failures.
        return false;
    }

    const TimePoint now = clock_();
    const auto window = std::chrono::milliseconds(config_.error_window_ms);
    if (window_errors_ == 0 || (now - window_start_) > window) {
        window_start_ = now;
        window_errors_ = 1;
    } else {
        ++window_errors_;
    }

    if (window_errors_ >= config_.error_threshold) {
        ArmCooldownLocked(now, /*escalate=*/false);
        return true;
    }
    return false;
}

bool PathHealthMonitor::TripImmediately() {
    std::lock_guard<std::mutex> lock(mu_);
    if (state_ != PathState::kHealthy) {
        return false;
    }
    ArmCooldownLocked(clock_(), /*escalate=*/false);
    return true;
}

bool PathHealthMonitor::RecordDataSuccess(uint64_t rtt_us) {
    std::lock_guard<std::mutex> lock(mu_);
    if (state_ != PathState::kHealthy) {
        return false;
    }

    // Optional soft-fault detection (e.g., PFC storm inflating RDMA RTT).
    if (config_.downgrade_rtt_us > 0 && rtt_us > config_.downgrade_rtt_us) {
        const TimePoint now = clock_();
        const auto window = std::chrono::milliseconds(config_.error_window_ms);
        if (window_errors_ == 0 || (now - window_start_) > window) {
            window_start_ = now;
            window_errors_ = 1;
        } else {
            ++window_errors_;
        }
        if (window_errors_ >= config_.error_threshold) {
            ArmCooldownLocked(now, /*escalate=*/false);
            return true;
        }
        return false;
    }

    window_errors_ = 0;
    return false;
}

uint64_t PathHealthMonitor::TryAdmitProbe() {
    std::lock_guard<std::mutex> lock(mu_);
    if (state_ == PathState::kHealthy || probe_in_flight_) {
        return 0;
    }

    const TimePoint now = clock_();
    const auto probe_interval = std::chrono::milliseconds(config_.probe_interval_ms);

    if (state_ == PathState::kCooldown) {
        if (now >= cooldown_until_) {
            // Cooldown elapsed -> enter Half-Open and admit a single trial.
            state_ = PathState::kProbing;
            was_half_open_trial_ = true;
        } else if (config_.probe_interval_ms > 0 &&
                   (last_probe_at_ == TimePoint{} || (now - last_probe_at_) >= probe_interval)) {
            // Exploratory probe during cooldown for early recovery of transient faults.
            was_half_open_trial_ = false;
        } else {
            return 0;
        }
    } else {
        // Already in kProbing (collecting consecutive hysteresis successes).
        if (config_.probe_interval_ms > 0 && last_probe_at_ != TimePoint{} &&
            (now - last_probe_at_) < probe_interval) {
            return 0;
        }
        was_half_open_trial_ = true;
    }

    probe_in_flight_ = true;
    last_probe_at_ = now;
    active_probe_token_ = next_probe_token_++;
    if (active_probe_token_ == 0) {
        active_probe_token_ = next_probe_token_++;
    }
    return active_probe_token_;
}

bool PathHealthMonitor::RecordProbeSuccess(uint64_t token, uint64_t rtt_us) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!probe_in_flight_ || token == 0 || token != active_probe_token_) {
        return false;
    }

    probe_in_flight_ = false;
    active_probe_token_ = 0;

    // Reject upgrade if RTT is still degraded.
    if (config_.downgrade_rtt_us > 0 && rtt_us > config_.downgrade_rtt_us) {
        consecutive_probe_successes_ = 0;
        if (was_half_open_trial_) {
            ArmCooldownLocked(clock_(), /*escalate=*/true);
        }
        return false;
    }

    state_ = PathState::kProbing;
    ++consecutive_probe_successes_;

    if (consecutive_probe_successes_ >= config_.upgrade_success_threshold) {
        state_ = PathState::kHealthy;
        window_errors_ = 0;
        current_cooldown_ms_ = 0;
        consecutive_probe_successes_ = 0;
        was_half_open_trial_ = false;
        return true;
    }
    return false;
}

void PathHealthMonitor::RecordProbeFailure(uint64_t token) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!probe_in_flight_ || token == 0 || token != active_probe_token_) {
        return;
    }

    probe_in_flight_ = false;
    active_probe_token_ = 0;
    consecutive_probe_successes_ = 0;

    if (was_half_open_trial_) {
        // Half-Open trial failed -> double cooldown and re-arm Open state.
        ArmCooldownLocked(clock_(), /*escalate=*/true);
    }
    // Exploratory probe failure during Cooldown does not escalate backoff.
}

void PathHealthMonitor::CancelProbe(uint64_t token) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!probe_in_flight_ || token == 0 || token != active_probe_token_) {
        return;
    }
    probe_in_flight_ = false;
    active_probe_token_ = 0;
}

uint32_t PathHealthMonitor::CurrentCooldownMs() const {
    std::lock_guard<std::mutex> lock(mu_);
    return current_cooldown_ms_;
}

uint32_t PathHealthMonitor::ConsecutiveProbeSuccesses() const {
    std::lock_guard<std::mutex> lock(mu_);
    return consecutive_probe_successes_;
}

void PathHealthMonitor::ArmCooldownLocked(TimePoint now, bool escalate) {
    if (!escalate || current_cooldown_ms_ == 0) {
        current_cooldown_ms_ = config_.initial_cooldown_ms;
    } else {
        uint64_t doubled = static_cast<uint64_t>(current_cooldown_ms_) * 2;
        current_cooldown_ms_ = static_cast<uint32_t>(
            std::min<uint64_t>(doubled, config_.max_cooldown_ms));
    }

    state_ = PathState::kCooldown;
    cooldown_until_ = now + std::chrono::milliseconds(current_cooldown_ms_);
    last_probe_at_ = now;
    window_errors_ = 0;
    consecutive_probe_successes_ = 0;
    was_half_open_trial_ = false;
}

}  // namespace raid
