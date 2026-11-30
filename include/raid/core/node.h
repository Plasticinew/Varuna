#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "raid/completion_log.h"
#include "raid/core/ctrl_protocol.h"
#include "raid/core/dc_bridge.h"
#include "raid/core/nic_monitor.h"
#include "raid/core/routing_policy.h"
#include "raid/core/tcp_bond.h"
#include "raid/core/types.h"
#include "raid/core/verbs_rc.h"
#include "raid/health_monitor.h"
#include "raid/status.h"
#include "raid/types.h"

namespace raid {
namespace core {

struct FailoverEvent {
    QueueId queue_id = 0;
    NodeId peer_node_id = 0;
    uint64_t path_epoch = 0;
    TransportTier from_tier = TransportTier::kNone;
    TransportTier to_tier = TransportTier::kNone;
    PathId from_path;
    PathId to_path;
    std::string reason;
    uint64_t duration_us = 0;
    bool is_rebalance = false;
};

using FailoverCallback = std::function<void(const FailoverEvent&)>;

struct QueueStats {
    TransportTier active_tier = TransportTier::kNone;
    PathId active_path;
    uint64_t path_epoch = 0;
    uint64_t ops_rdma_rc = 0;
    uint64_t ops_rdma_dc = 0;
    uint64_t ops_tcp = 0;
    uint64_t failovers = 0;
    uint64_t rebalances = 0;
    uint64_t pre_failure_retransmits = 0;
    uint64_t post_failure_skipped = 0;
    uint64_t probes_sent = 0;
    uint64_t probes_succeeded = 0;
    uint64_t probes_failed = 0;
};

struct NodeConfig {
    NodeId node_id = 0;
    std::vector<LocalNicConfig> nics;
    std::vector<TcpBindSpec> tcp_binds;  // Optional: if empty, auto-generated from `nics`.
    RoutingPolicy routing = PreferSameRailPolicy();
    HealthConfig health;
    DcBridgeConfig dc_bridge;
    bool enable_tcp_fallback = true;
    bool disable_bilateral_push = false;  // Test-only ablation: suppress kNicEvent(kDown) push.
    bool enable_recovery_telemetry = false;  // Emit EVENT / RECOVERY_STAT lines for eval parsers.
    uint8_t rc_ack_timeout = 14;  // 4.096 us << 14 ≈ 67 ms (fast fallback for silent blackholes).
    uint32_t nic_poll_ms = 10;    // Fast local NIC state poll + ibv_async_event + Netlink.
    uint32_t imm_cq_shards_per_nic = 4;  // Sharded inbound WRITE_WITH_IMM CQs & workers per NIC (env: RAID_IMM_SHARDS; 0 disables workers for pure OneSidedWitness).
    bool pin_imm_workers = false;        // Optional explicit sysfs CPU pinning (env: RAID_PIN_IMM=1).
    bool disable_imm_workers = false;    // Pure one-sided witness responder mode: 0 ImmCqWorker threads, 0% responder CPU (env: RAID_IMM_SHARDS=0 or RAID_ONESIDED_WITNESS=1).
    std::shared_ptr<ServerRegionTable> external_tcp_regions;  // Optional shared region table.
};

class Node;
class PeerSession;

// Ultra-low-overhead C++17 TTAS spinlock for nanosecond data-path critical sections
// (`AsyncChainState::mu` and per-QP `sq_mu`), avoiding glibc pthread_mutex call overhead.
class FastSpinLock {
public:
    void lock() noexcept {
        if (locked_.exchange(1, std::memory_order_acquire) == 0) {
            return;
        }
        LockSlow();
    }

    void unlock() noexcept { locked_.store(0, std::memory_order_release); }

private:
    void LockSlow() noexcept {
        uint32_t spins = 0;
        for (;;) {
            while (locked_.load(std::memory_order_relaxed) != 0) {
                if (++spins < 1024) {
#if defined(__x86_64__) || defined(_M_X64)
                    __builtin_ia32_pause();
#endif
                } else {
                    std::this_thread::yield();
                }
            }
            if (locked_.exchange(1, std::memory_order_acquire) == 0) {
                return;
            }
        }
    }

    std::atomic<uint8_t> locked_{0};
};

// Symmetric Full-Duplex Fault-Tolerant Logical Queue.
// Both peers hold an identical LogicalQueue handle for `queue_id` and can concurrently initiate
// Read / Write / CompareAndSwap / FetchAndAdd with bilateral automatic NIC switching, optional
// O(1) DCQP bridging, L2 TcpBond fallback, and Exactly-Once recovery.
class LogicalQueue : public std::enable_shared_from_this<LogicalQueue> {
public:
    ~LogicalQueue();

