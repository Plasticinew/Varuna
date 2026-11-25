#pragma once

// Motor adapter onto R-AID's pure-Verbs bilateral multi-NIC runtime (`raid::core`).
// Zero rdma_cm, zero Boost/TBB headers.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdlib>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <infiniband/verbs.h>

#include "raid/core/dc_bridge_mlx5.h"
#include "raid/core/node.h"
#include "raid/core/zqp_compat.h"

using std::string;
using std::unordered_map;
using std::vector;

namespace zrdma {

const uint64_t magic_number = 0xdeadbeefcafebabeULL;

inline raid::Status LoadMotorNodeConfig(const std::string& json_path,
                                        bool enable_telemetry,
                                        raid::core::NodeConfig* out) {
    raid::core::EnableMlx5DcBridgePlugin();
    raid::Status st = raid::core::LoadNodeConfigFromZqpJson(json_path, out);
    if (!st.ok()) {
        return st;
    }

    out->enable_recovery_telemetry = enable_telemetry;
    out->nic_poll_ms = 5;

    const char* v_dc = std::getenv("VARUNA_DCQP");
    const char* r_dc = std::getenv("RAID_DCQP");
    if ((v_dc != nullptr && v_dc[0] == '0') || (r_dc != nullptr && r_dc[0] == '0')) {
        out->dc_bridge.mode = raid::core::DcBridgeMode::kDisabled;
    } else {
        out->dc_bridge.mode = raid::core::DcBridgeMode::kAlways;
    }

    const char* no_bg_rc = std::getenv("RAID_NO_BACKUP_RC");
    if (no_bg_rc != nullptr && no_bg_rc[0] == '1') {
        out->dc_bridge.enable_bg_rc_rebuild = false;
    }

    const char* full_rexmit = std::getenv("RAID_FULL_RETRANSMIT");
    if (full_rexmit != nullptr && full_rexmit[0] == '1') {
        out->health.blind_retransmit = true;
    }
    return raid::Status::Ok();
}

}  // namespace zrdma
