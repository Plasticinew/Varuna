#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "raid/status.h"

namespace raid {

enum class TransportKind : uint8_t {
    kNone = 0,
    kRdmaRc = 1,
    kRdmaDc = 2,
    kTcp = 3,
};

inline const char* TransportKindName(TransportKind kind) {
    switch (kind) {
        case TransportKind::kNone:
            return "NONE";
        case TransportKind::kRdmaRc:
            return "RDMA_RC";
        case TransportKind::kRdmaDc:
            return "RDMA_DC";
        case TransportKind::kTcp:
            return "TCP";
    }
    return "UNKNOWN";
}

enum class TransportPolicy : uint8_t {
    kAuto = 0,        // Prefer RDMA (RC -> DC), downgrade to TCP on failure, auto-upgrade back.
    kPreferRdma = 1,  // Same as kAuto, explicitly prioritizing RDMA recovery.
    kForceRdma = 2,   // Never downgrade to TCP (useful for RDMA-only testing).
    kForceTcp = 3,    // Always route over TCP (useful for baseline/testing).
};

// Pluggable 2D multi-NIC path selection & Sticky rebalance policy.
enum class RoutingStrategy : uint8_t {
    kPreferSameRail = 0,  // Default: prefer same rail, failover cross-rail, sticky rebalance.
    kStrictRail = 1,      // Strict rail affinity (no cross-rail RDMA; failover directly to TcpBond).
    kHashSpread = 2,      // Load-balance queues across all healthy 2D paths.
};

// Optional mlx5dv DCQP (DCT + pooled DCI) failover bridge policy.
enum class DcBridgePolicy : uint8_t {
    kDisabled = 0,         // Pure standard libibverbs OOB batched RC rebuild only.
    kAutoByThreshold = 1,  // Bridge via DCQP when concurrent failing QPs > dc_qp_threshold.
    kAlways = 2,           // Always bridge via DCQP first when available, then rebuild RC in background.
};

// R-AID fault-recovery semantics per operation.
enum class OpSemantics : uint8_t {
    kIdempotent = 0,   // Safe to blindly replay on failure (zero completion-log overhead).
    kExactlyOnce = 1,  // Protected by R-AID completion log; splits pre-failure vs post-failure.
};

// Execution & fault-recovery mode for one-sided Fetch-And-Add (FAA).
enum class FaaMode : uint8_t {
    kBlindRetransmit = 0,  // One-sided native hardware FETCH_AND_ADD; blindly replayed on failover.
    kCasExactlyOnce = 1,   // One-sided 2-phase UID-CAS + witness log; strictly never double-applied.
};

inline constexpr OpSemantics ToOpSemantics(FaaMode mode) {
    return mode == FaaMode::kBlindRetransmit ? OpSemantics::kIdempotent
                                             : OpSemantics::kExactlyOnce;
}

enum class OpType : uint8_t {
    kRead = 0,
    kWrite = 1,
    kCas = 2,
    kFaa = 3,
};

enum OpFlags : uint32_t {
    kOpFlagNone = 0,
    kOpFlagSignaled = 1u << 0,
    kOpFlagInline = 1u << 1,
    kOpFlagFence = 1u << 2,
};

struct EndpointAddr {
    std::string host = "127.0.0.1";
    std::string tcp_host;    // Optional separate IP/host for TCP fallback (defaults to `host`).
    uint16_t tcp_port = 0;   // TCP RMA control & fallback port (0 = ephemeral on server).
    uint16_t rdma_port = 0;  // Bilateral RDMA OOB seed port (0 = RDMA disabled for this endpoint).
};

struct RdmaDeviceSpec {
    std::string eth_name;
    std::string mlx_name;
    std::string ip;
    uint16_t port = 0;
    uint16_t rail_id = 0xFFFFu;  // 0xFFFF = auto-assign sequential rail index (0, 1, ...).
    uint8_t ib_port_num = 1;
};

struct TcpBindEndpoint {
    int32_t nic_id = -1;
    std::string ifname;
    std::string ip;
    uint16_t port = 0;
};

struct HealthConfig {
    uint32_t error_threshold = 3;            // Soft errors within window to trip circuit breaker.
    uint32_t error_window_ms = 5000;         // Sliding window for error counting.
    uint32_t initial_cooldown_ms = 1000;     // Initial cooldown after tripping to Open.
    uint32_t max_cooldown_ms = 30000;        // Exponential backoff cap.
    uint32_t probe_interval_ms = 500;        // Exploratory / Half-Open probe cadence.
    uint32_t upgrade_success_threshold = 3;  // Consecutive clean probes needed to upgrade back.
    uint32_t downgrade_rtt_us = 0;           // Optional soft-fault RTT threshold (0 = disabled).
    uint32_t op_timeout_ms = 2000;           // Socket / transport I/O timeout.
    bool enable_auto_upgrade = true;         // Background probe thread to restore RDMA.
    bool blind_retransmit = false;           // Test-only ablation: skip completion-log check on downgrade.
};

struct EngineConfig {
    uint32_t node_id = 0;
    bool enable_rdma = true;
    bool enable_tcp = true;
    TransportPolicy default_policy = TransportPolicy::kAuto;
    RoutingStrategy routing_strategy = RoutingStrategy::kPreferSameRail;
    DcBridgePolicy dc_policy = DcBridgePolicy::kAutoByThreshold;
    uint32_t dc_qp_threshold = 16;           // Calibrated on ConnectX-5: pure RC <=16, DC >16.
    uint32_t dc_pool_size = 8;
    bool dc_enable_bg_rc_rebuild = true;     // Upgrade bridged RDMA_DC channels back to RDMA_RC in background.
    uint32_t nic_poll_ms = 2;
    uint8_t rc_ack_timeout = 14;             // ~67ms hardware RC ACK timeout.
    bool disable_bilateral_push = false;     // Test-only ablation: disable OOB kNicEvent push.
    std::string rdma_config_file;            // Optional R-AID node JSON config path.
    std::vector<RdmaDeviceSpec> rdma_devices;
    std::vector<TcpBindEndpoint> tcp_binds;  // Optional explicit TcpBond control/RMA binds.
    HealthConfig health;
    uint32_t tcp_worker_threads = 4;
};

// Local registered memory handle. Hides all per-NIC lkey/rkey details.
struct MemRegion {
    void* addr = nullptr;
    size_t size = 0;
    uint32_t region_id = 0;