    LogicalQueue(const LogicalQueue&) = delete;
    LogicalQueue& operator=(const LogicalQueue&) = delete;

    QueueId queue_id() const { return queue_id_; }
    NodeId peer_node_id() const;
    TransportTier CurrentTier() const;
    PathId CurrentPath() const;
    uint64_t CurrentEpoch() const;
    QueueStats GetStats() const;

    // Transport policy & recovery ablation controls (used by upper raid::Channel).
    Status SetTransportPolicy(TransportPolicy policy);
    TransportPolicy GetTransportPolicy() const { return policy_.load(); }
    void SetBlindRetransmit(bool enabled) { blind_retransmit_.store(enabled); }
    bool BlindRetransmit() const { return blind_retransmit_.load(); }
    void SetFaaMode(FaaMode mode) {
        default_faa_mode_.store(mode, std::memory_order_release);
        chain_faa_mode_.store(mode, std::memory_order_release);
    }
    FaaMode GetFaaMode() const { return default_faa_mode_.load(std::memory_order_acquire); }
    void SetRecoveryTelemetry(bool enabled) { recovery_telemetry_.store(enabled); }
    bool RecoveryTelemetry() const { return recovery_telemetry_.load(); }
    void SetOneSidedWitness(bool enabled) { onesided_witness_.store(enabled); }
    bool OneSidedWitness() const { return onesided_witness_.load(); }
    void SetCasFastPath(bool enabled) { cas_fast_path_.store(enabled, std::memory_order_release); }
    bool CasFastPath() const { return cas_fast_path_.load(std::memory_order_acquire); }

    // ==================== Symmetric RMA Operations ====================
    Status Read(void* local_buf,
                uint64_t remote_offset,
                uint32_t length,
                RegId region_id = 0);

    Status Write(const void* local_buf,
                 uint64_t remote_offset,
                 uint32_t length,
                 OpSemantics semantics = OpSemantics::kExactlyOnce,
                 RegId region_id = 0);

    Status CompareAndSwap(uint64_t* old_val,
                          uint64_t remote_offset,
                          uint64_t expected,
                          uint64_t desired,
                          RegId region_id = 0);

    // One-sided Fetch-And-Add supporting two fault-recovery modes:
    //   1) FaaMode::kBlindRetransmit (OpSemantics::kIdempotent):
    //      1-RTT native hardware FETCH_AND_ADD; blindly replayed on failover.
    //   2) FaaMode::kCasExactlyOnce (OpSemantics::kExactlyOnce, default):
    //      One-sided 2-phase UID-CAS + witness log; strictly never double-applied on failover.
    Status FetchAndAdd(uint64_t* old_val,
                       uint64_t remote_offset,
                       uint64_t add_val,
                       RegId region_id = 0);
    Status FetchAndAdd(uint64_t* old_val,
                       uint64_t remote_offset,
                       uint64_t add_val,
                       RegId region_id,
                       OpSemantics semantics);
    Status FetchAndAdd(uint64_t* old_val,
                       uint64_t remote_offset,
                       uint64_t add_val,
                       OpSemantics semantics,
                       RegId region_id = 0);
    Status FetchAndAdd(uint64_t* old_val,
                       uint64_t remote_offset,
                       uint64_t add_val,
                       FaaMode mode,
                       RegId region_id = 0);
    Status FetchAndAddBlind(uint64_t* old_val,
                            uint64_t remote_offset,
                            uint64_t add_val,
                            RegId region_id = 0) {
        return FetchAndAdd(old_val, remote_offset, add_val, FaaMode::kBlindRetransmit, region_id);
    }
    Status FetchAndAddCas(uint64_t* old_val,
                          uint64_t remote_offset,
                          uint64_t add_val,
                          RegId region_id = 0) {
        return FetchAndAdd(old_val, remote_offset, add_val, FaaMode::kCasExactlyOnce, region_id);
    }

    Status Execute(const OpDesc& op,
                   uint64_t* atomic_old_out = nullptr,
                   TransportTier* executed_tier_out = nullptr);

