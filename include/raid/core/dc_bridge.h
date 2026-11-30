#pragma once

#include <infiniband/verbs.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "raid/core/types.h"
#include "raid/status.h"

namespace raid {
namespace core {

enum class DcBridgeMode : uint8_t {
    kDisabled = 0,         // Pure standard libibverbs RC <-> TcpBond (zero vendor extension).
    kAutoByThreshold = 1,  // Option B default: activate DCQP bridge iff affected_queues > qp_threshold.
    kAlways = 2,           // Force DCQP bridge on every failover, then rebuild RC in background.
};

inline const char* DcBridgeModeName(DcBridgeMode mode) {
    switch (mode) {
        case DcBridgeMode::kDisabled:
            return "DISABLED";
        case DcBridgeMode::kAutoByThreshold:
            return "AUTO_BY_THRESHOLD";
        case DcBridgeMode::kAlways:
            return "ALWAYS";
    }
    return "UNKNOWN";
}

// Pluggable vendor-extension interface for O(1) Dynamically Connected (DCQP) bridging
// during high-QP-count NIC failovers.
//
// Core `raid_core` depends ONLY on this abstract interface (pure standard <infiniband/verbs.h>),
// keeping zero <infiniband/mlx5dv.h> or libmlx5 dependency in the core library.
class DcBridgePlugin {
public:
    virtual ~DcBridgePlugin() = default;

    virtual const char* Name() const = 0;

    // Initialize responder DCT (with SRQ credits) and pooled initiator DCIs on `nic_id`.
    // Writes the responder `dct_num` to `*dct_num_out` for advertisement in NicDesc.
    virtual Status InitLocalNic(NicId nic_id,
                                ibv_context* ctx,
                                ibv_pd* pd,
                                const NicDesc& desc,
                                uint32_t dci_pool_size,
                                uint32_t* dct_num_out) = 0;

    // Refresh DCT / DCI state when a local NIC transitions back to UP or changes GID/MTU.
    virtual Status RefreshLocalNic(NicId nic_id,
                                   const NicDesc& fresh_desc,
                                   uint32_t* dct_num_out) = 0;

    // Synchronize the 2D `ibv_ah*` + `(dct_num, lid)` matrix for `peer_id` whenever
    // local or remote NicDesc state/epoch updates.
    using PathAllowFn = std::function<bool(const NicDesc& local, const NicDesc& remote)>;
    virtual void SyncPeerPaths(NodeId peer_id,
                               const std::vector<NicDesc>& local_nics,
                               const std::vector<NicDesc>& remote_nics,
                               const PathAllowFn& allow_path = nullptr) = 0;

    // Fast predicate: true iff `path = (local_nic, remote_nic)` currently has a valid
    // pre-built AH and non-zero remote `dct_num`.
    virtual bool HasUsablePath(NodeId peer_id, PathId path) const = 0;

    // Ensure `path = (local_nic, remote_nic)` has a valid `ibv_ah` when selected by
    // `RoutingPolicy` (e.g., on-demand cross-rail fallback under asymmetric dual-NIC failures,
    // without stalling steady-state setup in cross-rail ARP timeouts on isolated rail switches).
    virtual bool EnsureUsablePath(NodeId peer_id,
                                  PathId path,
                                  const NicDesc& local_nic,
                                  const NicDesc& remote_nic) {
        (void)local_nic;
        (void)remote_nic;
        return HasUsablePath(peer_id, path);
    }

    // One-sided RDMA READ over a pooled DCI targeting `(peer_id, path)`.
    virtual Status Read(NodeId peer_id,
                        PathId path,
                        uint64_t flow_key,
                        void* local_addr,
                        uint32_t lkey,
                        uint64_t remote_addr,
                        uint32_t rkey,
                        uint32_t length,
                        uint32_t timeout_ms) = 0;

    // One-sided RDMA WRITE over a pooled DCI targeting `(peer_id, path)`.
    // If `log_slot_local_addr != nullptr && remote_log_slot_addr != 0`, chains an ordered
    // 16-byte CompletionLogSlot RDMA WRITE onto the same DCI WQE burst so responder
    // `inbound_log[slot]` stays 100% consistent without consuming DCT SRQ WQEs.
    virtual Status Write(NodeId peer_id,
                         PathId path,
                         uint64_t flow_key,
                         const void* local_addr,
                         uint32_t lkey,
                         uint64_t remote_addr,
                         uint32_t rkey,
                         uint32_t length,
                         const void* log_slot_local_addr,
                         uint32_t log_slot_lkey,
                         uint64_t remote_log_slot_addr,
                         uint32_t remote_log_rkey,
                         uint32_t timeout_ms) = 0;

    // One-sided 64-bit Atomic Compare-And-Swap over a pooled DCI targeting `(peer_id, path)`.
    virtual Status CompareAndSwap(NodeId peer_id,
                                  PathId path,
                                  uint64_t flow_key,
                                  void* result_local_addr,
                                  uint32_t result_lkey,
                                  uint64_t remote_addr,
                                  uint32_t rkey,
                                  uint64_t expected,
                                  uint64_t swap_val,
                                  uint64_t* observed_old_out,
                                  uint32_t timeout_ms) = 0;

    // One-sided 64-bit Atomic Fetch-And-Add over a pooled DCI targeting `(peer_id, path)`.
    virtual Status FetchAndAdd(NodeId peer_id,
                               PathId path,
                               uint64_t flow_key,
                               void* result_local_addr,
                               uint32_t result_lkey,
                               uint64_t remote_addr,
                               uint32_t rkey,
                               uint64_t add_val,
                               uint64_t* observed_old_out,
                               uint32_t timeout_ms) = 0;

    virtual void Shutdown() = 0;
};

struct DcBridgeConfig {
    DcBridgeMode mode = DcBridgeMode::kAutoByThreshold;
    uint32_t qp_threshold = 16;           // Empirical ConnectX-5 crossover: pure RC <=16, DC >16.
    uint32_t dci_pool_size = 8;           // Pooled DCIs per local NIC for concurrent multi-QP throughput.
    uint32_t rc_rebuild_batch_size = 32;  // Batch size for asynchronous background RC QP rebuilds.
    bool enable_bg_rc_rebuild = true;     // Automatically upgrade RDMA_DC routes to RDMA_RC in background.
    std::shared_ptr<DcBridgePlugin> plugin;  // Optional explicit instance; falls back to registered factory.
};

using DcBridgePluginFactory = std::function<std::shared_ptr<DcBridgePlugin>()>;

// Register / query default process-wide DcBridgePlugin factory (e.g. mlx5dv implementation).
void RegisterDcBridgePluginFactory(DcBridgePluginFactory factory);
std::shared_ptr<DcBridgePlugin> CreateDefaultDcBridgePlugin();

}  // namespace core
}  // namespace raid
