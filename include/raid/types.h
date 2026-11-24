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

// R-AID fault-recovery semantics per operation.
enum class OpSemantics : uint8_t {
    kIdempotent = 0,   // Safe to blindly replay on failure (zero completion-log overhead).
    kExactlyOnce = 1,  // Protected by R-AID completion log; splits pre-failure vs post-failure.
};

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
    uint16_t rdma_port = 0;  // RDMA CM port (0 = RDMA disabled for this endpoint).
};

struct RdmaDeviceSpec {
    std::string eth_name;
    std::string mlx_name;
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
    uint16_t node_id = 0;
    bool enable_rdma = true;
    bool enable_tcp = true;
    TransportPolicy default_policy = TransportPolicy::kAuto;
    std::string rdma_config_file;  // Optional legacy R-AID node JSON config path.
    std::vector<RdmaDeviceSpec> rdma_devices;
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