    // ==================== High-Throughput Async Doorbell Chain API ====================
    // Posts a linked list of standard `ibv_send_wr` operations (READ, WRITE, WRITE_WITH_IMM,
    // ATOMIC_CMP_AND_SWP) with zero heap allocation on the steady-state RC fast path, automatic
    // 2D (lkey, rkey) translation, WRITE_WITH_IMM completion logging, pipelined DCQP/TCP fallback,
    // and selective Exactly-Once chain replay on NIC/path failover.
    Status PostSendChain(ibv_send_wr* wr_chain,
                         ibv_send_wr** bad_wr_out = nullptr,
                         int64_t tail_wr_id_override = -1);

    // Non-blocking send CQ poll: returns 1 if a completion was written to `*wc_out`,
    // 0 if none ready yet, or < 0 on unrecoverable error.
    int PollSendCompletion(ibv_wc* wc_out);

    // Batched non-blocking send CQ poll: writes up to `max_entries` completions into `wc_out`
    // and returns the count (0..max_entries), or < 0 on unrecoverable error.
    int PollSendCompletions(int max_entries, ibv_wc* wc_out);

    // Blocking wait until the most recently posted chain on this queue completes (with failover).
    Status PollTillCompletion(ibv_wc* wc_out = nullptr);

    // Drop any queued synthetic/recovered completions matching `wr_id`.
    void DiscardRecoveredCompletion(uint64_t wr_id);

    // Deterministic fault-injection hook for correctness/timeline tests: transitions the active
    // hardware RC QP to IBV_QPS_ERR without advancing `path_epoch_`, so subsequent WRs flush on
    // hardware and trigger the full CQ-error -> SwitchSingleQueue -> selective replay pipeline.
    void InjectRcErrorForTest();

    enum class FaaFaultPointForTest : uint8_t {
        kNone = 0,
        kBeforePhase1 = 1,             // Fail before Phase 1 (pre-failure).
        kAfterPhase1BeforePhase2 = 2,  // Fail right after Phase 1 commits `cas_uid` (lost P1 ACK).
        kAfterWitnessBeforePhase2 = 3, // Fail after `cas_uid` + witness log commit, before Phase 2.
        kAfterPhase2LostAck = 4,       // Fail after Phase 2 commits (lost final ACK).
        kBlindAfterExecLostAck = 5,    // Fail after native hardware FAA commits (lost ACK).
    };
    void InjectFaaFaultOnceForTest(FaaFaultPointForTest pt) {
        test_faa_fault_.store(static_cast<uint8_t>(pt), std::memory_order_release);
    }

private:
    friend class Node;
    friend class PeerSession;

    struct RcRouteInstance {
        struct MinimalWc {
            uint64_t wr_id;
            ibv_wc_status status;
        };

        Node* owner_node = nullptr;
        uint64_t route_id = 0;
        uint64_t path_epoch = 0;
        PathId path;
        uint16_t imm_shard = 0;
        ibv_qp* qp = nullptr;
        ibv_cq_ex* scq_ex = nullptr;
        ibv_cq* scq = nullptr;
        FastSpinLock sq_mu;  // Serializes post_send + send CQ harvest on this RC QP.
        std::atomic<uint32_t> sq_inflight{0};
        std::atomic<bool> fenced{false};
        std::atomic<bool> hw_fenced{false};
        std::mutex ready_mu;
        std::condition_variable ready_cv;
        bool peer_rtr_ready = true;

        ~RcRouteInstance();

        // Ultra-fast single-threaded extended CQ poll (`ibv_cq_ex` with `wc_flags = 0`, skipping
        // libmlx5 internal spinlocks and 64B `ibv_wc` copies), with seamless `ibv_poll_cq` fallback.
        int PollSendMinimal(int max_entries, MinimalWc* out) noexcept {
            if (scq_ex != nullptr) {
                ibv_poll_cq_attr attr{};
                const int err = ibv_start_poll(scq_ex, &attr);
                if (err == ENOENT) {
                    return 0;
                }
                if (err != 0) {
                    return -1;
                }
                int n = 0;
                do {
                    out[n].wr_id = scq_ex->wr_id;
                    out[n].status = scq_ex->status;
                    ++n;
                } while (n < max_entries && ibv_next_poll(scq_ex) == 0);
                ibv_end_poll(scq_ex);
                return n;
            }
            if (scq == nullptr) {
                return 0;
            }
            ibv_wc wcs[32];
            const int cap = max_entries < 32 ? max_entries : 32;
            const int n = ibv_poll_cq(scq, cap, wcs);
            for (int i = 0; i < n; ++i) {
                out[i].wr_id = wcs[i].wr_id;
                out[i].status = wcs[i].status;
            }
            return n;
        }

