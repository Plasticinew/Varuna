#pragma once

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
#include <vector>

#include "raid/completion_log.h"
#include "raid/health_monitor.h"
#include "raid/status.h"
#include "raid/transport.h"
#include "raid/types.h"

namespace raid {

namespace core {
class Node;
class LogicalQueue;
}  // namespace core

// Fault-tolerant, transport-agnostic RMA channel.
//
// Supports two seamless execution modes under one unified API:
//   1. Native Bilateral Core Mode (`core::LogicalQueue`): zero-rdma_cm multi-NIC Pure-Verbs RC
//      with optional pluggable DCQP bridging (`DcBridgePlugin`), multi-subflow `TcpBond` L2
//      fallback, bilateral `< 1 ms` NIC fault push, and Quiesce Barrier Sticky auto-upgrade.
//   2. Pluggable `TransportBackend` Mode: standalone TCP-only client/server channels and
//      deterministic fault-injecting unit tests.
class Channel {
public:
    struct SwitchSink {
        std::atomic<TransportKind> active_transport{TransportKind::kNone};
        mutable std::mutex cb_mu;
        SwitchCallback switch_cb;

        void Invoke(const TransportSwitchEvent& ev) {
            active_transport.store(ev.to, std::memory_order_release);
            SwitchCallback cb;
            {
                std::lock_guard<std::mutex> lock(cb_mu);
                cb = switch_cb;
            }
            if (cb) {
                cb(ev);
            }
        }
    };

    Channel(uint64_t channel_id,
            std::unique_ptr<TransportBackend> rdma_backend,
            std::unique_ptr<TransportBackend> tcp_backend,
            TransportPolicy policy,
            HealthConfig health_cfg,
            SwitchCallback switch_cb = nullptr,
            PathHealthMonitor::ClockFn clock_fn = []() {
                return PathHealthMonitor::Clock::now();
            });

    Channel(uint64_t channel_id,
            core::Node* core_node,
            std::shared_ptr<core::LogicalQueue> core_queue,
            TransportPolicy policy,
            HealthConfig health_cfg,
            SwitchCallback switch_cb = nullptr,
            std::function<void(uint64_t)> on_close = nullptr);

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

    // One-sided Fetch-And-Add supporting two fault-recovery modes:
    //   1) FaaMode::kBlindRetransmit (OpSemantics::kIdempotent):
    //      1-RTT native hardware FETCH_AND_ADD; blindly replayed on failover.
    //   2) FaaMode::kCasExactlyOnce (OpSemantics::kExactlyOnce, default):
    //      One-sided 2-phase UID-CAS + witness log; strictly never double-applied on failover.
    Status FetchAndAdd(uint64_t* old_val, uint64_t remote_offset,
                       uint64_t add_val, uint32_t region_id = 0);
    Status FetchAndAdd(uint64_t* old_val, uint64_t remote_offset,
                       uint64_t add_val, uint32_t region_id,
                       OpSemantics semantics);
    Status FetchAndAdd(uint64_t* old_val, uint64_t remote_offset,
                       uint64_t add_val, OpSemantics semantics,
                       uint32_t region_id = 0);
    Status FetchAndAdd(uint64_t* old_val, uint64_t remote_offset,
                       uint64_t add_val, FaaMode mode,
                       uint32_t region_id = 0);
    Status FetchAndAddBlind(uint64_t* old_val, uint64_t remote_offset,
                            uint64_t add_val, uint32_t region_id = 0) {
        return FetchAndAdd(old_val, remote_offset, add_val, FaaMode::kBlindRetransmit, region_id);
    }
    Status FetchAndAddCas(uint64_t* old_val, uint64_t remote_offset,
                          uint64_t add_val, uint32_t region_id = 0) {
        return FetchAndAdd(old_val, remote_offset, add_val, FaaMode::kCasExactlyOnce, region_id);
    }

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
    bool CurrentRdmaPath(int16_t* local_nic_out, int16_t* remote_nic_out) const;
    TransportPolicy Policy() const;
    Status SetPolicy(TransportPolicy policy);
    void SetBlindRetransmit(bool enabled);
    void SetFaaMode(FaaMode mode);
    FaaMode GetFaaMode() const { return faa_mode_.load(std::memory_order_acquire); }
    void SetSwitchCallback(SwitchCallback cb);
    ChannelStats GetStats() const;

    // Manually trigger one health probe / upgrade check (useful for deterministic tests).
    bool RunProbeCycleOnce();

    std::shared_ptr<core::LogicalQueue> CoreQueue() const { return core_queue_; }
    std::shared_ptr<SwitchSink> GetSwitchSink() const { return switch_sink_; }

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
    core::Node* core_node_ = nullptr;
    std::shared_ptr<core::LogicalQueue> core_queue_;
    std::function<void(uint64_t)> on_close_;

    std::unique_ptr<TransportBackend> rdma_backend_;
    std::unique_ptr<TransportBackend> tcp_backend_;

    HealthConfig health_cfg_;
    PathHealthMonitor rdma_health_;
    InflightTracker inflight_tracker_;

    std::atomic<TransportPolicy> policy_;
    std::atomic<bool> blind_retransmit_{false};
    std::atomic<FaaMode> faa_mode_{FaaMode::kCasExactlyOnce};
    std::shared_ptr<SwitchSink> switch_sink_;
    std::atomic<uint64_t> epoch_{1};

    // Quiesce barrier synchronization for standalone TransportBackend mode.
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
