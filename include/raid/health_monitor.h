#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>

#include "raid/types.h"

namespace raid {

enum class PathState : uint8_t {
    kHealthy = 0,   // Closed: normal traffic allowed.
    kCooldown = 1,  // Open: path paused with exponential backoff.
    kProbing = 2,   // Half-Open: admitting controlled probe trials before upgrading back.
};

inline const char* PathStateName(PathState state) {
    switch (state) {
        case PathState::kHealthy:
            return "HEALTHY";
        case PathState::kCooldown:
            return "COOLDOWN";
        case PathState::kProbing:
            return "PROBING";
    }
    return "UNKNOWN";
}

// Circuit-breaker + hysteresis monitor for a single transport path (e.g., an RDMA NIC/QP).
// Combines:
//   - Mooncake TENT RailMonitor's Closed / Open (exponential cooldown) / Half-Open single-trial gate.
//   - Alibaba Pangu's consecutive-success hysteresis (S clean probes before upgrade) to prevent flapping.
class PathHealthMonitor {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using ClockFn = std::function<TimePoint()>;

    explicit PathHealthMonitor(HealthConfig config = HealthConfig{},
                               ClockFn clock_fn = []() { return Clock::now(); });

    // Pure predicate: true only when the path is Healthy (Closed).
    bool IsHealthy() const;

    PathState State() const;

    // Record a soft failure (e.g., timeout, elevated RTT). Trips to Cooldown once
    // error_threshold is reached within error_window_ms. Returns true if this call
    // transitioned the path out of kHealthy.
    bool RecordFailure();

    // Immediately trip the circuit breaker (e.g., fatal CQ error or link down).
    // Returns true if this call transitioned the path out of kHealthy.
    bool TripImmediately();

    // Record a successful data operation on a Healthy path (resets soft-error counter,
    // and checks optional RTT soft-fault threshold).
    bool RecordDataSuccess(uint64_t rtt_us = 0);

    // Probe admission gate for background recovery:
    // Returns a non-zero probe token if the caller is permitted to send ONE probe now.
    // Guarantees at most one probe is in flight at any time.
    uint64_t TryAdmitProbe();

    // Report outcome of a previously admitted probe token.
    // Returns true if the path transitioned back to kHealthy (ready for upgrade).
    bool RecordProbeSuccess(uint64_t token, uint64_t rtt_us = 0);
    void RecordProbeFailure(uint64_t token);
    void CancelProbe(uint64_t token);

    // Snapshot metrics for observability / testing.
    uint32_t CurrentCooldownMs() const;
    uint32_t ConsecutiveProbeSuccesses() const;

private:
    void ArmCooldownLocked(TimePoint now, bool escalate);

    HealthConfig config_;
    ClockFn clock_;

    mutable std::mutex mu_;
    PathState state_ = PathState::kHealthy;

    uint32_t window_errors_ = 0;
    TimePoint window_start_{};

    uint32_t current_cooldown_ms_ = 0;
    TimePoint cooldown_until_{};
    TimePoint last_probe_at_{};

    bool probe_in_flight_ = false;
    uint64_t next_probe_token_ = 1;
    uint64_t active_probe_token_ = 0;
    uint32_t consecutive_probe_successes_ = 0;
    bool was_half_open_trial_ = false;
};

}  // namespace raid