        void EnsureHwFenced() {
            if (!hw_fenced.exchange(true, std::memory_order_acq_rel) && qp != nullptr) {
                (void)FenceQpToError(qp);
            }
        }

        void SoftOrHardFence() {
            fenced.store(true, std::memory_order_seq_cst);
            MarkPeerRtrReady();
            // Dekker invariant with post_and_poll: only issue synchronous firmware
            // ibv_modify_qp(ERR) if a worker thread currently has an in-flight WQE!
            if (sq_inflight.load(std::memory_order_seq_cst) > 0) {
                EnsureHwFenced();
            }
        }

        void MarkPeerRtrReady() {
            {
                std::lock_guard<std::mutex> lk(ready_mu);
                peer_rtr_ready = true;
            }
            ready_cv.notify_all();
        }
    };

    LogicalQueue(Node* node, std::shared_ptr<PeerSession> peer, QueueId queue_id);
    Status InitializeLocalLog();
    void Shutdown();

    Status ExecuteRdmaOnce(const std::shared_ptr<RcRouteInstance>& route,
                           const OpDesc& op,
                           uint16_t slot,
                           uint16_t ts,
                           uint64_t cas_uid,
                           bool track_log,
                           uint64_t* atomic_old_out,
                           uint64_t* faa_claimed_base_out = nullptr,
                           bool* faa_has_claimed_base_out = nullptr);

    Status ExecuteDcOnce(PathId path,
                         const OpDesc& op,
                         uint16_t slot,
                         uint16_t ts,
                         uint64_t cas_uid,
                         bool track_log,
                         uint64_t* atomic_old_out,
                         uint64_t* faa_claimed_base_out = nullptr,
                         bool* faa_has_claimed_base_out = nullptr);

    Status ExecuteTcpRmaOnce(const OpDesc& op,
                             uint32_t imm_tag,
                             uint64_t* atomic_old_out);

    Status RecoverAndReplay(const OpDesc& failed_op,
                            uint16_t slot,
                            uint16_t ts,
                            uint64_t cas_uid,
                            bool track_log,
                            uint64_t failed_epoch,
                            PathId failed_path,
                            TransportTier failed_tier,
                            const Status& err,
                            uint64_t* atomic_old_out,
                            TransportTier* executed_tier_out,
                            uint64_t faa_claimed_base = 0,
                            bool faa_has_claimed_base = false);

    uint64_t LookupFaaHint(RegId reg_id, uint64_t offset) const noexcept {
        const uint64_t k =
            (static_cast<uint64_t>(reg_id) << 48) | (offset & 0x0000FFFFFFFFFFFFULL);
        return (faa_hint_key_.load(std::memory_order_relaxed) == k)
                   ? faa_hint_val_.load(std::memory_order_relaxed)
                   : 0ULL;
    }

    void UpdateFaaHint(RegId reg_id, uint64_t offset, uint64_t next_val) noexcept {
        const uint64_t k =
            (static_cast<uint64_t>(reg_id) << 48) | (offset & 0x0000FFFFFFFFFFFFULL);
        faa_hint_key_.store(k, std::memory_order_relaxed);
        faa_hint_val_.store(next_val, std::memory_order_relaxed);
    }

    Status ReadRemoteCompletionLog(std::vector<CompletionLogSlot>* out_slots);
    Status ReadRemoteU64(RegId region_id, uint64_t offset, uint64_t* val_out);
    Status WriteRemoteCompletionSlot(uint16_t slot, uint16_t ts, uint64_t cas_old_val);

    void SetRemoteLogInfo(uint64_t addr, std::vector<uint32_t> rkeys);
    bool GetRemoteLogAccess(NicId remote_nic, uint64_t* addr_out, uint32_t* rkey_out) const;
    bool HasRemoteLogInfo() const;

    struct AsyncChainState;
    AsyncChainState* EnsureAsyncChainState();
    bool ResolveLocalLkeyFast(AsyncChainState* st, const void* buf, size_t len, NicId nic_id,
                              uint32_t* lkey_out);
    bool ResolveRemoteAddrFast(AsyncChainState* st, uintptr_t remote_addr, size_t len,
                               NicId remote_nic, RegId* reg_out, uint64_t* off_out,
                               uint32_t* rkey_out);
    Status ExecuteAsyncSlotOnCurrentRoute(const void* slot_ptr);
    Status RecoverAsyncChainsLocked(AsyncChainState* st, uint64_t failed_epoch,
                                    const std::string& reason);