    bool valid() const { return addr != nullptr && size > 0; }
};

// Remote memory region descriptor obtained from a peer.
struct RemoteRegion {
    uint64_t base_addr = 0;
    size_t size = 0;
    uint32_t region_id = 0;

    bool valid() const { return size > 0; }
};

// Stack-allocatable operation descriptor (zero heap allocation on hot path).
struct OpDesc {
    OpType op = OpType::kRead;
    OpSemantics semantics = OpSemantics::kExactlyOnce;
    uint32_t region_id = 0;
    void* local_buf = nullptr;
    uint64_t remote_offset = 0;
    uint32_t length = 0;
    uint64_t compare_val = 0;   // Used by kCas.
    uint64_t swap_or_add = 0;   // Used by kCas / kFaa.
    uint64_t user_tag = 0;      // Echoed in Completion (e.g., coroutine ID).
    uint32_t flags = kOpFlagSignaled;
};

struct Completion {
    uint64_t user_tag = 0;
    StatusCode status = StatusCode::kOk;
    TransportKind executed_on = TransportKind::kNone;
    uint64_t cas_old_value = 0;
};

struct TransportSwitchEvent {
    TransportKind from = TransportKind::kNone;
    TransportKind to = TransportKind::kNone;
    uint64_t epoch = 0;
    std::string reason;
    int16_t from_local_nic = -1;
    int16_t from_remote_nic = -1;
    int16_t to_local_nic = -1;
    int16_t to_remote_nic = -1;
    uint64_t switch_latency_us = 0;
};

using SwitchCallback = std::function<void(const TransportSwitchEvent&)>;

struct ChannelStats {
    TransportKind active_transport = TransportKind::kNone;
    uint64_t epoch = 0;
    uint64_t ops_rdma_rc = 0;
    uint64_t ops_rdma_dc = 0;
    uint64_t ops_tcp = 0;
    uint64_t downgrades = 0;
    uint64_t upgrades = 0;
    uint64_t recoveries = 0;
    uint64_t pre_failure_retransmits = 0;
    uint64_t post_failure_skipped = 0;
    uint64_t probes_sent = 0;
    uint64_t probes_succeeded = 0;
    uint64_t probes_failed = 0;
};

}  // namespace raid
