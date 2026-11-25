#pragma once

#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "raid/core/node.h"

namespace raid {
namespace core {

class PeerSession {
public:
    PeerSession(NodeId peer_id, size_t local_nic_count, HealthConfig health_cfg)
        : peer_node_id(peer_id),
          local_nic_count_(local_nic_count),
          health_cfg_(health_cfg) {}

    ~PeerSession() { DestroyProbeResources(); }

    NodeId peer_node_id = 0;

    mutable std::mutex mu;
    std::vector<NicDesc> remote_nics;
    std::unordered_map<RegId, MrDesc> remote_mrs;

    // 2D PathHealthMonitor[local_nic][remote_nic]
    std::vector<std::vector<std::unique_ptr<PathHealthMonitor>>> path_health;

    // Lightweight per-path Probe RC QPs (created lazily during recovery probing).
    struct ProbeQpEntry {
        uint64_t local_epoch = 0;
        uint64_t remote_epoch = 0;
        ibv_cq* cq = nullptr;
        ibv_qp* qp = nullptr;
    };
    std::vector<std::vector<ProbeQpEntry>> probe_qps;

    // Active LogicalQueues keyed by QueueId.
    std::unordered_map<QueueId, std::shared_ptr<LogicalQueue>> queues;

    // Batch-switch coordination so concurrent data-path threads coalesce onto a single
    // batched OOB kQpOpenReq instead of issuing N individual RPCs.
    std::mutex switch_mu;
    std::condition_variable switch_cv;
    std::atomic<uint32_t> batch_switch_inflight{0};
    std::atomic<uint64_t> probes_sent{0};
    std::atomic<uint64_t> probes_succeeded{0};
    std::atomic<uint64_t> probes_failed{0};

    void UpdateRemoteTopologyLocked(const std::vector<NicDesc>& nics,
                                    const std::vector<MrDesc>& mrs) {
        for (const auto& nd : nics) {
            ApplyRemoteNicDescLocked(nd);
        }
        for (const auto& mr : mrs) {
            remote_mrs[mr.region_id] = mr;
        }
        EnsureMatricesLocked();
    }

    // Returns true if this update accepted a fresh state/epoch change.
    bool ApplyRemoteNicDescLocked(const NicDesc& nd) {
        const bool existed = (nd.nic_id < remote_nics.size());
        if (!existed) {
            NicDesc uninit{};
            uninit.epoch = 0;
            uninit.state = NicState::kDown;
            remote_nics.resize(static_cast<size_t>(nd.nic_id) + 1, uninit);
        }
        auto& cur = remote_nics[nd.nic_id];
        if (cur.epoch != 0 && nd.epoch < cur.epoch) {
            return false;  // Reject stale out-of-order event (Monotonic Epoch Invariant).
        }
        const NicState prev = cur.state;
        const uint64_t prev_epoch = cur.epoch;
        cur = nd;
        EnsureMatricesLocked();

        if (existed && prev_epoch != 0 && prev != nd.state) {
            for (size_t li = 0; li < path_health.size(); ++li) {
                if (nd.nic_id < path_health[li].size() && path_health[li][nd.nic_id]) {
                    // Place into Cooldown/Probing so recovered NIC must pass probes before rebalance.
                    path_health[li][nd.nic_id]->TripImmediately();
                }
                if (nd.nic_id < probe_qps[li].size()) {
                    DestroyOneProbeQp(&probe_qps[li][nd.nic_id]);
                }
            }
        }
        return (prev_epoch == 0) || (prev != nd.state) || (prev_epoch != nd.epoch);
    }

    void EnsureMatricesLocked() {
        if (path_health.size() < local_nic_count_) {
            path_health.resize(local_nic_count_);
        }
        if (probe_qps.size() < local_nic_count_) {
            probe_qps.resize(local_nic_count_);
        }
        const size_t rcount = remote_nics.size();
        for (size_t i = 0; i < local_nic_count_; ++i) {
            while (path_health[i].size() < rcount) {
                path_health[i].push_back(std::make_unique<PathHealthMonitor>(health_cfg_));
            }
            if (probe_qps[i].size() < rcount) {
                probe_qps[i].resize(rcount);
            }
        }
    }

    bool LookupRemoteMrLocked(RegId region_id, MrDesc* out) const {
        if (remote_mrs.empty()) {
            return false;
        }
        if (region_id == 0) {
            const MrDesc* best = nullptr;
            for (const auto& kv : remote_mrs) {
                if (best == nullptr || kv.first < best->region_id) {
                    best = &kv.second;
                }
            }
            if (best != nullptr) {
                *out = *best;
                return true;
            }
            return false;
        }
        auto it = remote_mrs.find(region_id);
        if (it == remote_mrs.end()) {
            return false;
        }
        *out = it->second;
        return true;
    }

    static void DestroyOneProbeQp(ProbeQpEntry* e) {
        if (e == nullptr) return;
        if (e->qp != nullptr) {
            (void)FenceQpToError(e->qp);
            ibv_destroy_qp(e->qp);
            e->qp = nullptr;
        }
        if (e->cq != nullptr) {
            ibv_destroy_cq(e->cq);
            e->cq = nullptr;
        }
        e->local_epoch = 0;
        e->remote_epoch = 0;
    }

    void DestroyProbeResources() {
        std::lock_guard<std::mutex> lock(mu);
        for (auto& row : probe_qps) {
            for (auto& e : row) {
                DestroyOneProbeQp(&e);
            }
        }
        probe_qps.clear();
    }

private:
    size_t local_nic_count_ = 0;
    HealthConfig health_cfg_;
};

}  // namespace core
}  // namespace raid