    void InstallActiveRoute(std::shared_ptr<RcRouteInstance> new_route,
                            TransportTier new_tier,
                            PathId new_path,
                            uint64_t new_epoch,
                            const std::string& reason,
                            bool is_rebalance,
                            uint64_t duration_us = 0);

    void FenceCurrentRcImmediately();
    bool FenceCurrentRcAndCheckInflight();
    void HardFenceNoDrainForRemote(uint64_t max_epoch,
                                   int16_t* prev_nic_out = nullptr,
                                   int16_t* cur_nic_out = nullptr);
    void HardFenceEpochForRemote(uint64_t max_epoch);
    void MarkRemoteEpochFenced(uint64_t epoch);
    bool IsRemoteEpochFenced(uint64_t epoch) const;
    bool TryReserveOpenEpoch(uint64_t epoch);
    void ClearPendingOpenEpoch(uint64_t epoch);
    uint64_t PendingOpenEpoch() const;
    void MarkEpochPeerReady(uint64_t epoch);

    Node* node_ = nullptr;
    std::shared_ptr<PeerSession> peer_;
    const QueueId queue_id_ = 0;
    const uint16_t uid_qslot_ = 0;

    mutable std::mutex route_mu_;
    std::shared_ptr<RcRouteInstance> active_rc_;
    std::weak_ptr<RcRouteInstance> last_retired_rc_;
    std::atomic<TransportTier> active_tier_{TransportTier::kNone};
    PathId active_path_{};
    std::atomic<uint64_t> path_epoch_{0};
    std::atomic<uint64_t> remote_fenced_epoch_{0};
    uint64_t pending_open_epoch_ = 0;

    std::atomic<TransportPolicy> policy_{TransportPolicy::kAuto};
    std::atomic<bool> blind_retransmit_{false};
    std::atomic<FaaMode> default_faa_mode_{FaaMode::kCasExactlyOnce};
    std::atomic<FaaMode> chain_faa_mode_{FaaMode::kBlindRetransmit};
    std::atomic<bool> recovery_telemetry_{false};
    std::atomic<bool> onesided_witness_{false};
    std::atomic<bool> cas_fast_path_{true};
    std::atomic<uint64_t> faa_hint_key_{~0ULL};
    std::atomic<uint64_t> faa_hint_val_{0};
    std::atomic<uint8_t> test_faa_fault_{0};

    std::unique_ptr<AsyncChainState> chain_state_;

    // Quiesce barrier for safe non-disruptive rebalance / upgrade.
    std::mutex gate_mu_;
    std::condition_variable gate_cv_;
    bool switching_ = false;
    uint32_t inflight_ops_ = 0;

    // Serializes failover / recovery on this queue.
    std::mutex recovery_mu_;

    // Outbound tracker & per-NIC registered bounce buffer for unregistered / atomic ops.
    InflightTracker outbound_tracker_;
    uint8_t* bounce_buf_ = nullptr;
    size_t bounce_size_ = 64u * 1024u;
    std::vector<ibv_mr*> bounce_mrs_;
    std::mutex bounce_mu_;

    // Remote completion log metadata (populated during kQpOpenReq / kQpOpenResp).
    uint64_t remote_log_addr_ = 0;
    std::vector<uint32_t> remote_log_rkeys_;

    // Symmetric Inbound Completion Log (registered across ALL local PDs + exposed to TcpBond).
    std::vector<CompletionLogSlot> inbound_log_;
    std::vector<ibv_mr*> inbound_log_mrs_;
    std::vector<uint32_t> inbound_log_rkeys_;

    std::atomic<bool> closed_{false};

    std::atomic<uint64_t> stat_ops_rdma_rc_{0};
    std::atomic<uint64_t> stat_ops_rdma_dc_{0};
    std::atomic<uint64_t> stat_ops_tcp_{0};
    std::atomic<uint64_t> stat_failovers_{0};
    std::atomic<uint64_t> stat_rebalances_{0};
    std::atomic<uint64_t> stat_pre_failure_retransmits_{0};
    std::atomic<uint64_t> stat_post_failure_skipped_{0};
};

// Top-level Bilateral Multi-NIC Peer-to-Peer Runtime Node.
class Node {
public:
    using IncomingQueueCallback = std::function<void(std::shared_ptr<LogicalQueue>)>;

    static Status Create(const NodeConfig& cfg, std::unique_ptr<Node>* out);
    ~Node();

    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

