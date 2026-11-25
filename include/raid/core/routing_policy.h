#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "raid/core/types.h"
#include "raid/health_monitor.h"

namespace raid {
namespace core {

enum class TransportTier : uint8_t {
    kNone = 0,
    kRdmaRc = 1,   // Default primary tier: full-duplex pure-Verbs RC QP.
    kRdmaDc = 2,   // Optional large-scale mlx5dv DCQP bridge plugin.
    kTcp = 3,      // Fallback tier: TcpBond RMA.
};

inline const char* TransportTierName(TransportTier tier) {
    switch (tier) {
        case TransportTier::kNone:
            return "NONE";
        case TransportTier::kRdmaRc:
            return "RDMA_RC";
        case TransportTier::kRdmaDc:
            return "RDMA_DC";
        case TransportTier::kTcp:
            return "TCP_BOND";
    }
    return "UNKNOWN";
}

enum class RebalanceMode : uint8_t {
    // Default (Option B): sticky on healthy same-rail RC QP.
    // Rebalances back ONLY when currently degraded (TCP, DCQP, or cross-rail temporary path).
    kSticky = 0,

    // Preemptively switches back whenever a higher-priority path recovers and passes probes.
    kPreemptive = 1,
};

struct PathCandidate {
    PathId path;
    RailId local_rail = 0;
    RailId remote_rail = 0;
    NicState local_state = NicState::kDown;
    NicState remote_state = NicState::kDown;
    PathState health_state = PathState::kCooldown;
    uint64_t rtt_us = 0;
    uint32_t active_queues = 0;

    bool IsUsableRdma() const {
        return path.valid() && local_state == NicState::kUp && remote_state == NicState::kUp &&
               health_state == PathState::kHealthy;
    }

    bool IsSameRail() const { return local_rail == remote_rail; }
};

struct RoutingPolicy {
    RebalanceMode rebalance_mode = RebalanceMode::kSticky;

    // 1) Static/topology admission predicate: returns true if (local_nic -> remote_nic) is allowed.
    std::function<bool(const NicDesc& local, const NicDesc& remote)> allow_path;

    // 2) Dynamic path selector: picks the best usable RDMA PathId from `candidates`,
    //    or returns PathId{-1, -1} if no RDMA path is healthy (triggers L2 TcpBond fallback).
    std::function<PathId(const std::vector<PathCandidate>& candidates,
                         PathId current,
                         uint64_t flow_key)>
        select_path;

    // 3) Rebalance predicate evaluated after a previously faulted path passes health probes.
    std::function<bool(const PathCandidate* current_cand,
                       const PathCandidate& best_cand,
                       TransportTier current_tier)>
        should_rebalance;
};

// Built-in Policy 1: Strict Rail-Only (local.rail_id == remote.rail_id).
// Never routes cross-rail; if R0 dies, switches both ends to Rail 1 (L1, R1).
RoutingPolicy StrictRailPolicy(RebalanceMode rebalance = RebalanceMode::kSticky);

// Built-in Policy 2 (Default): Prefer Same-Rail, allow Cross-Rail fallback.
// Prefers (L_i, R_i); if unavailable, prefers keeping healthy local NIC (L_i, R_j) before
// switching both ends, surviving simultaneous cross-NIC failures (e.g. L1 down + R0 down -> L0->R1).
RoutingPolicy PreferSameRailPolicy(RebalanceMode rebalance = RebalanceMode::kSticky);

// Built-in Policy 3: Multi-NIC Hash-Spread across all healthy paths (same-rail or full-matrix).
RoutingPolicy HashSpreadPolicy(bool allow_cross_rail = true,
                               RebalanceMode rebalance = RebalanceMode::kSticky);

}  // namespace core
}  // namespace raid
