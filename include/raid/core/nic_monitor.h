#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "raid/core/types.h"
#include "raid/core/verbs_rc.h"
#include "raid/status.h"

namespace raid {
namespace core {

struct NicMonitorEvent {
    NicId nic_id = 0;
    NicState old_state = NicState::kDown;
    NicState new_state = NicState::kDown;
    uint64_t epoch = 0;
    uint64_t alive_mask = 0;
    uint64_t detect_steady_ns = 0;  // std::chrono::steady_clock timestamp at detection.
    NicDesc desc;                   // Fresh snapshot (updated GID/LID/MTU/state/epoch).
    std::string trigger;            // e.g. "ibv_port_err", "netlink_link", "gid_poll"
};

using NicEventCallback = std::function<void(const NicMonitorEvent&)>;

// Event-driven local RDMA NIC monitor.
// Watches:
//   1. Every local ibv_context::async_fd via epoll (sub-ms PORT_ERR / PORT_ACTIVE / GID_CHANGE).
//   2. Linux NETLINK_ROUTE (RTMGRP_LINK | RTMGRP_IPV4_IFADDR) for immediate link/IP changes.
//   3. Lightweight periodic GID sanity check (catches RoCEv2 GID-only removal).
class NicMonitor {
public:
    explicit NicMonitor(uint32_t fallback_poll_ms = 10);
    ~NicMonitor();

    NicMonitor(const NicMonitor&) = delete;
    NicMonitor& operator=(const NicMonitor&) = delete;

    // Register a local opened RDMA device before Start().
    Status AddDevice(const LocalDeviceHandle& handle);

    void SetCallback(NicEventCallback cb);

    Status Start();
    void Stop();

    // Thread-safe snapshots of current local NIC descriptors and alive bitmask.
    std::vector<NicDesc> SnapshotDescs() const;
    uint64_t AliveMask() const;

    // Update advertised DCT number on a monitored NIC (used by DcBridgePlugin on init/link-up).
    void UpdateDctNum(NicId nic_id, uint32_t dct_num);

    // Force an immediate state refresh across all monitored NICs (helpful in tests).
    void RefreshNow(const std::string& trigger = "manual_refresh");

private:
    struct WatchedNic {
        LocalNicConfig config;
        ibv_context* ctx = nullptr;
        NicDesc desc;
    };

    void RunLoop();
    void DrainIbvAsyncEvents(size_t idx);
    void DrainNetlinkEvents();
    void RefreshNicLocked(size_t idx,
                          const std::string& trigger,
                          std::vector<NicMonitorEvent>* pending_events);
    uint64_t ComputeAliveMaskLocked() const;

    uint32_t fallback_poll_ms_ = 10;
    int epoll_fd_ = -1;
    int wakeup_fd_ = -1;
    int netlink_fd_ = -1;

    mutable std::mutex mu_;
    std::vector<WatchedNic> nics_;
    NicEventCallback cb_;

    std::atomic<bool> running_{false};
    std::thread thread_;
};

}  // namespace core
}  // namespace raid