    NodeId node_id() const { return config_.node_id; }
    size_t LocalNicCount() const { return local_nics_.size(); }
    uint32_t ImmCqShardsPerNic() const { return imm_workers_enabled_ ? imm_shards_per_nic_ : 0u; }
    bool DcBridgeActive() const { return dc_plugin_ != nullptr; }
    std::vector<uint16_t> ControlBoundPorts() const;
    void UseEphemeralControlPorts();
    std::shared_ptr<ServerRegionTable> TcpRegions() const { return tcp_regions_; }

    // Register / unregister local memory across ALL local RDMA PDs and TcpBond RMA table.
    Status RegisterMemory(void* ptr, size_t size, MemRegion* out, RegId requested_id = 0);
    Status UnregisterMemory(const MemRegion& mr);

    // Start OOB TcpBond ControlMux, NicMonitor, shared ImmCqWorkers, and Probe/Rebalance worker.
    Status Start();
    void Stop();

    // Connect to a peer via a single Seed IP:port (auto-discovers all peer NICs & MR rkeys).
    Status ConnectPeer(const std::string& seed_ip, uint16_t seed_port, NodeId* peer_id_out);

    // Open a symmetric bidirectional fault-tolerant LogicalQueue to `peer_id`.
    Status OpenQueue(NodeId peer_id,
                     std::shared_ptr<LogicalQueue>* out,
                     QueueId explicit_queue_id = 0);

    // Open `count` symmetric LogicalQueues to `peer_id` using batched 1-RTT OOB `kQpOpenReq`.
    Status OpenQueueBatch(NodeId peer_id,
                          size_t count,
                          std::vector<std::shared_ptr<LogicalQueue>>* out,
                          QueueId explicit_base_queue_id = 0);

    // Look up an already opened queue (e.g., opened by the remote peer).
    std::shared_ptr<LogicalQueue> GetQueue(NodeId peer_id, QueueId queue_id) const;

    void SetIncomingQueueCallback(IncomingQueueCallback cb);
    void SetFailoverCallback(FailoverCallback cb);
    void SetRoutingPolicy(RoutingPolicy policy);

    // Diagnostics: inspect remote NIC state view as currently perceived by this node.
    std::vector<NicDesc> GetPeerNicView(NodeId peer_id) const;

    // Look up peer's synchronized memory region metadata (region_id == 0 returns default region).
    bool LookupPeerRegion(NodeId peer_id, RegId region_id, RemoteRegion* out) const;

    // Resolve a raw remote virtual address `[remote_addr, remote_addr + length)` into
    // `(region_id, offset)` using the peer's synchronized MR table (used by zQP compat layer).
    bool ResolveRemoteAddress(NodeId peer_id,
                              uintptr_t remote_addr,
                              size_t length,
                              RegId* region_id_out,
                              uint64_t* offset_out) const;

    // Query the base virtual address and first rkey of the peer's lowest-ID registered MR.
    bool GetPeerDefaultRegion(NodeId peer_id, uint64_t* base_addr_out, uint32_t* rkey0_out) const;

    // Manually run one health-probe & rebalance cycle for `peer_id` (useful for deterministic tests).
    bool RunProbeCycleForPeer(NodeId peer_id);

private:
    friend class LogicalQueue;
    friend class PeerSession;

    struct LocalMrRecord {
        RegId region_id = 0;
        uint8_t* addr = nullptr;
        size_t size = 0;
        std::vector<ibv_mr*> mrs;
        std::vector<uint32_t> lkeys;
        std::vector<uint32_t> rkeys;
    };

    static constexpr size_t kImmRouteSlotCap = 4096;  // power of 2

    struct alignas(64) ImmRouteSlot {
        std::atomic<uint64_t> route_id{0};
        const LogicalQueue* owner_q = nullptr;
        CompletionLogSlot* inbound_log = nullptr;
        uint32_t inbound_log_cap = 0;
        uint32_t pending_repost = 0;
        ibv_qp* qp = nullptr;
        std::atomic<bool>* fenced = nullptr;
        uint16_t nic_idx = 0;
        uint16_t shard_idx = 0;
        uint32_t pad_ = 0;
    };
    static_assert(sizeof(ImmRouteSlot) == 64, "ImmRouteSlot must occupy exactly one 64B cache line");

    struct alignas(64) ImmCqShard {
        size_t nic_idx = 0;
        uint32_t shard_idx = 0;
        ibv_cq_ex* rcq_ex = nullptr;
        ibv_cq* rcq = nullptr;
        FastSpinLock poll_mu;
        std::atomic<uint32_t> active_routes{0};
        std::atomic<uint32_t> rr_seq{0};
    };

