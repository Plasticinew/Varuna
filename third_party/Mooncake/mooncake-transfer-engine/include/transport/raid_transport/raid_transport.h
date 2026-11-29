// Copyright 2026 R-AID / Mooncake Integration
//
// Licensed under the Apache License, Version 2.0 (the "License");

#ifndef RAID_MOONCAKE_TRANSPORT_H_
#define RAID_MOONCAKE_TRANSPORT_H_

#include <infiniband/verbs.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "raid/core/node.h"
#include "topology.h"
#include "transfer_metadata.h"
#include "transport/transport.h"

namespace mooncake {

// Mooncake Transport backend powered by R-AID's bilateral zero-rdma_cm
// `raid::core::Node` + `LogicalQueue` runtime.
//
// Provides:
//   1. Multi-NIC RoCEv2 line-rate KV-block READ/WRITE over hardware RC QPs,
//   2. Millisecond bilateral NIC failover via shared mlx5 DCQP bridge + OOB
//      control mesh (`TcpBond`),
//   3. Completion-witnessed selective slice replay (skipping Post-Failure
//      slices to eliminate recovery bandwidth waste and stale KV overwrites),
//   4. Hardware-witnessed Exactly-Once `submitTransferWithNotify` delivery
//      across NIC/QP failures (eliminating Mooncake's uncertain-notify loss).
class RaidTransport : public Transport {
   public:
    struct StatsSnapshot {
        uint64_t ops_rdma_rc = 0;
        uint64_t ops_rdma_dc = 0;
        uint64_t ops_tcp = 0;
        uint64_t failovers = 0;
        uint64_t rebalances = 0;
        uint64_t pre_failure_retransmits = 0;
        uint64_t post_failure_skipped = 0;
    };

    RaidTransport();
    ~RaidTransport() override;

    Status submitTransfer(BatchID batch_id,
                          const std::vector<TransferRequest>& entries) override;

    Status submitTransferTask(
        const std::vector<TransferTask*>& task_list) override;

    Status getTransferStatus(BatchID batch_id, size_t task_id,
                             TransferStatus& status) override;

    // Witnessed Exactly-Once remote notification for `submitTransferWithNotify`.
    int sendRaidNotify(const std::string& peer_server_name,
                       const TransferMetadata::NotifyDesc& notify);

    // Diagnostic / ablation controls for evaluation benchmarks.
    StatsSnapshot collectStats() const;
    void setBlindRetransmit(bool enabled);
    void injectRcErrorForTest();

   protected:
    int install(std::string& local_server_name,
                std::shared_ptr<TransferMetadata> meta,
                std::shared_ptr<Topology> topo) override;

    int registerLocalMemory(void* addr, size_t length,
                            const std::string& location, bool remote_accessible,
                            bool update_metadata = true) override;

    int unregisterLocalMemory(void* addr,
                              bool update_metadata = true) override;

    int registerLocalMemoryBatch(const std::vector<BufferEntry>& buffer_list,
                                 const std::string& location) override;

    int unregisterLocalMemoryBatch(
        const std::vector<void*>& addr_list) override;

    const char* getName() const override { return "raid"; }

   private:
    static constexpr size_t kLanesPerPeer = 4;
    static constexpr size_t kMaxChainSlices = 16;
    static constexpr size_t kInflightCap = 2048;  // power of 2
    // Partitioned per-sender notification ring:
    //   slot 0: atomic sender-bucket allocator (`sender_uid` field at offset 0)
    //   slots [1 + bucket * kNotifySlotsPerSender ..]: disjoint ring per sender
    static constexpr size_t kNotifyMaxSenders = 64;
    static constexpr size_t kNotifySlotsPerSender = 128;
    static constexpr size_t kNotifyRingSlots =
        1 + kNotifyMaxSenders * kNotifySlotsPerSender;
    static constexpr raid::core::RegId kNotifyRegionId = 900;
    static constexpr uint64_t kNotifyMagicBase = 0x524149444E544659ULL;

    struct alignas(64) NotifyWireSlot {
        uint64_t sender_uid = 0;
        uint32_t name_len = 0;
        uint32_t msg_len = 0;
        char name[64]{};
        char msg[160]{};
        // Placed in the final 8 bytes of the 256B RDMA WRITE so PCIe/IBTA
        // ascending-address write ordering guarantees payload visibility once
        // `commit_magic` is observed!
        uint64_t commit_magic = 0;
    };
    static_assert(sizeof(NotifyWireSlot) == 256, "NotifyWireSlot must be 256B");

    struct InflightSpan {
        std::array<Slice*, kMaxChainSlices> slices{};
        uint8_t count = 0;
    };

    struct QueueLane {
        std::mutex mu;
        std::shared_ptr<raid::core::LogicalQueue> q;
        uint64_t next_wr_id = 1;
        size_t inflight_count = 0;
        std::array<InflightSpan, kInflightCap> inflight_spans{};
    };

    struct PeerChannelSet {
        raid::core::NodeId peer_node_id = 0;
        std::string peer_name;
        std::array<std::unique_ptr<QueueLane>, kLanesPerPeer> lanes;
        std::mutex notify_mu;
        std::shared_ptr<raid::core::LogicalQueue> notify_q;
        uint64_t notify_bucket = UINT64_MAX;
        uint64_t next_notify_seq = 1;
    };

    std::shared_ptr<PeerChannelSet> getOrConnectPeer(
        SegmentID target_id, const std::shared_ptr<SegmentDesc>& target_desc);
    std::shared_ptr<PeerChannelSet> getOrConnectPeerByName(
        const std::string& peer_server_name);

    int drainLaneLocked(QueueLane* lane);
    void pollAllActiveLanes();
    void notifyPollLoop();
    int allocateLocalSegmentID(const std::string& raid_host, int raid_port);

    std::shared_ptr<Topology> local_topology_;
    std::unique_ptr<raid::core::Node> raid_node_;
    raid::core::NodeId local_node_id_ = 0;

    NotifyWireSlot* notify_ring_ = nullptr;
    NotifyWireSlot* notify_tx_staging_ = nullptr;
    raid::MemRegion notify_ring_mr_{};
    raid::MemRegion notify_tx_mr_{};
    std::atomic<bool> notify_running_{false};
    std::thread notify_thread_;

    mutable std::mutex mr_mu_;
    std::unordered_map<uintptr_t, raid::MemRegion> registered_mrs_;

    mutable std::mutex peers_mu_;
    std::unordered_map<SegmentID, std::shared_ptr<PeerChannelSet>> peers_by_sid_;
    std::unordered_map<std::string, std::shared_ptr<PeerChannelSet>>
        peers_by_name_;

    std::atomic<bool> blind_retransmit_{false};
    std::atomic<uint64_t> rr_lane_cursor_{0};
};

}  // namespace mooncake

#endif  // RAID_MOONCAKE_TRANSPORT_H_
