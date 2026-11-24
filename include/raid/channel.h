#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "raid/completion_log.h"
#include "raid/health_monitor.h"
#include "raid/status.h"
#include "raid/transport.h"
#include "raid/types.h"

namespace raid {

// Fault-tolerant, transport-agnostic RMA channel.
//
// Automatically manages:
//   - Tiered downgrade: RDMA (RC / DC) -> TCP when RDMA fails or degrades.
//   - R-AID failure-type-aware recovery: fetches responder completion log via the
//     surviving transport (even TCP!) to separate pre-failure vs post-failure ops,
//     guaranteeing Exactly-Once semantics for non-idempotent writes and atomics.
//   - Background probing + Quiesce Barrier upgrade: safely drains all in-flight TCP
//     operations and advances the channel epoch before switching traffic back to RDMA.
class Channel {
public:
    Channel(uint64_t channel_id,
            std::unique_ptr<TransportBackend> rdma_backend,
            std::unique_ptr<TransportBackend> tcp_backend,
            TransportPolicy policy,
            HealthConfig health_cfg,
            SwitchCallback switch_cb = nullptr,
            PathHealthMonitor::ClockFn clock_fn = []() {
                return PathHealthMonitor::Clock::now();
            });

    ~Channel();

    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;

    // Establish initial transport connections and start background upgrade monitor.
    Status Connect();
    void Close();

    // Query remote memory region metadata (region_id == 0 fetches the default region).
    Status GetRemoteRegion(uint32_t region_id, RemoteRegion* out);

    // ==================== Synchronous User-Friendly API ====================
    Status Read(void* local_buf, uint64_t remote_offset, uint32_t length,
                uint32_t region_id = 0);

    Status Write(const void* local_buf, uint64_t remote_offset, uint32_t length,
                 OpSemantics semantics = OpSemantics::kExactlyOnce,
                 uint32_t region_id = 0);

    Status CompareAndSwap(uint64_t* old_val, uint64_t remote_offset,
                          uint64_t expected, uint64_t desired,
                          uint32_t region_id = 0);

    Status FetchAndAdd(uint64_t* old_val, uint64_t remote_offset,
                       uint64_t add_val, uint32_t region_id = 0);

    // ==================== Zero-Alloc Async / Batch API ====================
    Status Submit(const OpDesc& op);
    Status SubmitBatch(const OpDesc* ops, size_t count);

    // Non-blocking poll (ideal for coroutine schedulers such as Motor).
    int Poll(Completion* out, int max_entries);

    // Wait for a specific user_tag completion (timeout_ms < 0 means wait forever).
    Status Wait(uint64_t user_tag, Completion* out = nullptr, int timeout_ms = -1);

    // ==================== Control & Observability ====================
    uint64_t channel_id() const { return channel_id_; }
    TransportKind CurrentTransport() const;
    TransportPolicy Policy() const;
    Status SetPolicy(TransportPolicy policy);
    void SetBlindRetransmit(bool enabled);
    void SetSwitchCallback(SwitchCallback cb);
    ChannelStats GetStats() const;

    // Manually trigger one health probe / upgrade check (useful for deterministic tests).
    bool RunProbeCycleOnce();

private:
    Status ExecuteOpInternal(const OpDesc& op,
                             TransportKind* executed_on_out,
                             uint64_t* atomic_old_out);

    TransportBackend* SelectBackend(TransportKind kind) const;
    Status HandleTransportFailure(const OpDesc& failed_op,
                                  uint16_t slot,
                                  uint16_t timestamp,
                                  TransportKind failed_kind,
                                  const Status& err,
                                  TransportKind* recovered_on_out,
                                  uint64_t* atomic_old_out);

    // Drain in-flight operations on current transport, increment epoch, and switch cleanly.
    bool SwitchTransportWithQuiesce(TransportKind target, const std::string& reason);
    void EmitSwitchEvent(TransportKind from, TransportKind to, uint64_t epoch,
                         const std::string& reason);

    void ProbeLoop();
    void RecordOpStat(TransportKind kind);

    // Scoped gate that prevents upgrades from switching while operations are in flight
    // on the current transport (Quiesce Barrier).
    class InflightGate {
    public:
        explicit InflightGate(Channel* ch);
        ~InflightGate();
    private:
        Channel* ch_;
    };

    const uint64_t channel_id_;
    std::unique_ptr<TransportBackend> rdma_backend_;
    std::unique_ptr<TransportBackend> tcp_backend_;

    HealthConfig health_cfg_;
    PathHealthMonitor rdma_health_;
    InflightTracker inflight_tracker_;

    std::atomic<TransportPolicy> policy_;
    std::atomic<bool> blind_retransmit_{false};
    std::atomic<TransportKind> active_transport_{TransportKind::kNone};
    std::atomic<uint64_t> epoch_{1};

    // Quiesce barrier synchronization for safe TCP -> RDMA upgrade.
    mutable std::mutex gate_mu_;
    std::condition_variable gate_cv_;
    bool switching_ = false;
    uint32_t inflight_ops_ = 0;

    // Recovery serialization (at most one recovery/downgrade at a time per channel).
    std::mutex recovery_mu_;

    // Async completion queue.
    mutable std::mutex cq_mu_;
    std::condition_variable cq_cv_;
    std::deque<Completion> completions_;

    // Callback & stats.
    mutable std::mutex cb_mu_;
    SwitchCallback switch_cb_;

    std::atomic<uint64_t> stat_ops_rdma_rc_{0};
    std::atomic<uint64_t> stat_ops_rdma_dc_{0};
    std::atomic<uint64_t> stat_ops_tcp_{0};
    std::atomic<uint64_t> stat_downgrades_{0};
    std::atomic<uint64_t> stat_upgrades_{0};
    std::atomic<uint64_t> stat_recoveries_{0};
    std::atomic<uint64_t> stat_pre_failure_retransmits_{0};
    std::atomic<uint64_t> stat_post_failure_skipped_{0};
    std::atomic<uint64_t> stat_probes_sent_{0};
    std::atomic<uint64_t> stat_probes_succeeded_{0};
    std::atomic<uint64_t> stat_probes_failed_{0};

    std::atomic<bool> closed_{false};
    std::thread probe_thread_;
    std::mutex probe_sleep_mu_;
    std::condition_variable probe_sleep_cv_;
};

}  // namespace raid