    struct LoopbackAtomicEngine {
        uint64_t nic_epoch = 0;
        ibv_cq* cq = nullptr;
        ibv_qp* qp = nullptr;
        uint64_t* bounce_u64 = nullptr;
        ibv_mr* bounce_mr = nullptr;
    };

    explicit Node(NodeConfig cfg);

    uint16_t AcquireQueueUidSlot();
    void ReleaseQueueUidSlot(uint16_t slot);
    void DestroyLoopbackAtomicsLocked();
    int SelectHealthyLoopbackNicLocked() const;
    bool EnsureLoopbackQpLocked(size_t nic_idx, const NicDesc& ldesc);
    Status ExecuteLoopbackCasLocked(size_t nic_idx,
                                    RegId region_id,
                                    uint64_t offset,
                                    uint64_t expected,
                                    uint64_t desired,
                                    uint64_t* old_out);
    Status ExecuteLoopbackFaaLocked(size_t nic_idx,
                                    RegId region_id,
                                    uint64_t offset,
                                    uint64_t add_val,
                                    uint64_t* old_out);
    void HardFenceAllPeerRcQueues();

    uint32_t SelectImmShard(size_t nic_idx, QueueId qid) noexcept;
    uint64_t RegisterImmRoute(const std::shared_ptr<LogicalQueue>& q,
                              const std::shared_ptr<LogicalQueue::RcRouteInstance>& inst);
    void UnregisterImmRoute(uint64_t route_id);
    void DetachQueueFromImmRoutes(const LogicalQueue* q);
    int DrainImmShardOnce(size_t nic_idx, uint32_t shard_idx);
    int DrainImmCqOnce(size_t nic_idx);
    void DrainImmCqBounded(size_t nic_idx);
    void DrainAllImmCqs();
    bool IsLocalNicUp(int16_t nic_id) const;
    void ImmCqWorkerLoop(size_t nic_idx, uint32_t shard_idx);

    bool ShouldUseDcBridge(size_t affected_queues) const;
    bool EnsurePeerDcPath(const std::shared_ptr<PeerSession>& peer, PathId path);
    void SyncPeerDcPaths(const std::shared_ptr<PeerSession>& peer);
    void RebuildDcQueuesInBatches(const std::shared_ptr<PeerSession>& peer,
                                  std::vector<std::shared_ptr<LogicalQueue>> queues,
                                  const std::string& reason);

    bool FindLocalMrForBuf(const void* buf, size_t len, NicId nic_id, uint32_t* lkey_out) const;
    bool LookupLocalMrRecord(const void* buf, size_t len, LocalMrRecord* out) const;
    bool LookupLocalMrById(RegId region_id, LocalMrRecord* out) const;
    std::vector<MrDesc> SnapshotLocalMrDescs() const;
    std::vector<NicDesc> SnapshotLocalNicDescs() const;

    std::shared_ptr<PeerSession> GetOrCreatePeerSession(NodeId peer_id);
    std::shared_ptr<PeerSession> FindPeerSession(NodeId peer_id) const;

    // Event handlers
    void OnLocalNicEvent(const NicMonitorEvent& ev);
    void OnControlMessage(const ControlMessage& msg);
    void OnPeerConnected(const PeerSnapshot& snap);

    void HandleRemoteNicEvent(const NicEventMsg& ev);
    void HandleQpOpenReq(NodeId src_node, uint64_t corr_id, const QpOpenBatchReq& req);
    void HandleQpReadyAck(NodeId src_node, const QpReadyAckMsg& ack);
    void HandleQpFence(NodeId src_node, uint64_t corr_id, const QpFenceMsg& msg);
    void HandleQpFenceBatch(NodeId src_node, uint64_t corr_id, const QpFenceBatchMsg& msg);
    void HandleMrSync(NodeId src_node, const MrSyncMsg& msg);
    void HandleTcpRmaRequest(const ControlMessage& msg);

    // Core bilateral switch & OOB QP builder
    Status SwitchAffectedQueues(const std::shared_ptr<PeerSession>& peer,
                                int16_t broken_local_nic,
                                int16_t broken_remote_nic,
                                const std::string& reason);

    Status SwitchSingleQueue(const std::shared_ptr<LogicalQueue>& q,
                             uint64_t expected_epoch,
                             const std::string& reason,
                             bool fence_remote_explicitly);

    void FenceRemoteQueueEpoch(NodeId peer_node_id, QueueId queue_id, uint64_t old_epoch);
    void FenceRemoteQueuesBatch(
        NodeId peer_node_id,
        const std::vector<std::pair<std::shared_ptr<LogicalQueue>, uint64_t>>& targets);

