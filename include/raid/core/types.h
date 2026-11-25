#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace raid {
namespace core {

using NodeId = uint32_t;
using NicId = uint16_t;
using RailId = uint16_t;
using QueueId = uint64_t;
using RegId = uint32_t;

struct PathId {
    int16_t local_nic = -1;
    int16_t remote_nic = -1;

    bool valid() const { return local_nic >= 0 && remote_nic >= 0; }
    bool operator==(const PathId& o) const {
        return local_nic == o.local_nic && remote_nic == o.remote_nic;
    }
    bool operator!=(const PathId& o) const { return !(*this == o); }
};

enum class NicState : uint8_t {
    kUp = 0,        // Port ACTIVE and valid RoCEv2/IB GID available.
    kDegraded = 1,  // Soft fault (elevated RTT / packet loss).
    kDown = 2,      // Port DOWN, GID unavailable, or fatal HCA error.
};

inline const char* NicStateName(NicState s) {
    switch (s) {
        case NicState::kUp:
            return "UP";
        case NicState::kDegraded:
            return "DEGRADED";
        case NicState::kDown:
            return "DOWN";
    }
    return "UNKNOWN";
}

// Authoritative descriptor of a single RDMA NIC (local or remote).
struct NicDesc {
    NicId nic_id = 0;
    RailId rail_id = 0;
    uint8_t port_num = 1;
    uint8_t gid_index = 0;
    std::array<uint8_t, 16> gid{};
    uint16_t lid = 0;
    uint8_t mtu = 0;       // Matches enum ibv_mtu (1=256..5=4096).
    uint32_t dct_num = 0;  // Optional: populated only when DcBridgePlugin is enabled.
    std::string eth_name;  // e.g. "ens1f0"
    std::string ip;        // e.g. "10.10.1.1"
    uint16_t ctrl_port = 0;
    NicState state = NicState::kDown;
    uint64_t epoch = 1;    // Monotonically incremented on every DOWN/UP/GID change.
};

// User configuration for one local RDMA NIC.
struct LocalNicConfig {
    NicId nic_id = 0;
    RailId rail_id = 0;
    std::string mlx_name;     // e.g. "mlx5_2"
    std::string eth_name;     // e.g. "ens1f0"
    std::string ip;           // e.g. "10.10.1.1"
    uint16_t ctrl_port = 0;   // OOB TCP control port on this NIC.
    uint8_t port_num = 1;
    bool require_ipv4_gid = true;  // For RoCEv2, require IPv4-mapped GID matching `ip`.
};

// Pure-Verbs RC QP endpoint parameters exchanged over OOB TCP (replaces rdma_cm).
struct QpEndpointInfo {
    uint32_t qpn = 0;
    uint32_t psn = 0;
    uint16_t lid = 0;
    uint8_t port_num = 1;
    uint8_t gid_index = 0;
    uint8_t mtu = 0;  // enum ibv_mtu
    std::array<uint8_t, 16> gid{};
};

// Registered memory region descriptor with per-NIC rkeys.
struct MrDesc {
    RegId region_id = 0;
    uint64_t addr = 0;
    uint64_t size = 0;
    std::vector<uint32_t> rkeys;  // Indexed by remote NicId [0, N).
};

// Local TCP bind specification for TcpBond.
struct TcpBindSpec {
    NicId nic_id = 0;
    std::string eth_name;  // Optional; if non-empty, SO_BINDTODEVICE is attempted.
    std::string ip;        // Must be an explicit IP (never "0.0.0.0" or mgmt 128.110.x.x).
    uint16_t port = 0;     // 0 = ephemeral (for unit tests).
};

// Guardrail: never bind or connect experimental data/control traffic onto cluster management NICs
// (128.110.x.x) or wildcard 0.0.0.0.
inline bool IsForbiddenControlIp(const std::string& ip) {
    if (ip.empty() || ip == "0.0.0.0" || ip == "::") {
        return true;
    }
    if (ip.rfind("128.110.", 0) == 0) {
        return true;
    }
    return false;
}

}  // namespace core
}  // namespace raid