    Status OpenRcBatchOnPath(const std::shared_ptr<PeerSession>& peer,
                             const std::vector<std::shared_ptr<LogicalQueue>>& queues,
                             const std::vector<PathId>& target_paths,
                             const std::vector<uint64_t>& new_epochs,
                             const std::string& reason,
                             bool is_rebalance,
                             uint64_t start_us_override = 0);

    void ProbeAndRebalanceLoop();
    bool ProbeAndRebalancePeerOnce(const std::shared_ptr<PeerSession>& peer,
                                   const std::vector<NicDesc>& local_descs,
                                   const RoutingPolicy& pol);
    bool ProbePathOnce(const std::shared_ptr<PeerSession>& peer, NicId local_nic, NicId remote_nic);
    void AsyncSwitchLoop();
    void EnqueueAsyncTask(std::function<void()> task);
    void QpReqWorkerLoop();
    void RcReaperLoop();
    void RetireRcRouteAsync(std::shared_ptr<LogicalQueue::RcRouteInstance> inst);
    void EmitFailoverEvent(const FailoverEvent& ev);

    NodeConfig config_;
    std::vector<LocalDeviceHandle> local_nics_;
    std::shared_ptr<DcBridgePlugin> dc_plugin_;

    // Per-NIC sharded inbound IMM receive CQs (`queue_id -> shard_idx` across `imm_shards_per_nic_`
    // shards) + dedicated NUMA/physical-core-disjoint worker threads.
    // Cache-line-aligned `ImmRouteSlot` + single-threaded `ibv_cq_ex` enable lock-free/zero-copy
    // CQE demux across multiple cores without shared CQ spinlock contention or false sharing.
    uint32_t imm_shards_per_nic_ = 4;
    bool imm_workers_enabled_ = true;
    std::vector<std::vector<std::unique_ptr<ImmCqShard>>> imm_shards_;
    std::vector<std::thread> imm_workers_;
    mutable std::mutex imm_routes_mu_;
    uint64_t next_imm_gen_ = 1;
    size_t next_imm_slot_hint_ = 1;
    std::array<ImmRouteSlot, kImmRouteSlotCap> imm_route_slots_{};

    // Serializes responder-side atomics (`kTcpRmaCas` / `kTcpRmaFaa`) and HCA loopback QPs.
    std::mutex tcp_atomic_mu_;
    std::vector<LoopbackAtomicEngine> loopback_atomics_;

    // Bijective 14-bit queue slot allocator (0..16,383) for collision-free MakeCasUid.
    std::mutex uid_slot_mu_;
    std::array<uint64_t, kMaxCasUidQueueSlots / 64> uid_slot_bitmap_{};
    uint16_t uid_slot_cursor_ = 0;

    mutable std::mutex mr_mu_;
    uint32_t next_region_id_ = 1;
    std::unordered_map<RegId, LocalMrRecord> local_mrs_;
    std::shared_ptr<ServerRegionTable> tcp_regions_;

    mutable std::mutex policy_mu_;
    RoutingPolicy routing_policy_;

    std::unique_ptr<ControlMux> ctrl_mux_;
    std::unique_ptr<NicMonitor> nic_monitor_;

    mutable std::mutex peers_mu_;
    std::unordered_map<NodeId, std::shared_ptr<PeerSession>> peers_;

    std::atomic<uint64_t> next_queue_seq_{1};

    mutable std::mutex cb_mu_;
    IncomingQueueCallback incoming_queue_cb_;
    FailoverCallback failover_cb_;

    std::atomic<bool> running_{false};
    std::thread probe_thread_;
    std::mutex probe_sleep_mu_;
    std::condition_variable probe_sleep_cv_;

    std::thread async_switch_thread_;
    std::mutex async_mu_;
    std::condition_variable async_cv_;
    std::deque<std::function<void()>> async_tasks_;

    std::thread qp_req_thread_;
    std::mutex qp_req_mu_;
    std::condition_variable qp_req_cv_;
    std::deque<std::function<void()>> qp_req_tasks_;

    std::atomic<bool> reaper_stop_{false};
    std::thread rc_reaper_thread_;
    std::mutex reaper_mu_;
    std::condition_variable reaper_cv_;
    std::deque<std::shared_ptr<LogicalQueue::RcRouteInstance>> rc_reap_queue_;
};

}  // namespace core
}  // namespace raid
