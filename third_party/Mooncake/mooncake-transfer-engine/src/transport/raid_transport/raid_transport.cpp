// Copyright 2026 R-AID / Mooncake Integration
//
// Licensed under the Apache License, Version 2.0 (the "License");

#include "transport/raid_transport/raid_transport.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <glog/logging.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdlib.h>

#include <algorithm>
#include <chrono>
#include <cstring>

#include "common.h"
#include "config.h"
#include "error.h"
#include "raid/completion_log.h"
#include "raid/core/dc_bridge_mlx5.h"

namespace mooncake {

namespace {

bool IsForbiddenMgmtNetdevOrIp(const std::string& eth, const std::string& ip) {
    if (eth == "enp1s0f0") return true;
    if (ip.rfind("128.110.", 0) == 0) return true;
    return false;
}

bool IsAllowedDataIp(const std::string& ip) {
    return ip.rfind("10.10.1.", 0) == 0 || ip == "127.0.0.1";
}

bool ResolveMlxNetdevAndIpv4(const std::string& mlx_name,
                             std::string* eth_out,
                             std::string* ip_out) {
    const std::string net_dir =
        "/sys/class/infiniband/" + mlx_name + "/device/net";
    DIR* dir = opendir(net_dir.c_str());
    if (!dir) return false;

    std::string eth;
    while (struct dirent* ent = readdir(dir)) {
        if (ent->d_name[0] == '.') continue;
        eth = ent->d_name;
        break;
    }
    closedir(dir);
    if (eth.empty()) return false;

    struct ifaddrs* ifaddr = nullptr;
    if (getifaddrs(&ifaddr) != 0) return false;

    std::string found_ip;
    for (struct ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (eth != ifa->ifa_name) continue;
        char buf[INET_ADDRSTRLEN]{};
        auto* sin = reinterpret_cast<struct sockaddr_in*>(ifa->ifa_addr);
        if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) != nullptr) {
            found_ip = buf;
            break;
        }
    }
    freeifaddrs(ifaddr);

    if (found_ip.empty() || IsForbiddenMgmtNetdevOrIp(eth, found_ip) ||
        !IsAllowedDataIp(found_ip)) {
        return false;
    }
    *eth_out = eth;
    *ip_out = found_ip;
    return true;
}

uint32_t DeriveUniqueNodeId(const std::string& ip, uint16_t rpc_port) {
    struct in_addr addr {};
    uint32_t host = 1;
    if (inet_pton(AF_INET, ip.c_str(), &addr) == 1) {
        host = ntohl(addr.s_addr);
    }
    uint32_t id = ((host & 0xFFFFu) << 16) ^ static_cast<uint32_t>(rpc_port);
    return id == 0 ? 1u : id;
}

}  // namespace

RaidTransport::RaidTransport() {
    const char* blind_env = std::getenv("RAID_FULL_RETRANSMIT");
    if (blind_env && blind_env[0] == '1') {
        blind_retransmit_.store(true, std::memory_order_relaxed);
    }
}

RaidTransport::~RaidTransport() {
    notify_running_.store(false, std::memory_order_release);
    if (notify_thread_.joinable()) {
        notify_thread_.join();
    }

    {
        std::lock_guard<std::mutex> plk(peers_mu_);
        peers_by_sid_.clear();
        peers_by_name_.clear();
    }

    if (raid_node_) {
        {
            std::lock_guard<std::mutex> mlk(mr_mu_);
            for (auto& kv : registered_mrs_) {
                (void)raid_node_->UnregisterMemory(kv.second);
            }
            registered_mrs_.clear();
        }
        if (notify_ring_mr_.addr != nullptr) {
            (void)raid_node_->UnregisterMemory(notify_ring_mr_);
            notify_ring_mr_ = {};
        }
        if (notify_tx_mr_.addr != nullptr) {
            (void)raid_node_->UnregisterMemory(notify_tx_mr_);
            notify_tx_mr_ = {};
        }
        raid_node_->Stop();
        raid_node_.reset();
    }

    if (notify_ring_ != nullptr) {
        free(notify_ring_);
        notify_ring_ = nullptr;
    }
    if (notify_tx_staging_ != nullptr) {
        free(notify_tx_staging_);
        notify_tx_staging_ = nullptr;
    }

    if (metadata_ && !local_server_name_.empty()) {
        metadata_->removeSegmentDesc(local_server_name_);
    }
}

int RaidTransport::install(std::string& local_server_name,
                           std::shared_ptr<TransferMetadata> meta,
                           std::shared_ptr<Topology> topo) {
    if (!meta || !topo) {
        LOG(ERROR) << "RaidTransport::install requires non-null meta and topo";
        return ERR_INVALID_ARGUMENT;
    }
    metadata_ = meta;
    local_server_name_ = local_server_name;
    local_topology_ = topo;

    raid::core::EnableMlx5DcBridgePlugin();

    raid::core::NodeConfig cfg{};
    // Disaggregated Prefill->Decode KV-cache streaming opens 4 worker QPs + 1 notify QP per
    // peer (5 <= 16) and requires sub-10ms stall continuity across link cuts, so RaidTransport
    // enables DcBridgeMode::kAlways by default (overridable via RAID_DC_MODE=auto|off|always).
    cfg.dc_bridge.mode = raid::core::DcBridgeMode::kAlways;
    cfg.dc_bridge.qp_threshold = 16;
    cfg.dc_bridge.dci_pool_size = 8;
    cfg.nic_poll_ms = 5;
    cfg.health.probe_interval_ms = 25;
    cfg.enable_tcp_fallback = true;

    if (const char* dc_env = std::getenv("RAID_DC_MODE")) {
        if (std::strcmp(dc_env, "off") == 0 || std::strcmp(dc_env, "disabled") == 0) {
            cfg.dc_bridge.mode = raid::core::DcBridgeMode::kDisabled;
        } else if (std::strcmp(dc_env, "always") == 0) {
            cfg.dc_bridge.mode = raid::core::DcBridgeMode::kAlways;
        } else if (std::strcmp(dc_env, "auto") == 0) {
            cfg.dc_bridge.mode = raid::core::DcBridgeMode::kAutoByThreshold;
        }
    }

    auto hca_list = local_topology_->getHcaList();
    if (hca_list.empty()) {
        hca_list = {"mlx5_2", "mlx5_3"};
    }

    raid::core::NicId next_nic_id = 0;
    for (const auto& hca : hca_list) {
        std::string eth, ip;
        if (!ResolveMlxNetdevAndIpv4(hca, &eth, &ip)) {
            continue;
        }
        raid::core::LocalNicConfig nic{};
        nic.nic_id = next_nic_id;
        nic.rail_id = next_nic_id;
        nic.mlx_name = hca;
        nic.eth_name = eth;
        nic.ip = ip;
        nic.port_num = 1;
        nic.ctrl_port = 0;  // Ephemeral control port on 10.10.1.0/24
        nic.require_ipv4_gid = true;
        cfg.nics.push_back(nic);
        ++next_nic_id;
    }

    if (cfg.nics.empty()) {
        LOG(ERROR) << "RaidTransport: no allowed 10.10.1.0/24 experimental "
                      "RDMA NICs found";
        return ERR_DEVICE_NOT_FOUND;
    }

    const uint16_t rpc_port = metadata_->localRpcMeta().rpc_port;
    local_node_id_ = DeriveUniqueNodeId(cfg.nics[0].ip, rpc_port);
    cfg.node_id = local_node_id_;

    raid::Status st = raid::core::Node::Create(cfg, &raid_node_);
    if (!st.ok() || !raid_node_) {
        LOG(ERROR) << "RaidTransport: Node::Create failed: " << st.ToString();
        return ERR_CONTEXT;
    }

    // Pre-register witness-backed notification ring (RegId=900) and TX staging.
    const size_t ring_bytes = kNotifyRingSlots * sizeof(NotifyWireSlot);
    if (posix_memalign(reinterpret_cast<void**>(&notify_ring_), 4096,
                       ring_bytes) != 0 ||
        posix_memalign(reinterpret_cast<void**>(&notify_tx_staging_), 4096,
                       sizeof(NotifyWireSlot) * 16) != 0) {
        LOG(ERROR) << "RaidTransport: posix_memalign failed for notify ring";
        return ERR_MEMORY;
    }
    for (size_t i = 0; i < kNotifyRingSlots; ++i) {
        notify_ring_[i] = NotifyWireSlot{};
    }
    for (size_t i = 0; i < 16; ++i) {
        notify_tx_staging_[i] = NotifyWireSlot{};
    }

    if (!raid_node_
             ->RegisterMemory(notify_ring_, ring_bytes, &notify_ring_mr_,
                              kNotifyRegionId)
             .ok() ||
        !raid_node_
             ->RegisterMemory(notify_tx_staging_, sizeof(NotifyWireSlot) * 16,
                              &notify_tx_mr_, kNotifyRegionId + 1)
             .ok()) {
        LOG(ERROR) << "RaidTransport: failed to register notify MRs";
        return ERR_MEMORY;
    }

    st = raid_node_->Start();
    if (!st.ok()) {
        LOG(ERROR) << "RaidTransport: Node::Start failed: " << st.ToString();
        return ERR_CONTEXT;
    }

    const auto bound_ports = raid_node_->ControlBoundPorts();
    if (bound_ports.empty() || bound_ports[0] == 0) {
        LOG(ERROR) << "RaidTransport: invalid bound control port";
        return ERR_CONTEXT;
    }

    int ret = allocateLocalSegmentID(cfg.nics[0].ip,
                                     static_cast<int>(bound_ports[0]));
    if (ret != 0) return ret;

    ret = metadata_->startHandshakeDaemon(
        nullptr, metadata_->localRpcMeta().rpc_port,
        metadata_->localRpcMeta().sockfd);
    if (ret != 0) {
        LOG(ERROR) << "RaidTransport: startHandshakeDaemon failed";
        return ret;
    }

    ret = metadata_->updateLocalSegmentDesc();
    if (ret != 0) {
        LOG(ERROR) << "RaidTransport: updateLocalSegmentDesc failed";
        return ret;
    }

    notify_running_.store(true, std::memory_order_release);
    notify_thread_ = std::thread(&RaidTransport::notifyPollLoop, this);

    LOG(INFO) << "RaidTransport installed on " << cfg.nics.size()
              << " experimental NIC(s), primary=" << cfg.nics[0].ip << ":"
              << bound_ports[0] << " node_id=" << local_node_id_;
    return 0;
}

int RaidTransport::allocateLocalSegmentID(const std::string& raid_host,
                                          int raid_port) {
    auto desc = std::make_shared<SegmentDesc>();
    auto old_desc = metadata_->getSegmentDescByID(LOCAL_SEGMENT_ID);
    if (old_desc) *desc = *old_desc;
    desc->name = local_server_name_;
#ifdef ENABLE_MULTI_PROTOCOL
    if (!desc->protocol.empty()) desc->protocol += ",";
    desc->protocol += "raid";
#else
    desc->protocol = "raid";
#endif
    desc->tcp_data_host = raid_host;
    desc->tcp_data_port = raid_port;
    desc->topology = *local_topology_;
    metadata_->addLocalSegment(LOCAL_SEGMENT_ID, local_server_name_,
                               std::move(desc));
    return 0;
}

int RaidTransport::registerLocalMemory(void* addr, size_t length,
                                       const std::string& location,
                                       bool remote_accessible,
                                       bool update_metadata) {
    if (addr == nullptr || length == 0 || !raid_node_) {
        return ERR_INVALID_ARGUMENT;
    }

    raid::MemRegion mr{};
    raid::Status st = raid_node_->RegisterMemory(addr, length, &mr);
    if (!st.ok()) {
        LOG(ERROR) << "RaidTransport::registerLocalMemory failed: "
                   << st.ToString();
        return ERR_MEMORY;
    }

    {
        std::lock_guard<std::mutex> lk(mr_mu_);
        registered_mrs_[reinterpret_cast<uintptr_t>(addr)] = mr;
    }

    BufferDesc bdesc{};
    bdesc.name = location;
    bdesc.addr = reinterpret_cast<uint64_t>(addr);
    bdesc.length = length;
#ifdef ENABLE_MULTI_PROTOCOL
    bdesc.protocol = "raid";
#endif
    bdesc.lkey.push_back(mr.region_id);
    if (remote_accessible) {
        bdesc.rkey.push_back(mr.region_id);
    }

    int rc = metadata_->addLocalMemoryBuffer(bdesc, update_metadata);
    if (rc != 0) {
        std::lock_guard<std::mutex> lk(mr_mu_);
        registered_mrs_.erase(reinterpret_cast<uintptr_t>(addr));
        (void)raid_node_->UnregisterMemory(mr);
        return rc;
    }
    return 0;
}

int RaidTransport::unregisterLocalMemory(void* addr, bool update_metadata) {
    if (addr == nullptr || !raid_node_) return ERR_INVALID_ARGUMENT;

    raid::MemRegion mr{};
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(mr_mu_);
        auto it = registered_mrs_.find(reinterpret_cast<uintptr_t>(addr));
        if (it != registered_mrs_.end()) {
            mr = it->second;
            registered_mrs_.erase(it);
            found = true;
        }
    }
    if (!found) {
        return ERR_ADDRESS_NOT_REGISTERED;
    }
    (void)raid_node_->UnregisterMemory(mr);
    return metadata_->removeLocalMemoryBuffer(addr, update_metadata);
}

int RaidTransport::registerLocalMemoryBatch(
    const std::vector<BufferEntry>& buffer_list, const std::string& location) {
    for (size_t i = 0; i < buffer_list.size(); ++i) {
        const bool last = (i + 1 == buffer_list.size());
        int rc = registerLocalMemory(buffer_list[i].addr, buffer_list[i].length,
                                     location, /*remote_accessible=*/true,
                                     /*update_metadata=*/last);
        if (rc != 0) return rc;
    }
    return 0;
}

int RaidTransport::unregisterLocalMemoryBatch(
    const std::vector<void*>& addr_list) {
    int first_err = 0;
    for (size_t i = 0; i < addr_list.size(); ++i) {
        const bool last = (i + 1 == addr_list.size());
        int rc = unregisterLocalMemory(addr_list[i], /*update_metadata=*/last);
        if (rc != 0 && first_err == 0) first_err = rc;
    }
    return first_err;
}

std::shared_ptr<RaidTransport::PeerChannelSet> RaidTransport::getOrConnectPeer(
    SegmentID target_id, const std::shared_ptr<SegmentDesc>& target_desc) {
    {
        std::lock_guard<std::mutex> lk(peers_mu_);
        auto it = peers_by_sid_.find(target_id);
        if (it != peers_by_sid_.end()) return it->second;
    }
    if (!target_desc || target_desc->tcp_data_host.empty() ||
        target_desc->tcp_data_port <= 0) {
        LOG(ERROR) << "RaidTransport: missing peer control endpoint in "
                      "SegmentDesc for target_id="
                   << target_id;
        return nullptr;
    }
    if (IsForbiddenMgmtNetdevOrIp("", target_desc->tcp_data_host) ||
        !IsAllowedDataIp(target_desc->tcp_data_host)) {
        LOG(ERROR) << "RaidTransport: refusing non-experimental peer IP "
                   << target_desc->tcp_data_host;
        return nullptr;
    }

    std::lock_guard<std::mutex> lk(peers_mu_);
    auto it = peers_by_sid_.find(target_id);
    if (it != peers_by_sid_.end()) return it->second;
    auto nit = peers_by_name_.find(target_desc->name);
    if (nit != peers_by_name_.end()) {
        peers_by_sid_[target_id] = nit->second;
        return nit->second;
    }

    raid::core::NodeId pid = 0;
    raid::Status cst = raid_node_->ConnectPeer(
        target_desc->tcp_data_host,
        static_cast<uint16_t>(target_desc->tcp_data_port), &pid);
    if (!cst.ok()) {
        LOG(ERROR) << "RaidTransport: ConnectPeer("
                   << target_desc->tcp_data_host << ":"
                   << target_desc->tcp_data_port
                   << ") failed: " << cst.ToString();
        return nullptr;
    }

    std::vector<std::shared_ptr<raid::core::LogicalQueue>> qs;
    cst = raid_node_->OpenQueueBatch(pid, kLanesPerPeer + 1, &qs);
    if (!cst.ok() || qs.size() != kLanesPerPeer + 1) {
        LOG(ERROR) << "RaidTransport: OpenQueueBatch failed: "
                   << cst.ToString();
        return nullptr;
    }

    const bool blind = blind_retransmit_.load(std::memory_order_acquire);
    auto pcs = std::make_shared<PeerChannelSet>();
    pcs->peer_node_id = pid;
    pcs->peer_name = target_desc->name;
    for (size_t i = 0; i < kLanesPerPeer; ++i) {
        auto lane = std::make_unique<QueueLane>();
        lane->q = qs[i];
        lane->q->SetBlindRetransmit(blind);
        pcs->lanes[i] = std::move(lane);
    }
    pcs->notify_q = qs[kLanesPerPeer];
    pcs->notify_q->SetBlindRetransmit(blind);

    peers_by_sid_[target_id] = pcs;
    peers_by_name_[target_desc->name] = pcs;
    return pcs;
}

std::shared_ptr<RaidTransport::PeerChannelSet>
RaidTransport::getOrConnectPeerByName(const std::string& peer_server_name) {
    {
        std::lock_guard<std::mutex> lk(peers_mu_);
        auto it = peers_by_name_.find(peer_server_name);
        if (it != peers_by_name_.end()) return it->second;
    }
    SegmentID sid = metadata_->getSegmentID(peer_server_name);
    auto desc = metadata_->getSegmentDescByID(sid);
    if (!desc) return nullptr;
    return getOrConnectPeer(sid, desc);
}

int RaidTransport::drainLaneLocked(QueueLane* lane) {
    if (!lane || !lane->q || lane->inflight_count == 0) return 0;

    ibv_wc wcs[32];
    int total = 0;
    while (lane->inflight_count > 0) {
        int n = lane->q->PollSendCompletions(32, wcs);
        if (n < 0) {
            // Unrecoverable error across all tiers: fail remaining slices on
            // this lane so Mooncake batch terminates cleanly instead of hanging.
            for (size_t i = 0; i < kInflightCap; ++i) {
                InflightSpan& sp = lane->inflight_spans[i];
                if (sp.count > 0) {
                    const uint8_t cnt = sp.count;
                    sp.count = 0;
                    if (lane->inflight_count > 0) --lane->inflight_count;
                    for (uint8_t k = 0; k < cnt; ++k) {
                        if (Slice* sl = sp.slices[k]) {
                            sp.slices[k] = nullptr;
                            sl->markFailed();
                        }
                    }
                }
            }
            return -1;
        }
        if (n == 0) break;
        for (int i = 0; i < n; ++i) {
            const uint64_t wid = wcs[i].wr_id;
            InflightSpan& sp = lane->inflight_spans[wid & (kInflightCap - 1)];
            if (sp.count > 0) {
                const uint8_t cnt = sp.count;
                sp.count = 0;
                if (lane->inflight_count > 0) --lane->inflight_count;
                for (uint8_t k = 0; k < cnt; ++k) {
                    if (Slice* done = sp.slices[k]) {
                        sp.slices[k] = nullptr;
                        done->markSuccess();
                    }
                }
                ++total;
            }
        }
        if (n < 32) break;
    }
    return total;
}

void RaidTransport::pollAllActiveLanes() {
    std::vector<std::shared_ptr<PeerChannelSet>> peers;
    {
        std::lock_guard<std::mutex> lk(peers_mu_);
        peers.reserve(peers_by_sid_.size());
        for (const auto& kv : peers_by_sid_) {
            peers.push_back(kv.second);
        }
    }
    for (const auto& pcs : peers) {
        for (size_t i = 0; i < kLanesPerPeer; ++i) {
            QueueLane* lane = pcs->lanes[i].get();
            std::unique_lock<std::mutex> llk(lane->mu, std::try_to_lock);
            if (!llk.owns_lock()) continue;
            if (lane->inflight_count > 0) {
                (void)drainLaneLocked(lane);
            }
        }
    }
}

Status RaidTransport::submitTransfer(
    BatchID batch_id, const std::vector<TransferRequest>& entries) {
    auto& batch_desc = *reinterpret_cast<BatchDesc*>(batch_id);
    if (batch_desc.task_list.size() + entries.size() > batch_desc.batch_size) {
        return Status::TooManyRequests(
            "RaidTransport: exceed batch capacity");
    }

    size_t task_id = batch_desc.task_list.size();
    batch_desc.task_list.resize(task_id + entries.size());
    std::vector<TransferTask*> task_list;
    task_list.reserve(entries.size());
    for (const auto& req : entries) {
        auto& task = batch_desc.task_list[task_id++];
        task.batch_id = batch_id;
        task.request = &req;
        task.request_count = 1;
        task_list.push_back(&task);
    }
    return submitTransferTask(task_list);
}

Status RaidTransport::submitTransferTask(
    const std::vector<TransferTask*>& task_list) {
    if (task_list.empty()) return Status::OK();

    const size_t slice_limit =
        std::max<size_t>(65536, static_cast<size_t>(globalConfig().slice_size));

    SegmentID cached_sid = static_cast<SegmentID>(-1);
    std::shared_ptr<SegmentDesc> cached_desc;
    std::shared_ptr<PeerChannelSet> cached_peer;

    const size_t base_lane =
        rr_lane_cursor_.fetch_add(1, std::memory_order_relaxed);

    struct PendingSliceOp {
        PeerChannelSet* peer = nullptr;
        size_t lane_idx = 0;
        Slice* slice = nullptr;
        void* src_ptr = nullptr;
        uint64_t dst_addr = 0;
        uint32_t length = 0;
        ibv_wr_opcode opcode = IBV_WR_RDMA_WRITE;
    };
    std::array<std::vector<PendingSliceOp>, kLanesPerPeer> lane_buckets;

    auto flush_bucket = [&](size_t lidx) -> Status {
        auto& vec = lane_buckets[lidx];
        if (vec.empty()) return Status::OK();

        size_t pos = 0;
        while (pos < vec.size()) {
            PeerChannelSet* peer = vec[pos].peer;
            QueueLane* lane = peer->lanes[lidx].get();
            std::lock_guard<std::mutex> llk(lane->mu);

            while (lane->inflight_count >= 56) {
                if (drainLaneLocked(lane) < 0) {
                    for (size_t rem = pos; rem < vec.size(); ++rem) {
                        vec[rem].slice->markFailed();
                    }
                    vec.clear();
                    return Status::InvalidArgument(
                        "RaidTransport: lane drain failed");
                }
                if (lane->inflight_count >= 56) {
                    std::this_thread::yield();
                }
            }

            uint64_t wid = lane->next_wr_id++;
            if (wid == 0 || wid == 0xdeadbeefcafebabeULL) {
                wid = lane->next_wr_id++;
            }
            while (lane->inflight_spans[wid & (kInflightCap - 1)].count != 0) {
                if (drainLaneLocked(lane) < 0) {
                    for (size_t rem = pos; rem < vec.size(); ++rem) {
                        vec[rem].slice->markFailed();
                    }
                    vec.clear();
                    return Status::InvalidArgument(
                        "RaidTransport: lane slot drain failed");
                }
            }

            ibv_send_wr wrs[kMaxChainSlices]{};
            ibv_sge sges[kMaxChainSlices]{};
            InflightSpan& sp = lane->inflight_spans[wid & (kInflightCap - 1)];
            uint8_t n_chain = 0;
            while (pos < vec.size() && vec[pos].peer == peer &&
                   n_chain < kMaxChainSlices) {
                const PendingSliceOp& op = vec[pos];
                sges[n_chain].addr = reinterpret_cast<uintptr_t>(op.src_ptr);
                sges[n_chain].length = op.length;
                sges[n_chain].lkey = 0;

                wrs[n_chain].wr_id = 0;
                wrs[n_chain].sg_list = &sges[n_chain];
                wrs[n_chain].num_sge = 1;
                wrs[n_chain].opcode = op.opcode;
                wrs[n_chain].send_flags = 0;
                wrs[n_chain].wr.rdma.remote_addr = op.dst_addr;
                wrs[n_chain].wr.rdma.rkey = 0;
                wrs[n_chain].next = nullptr;
                if (n_chain > 0) {
                    wrs[n_chain - 1].next = &wrs[n_chain];
                }
                sp.slices[n_chain] = op.slice;
                ++n_chain;
                ++pos;
            }
            wrs[n_chain - 1].wr_id = wid;
            wrs[n_chain - 1].send_flags = IBV_SEND_SIGNALED;
            sp.count = n_chain;
            ++lane->inflight_count;

            ibv_send_wr* bad_wr = nullptr;
            raid::Status pst =
                lane->q->PostSendChain(&wrs[0], &bad_wr, static_cast<int64_t>(wid));
            if (!pst.ok()) {
                sp.count = 0;
                --lane->inflight_count;
                for (uint8_t k = 0; k < n_chain; ++k) {
                    if (Slice* s = sp.slices[k]) {
                        sp.slices[k] = nullptr;
                        s->markFailed();
                    }
                }
                for (size_t rem = pos; rem < vec.size(); ++rem) {
                    vec[rem].slice->markFailed();
                }
                vec.clear();
                return Status::InvalidArgument(
                    "RaidTransport: PostSendChain failed: " + pst.ToString());
            }
        }
        vec.clear();
        return Status::OK();
    };

    for (size_t ti = 0; ti < task_list.size(); ++ti) {
        TransferTask& task = *task_list[ti];
        for (size_t ri = 0; ri < task.request_count; ++ri) {
            const TransferRequest& req = task.request[ri];
            if (req.length == 0) {
                Slice* sl = getSliceCache().allocate();
                sl->source_addr = req.source;
                sl->length = 0;
                sl->opcode = req.opcode;
                sl->target_id = req.target_id;
                sl->task = &task;
                sl->ts = 0;
                sl->status = Slice::PENDING;
                task.slice_list.push_back(sl);
                __atomic_fetch_add(&task.slice_count, 1, __ATOMIC_ACQ_REL);
                sl->markSuccess();
                continue;
            }

            if (req.target_id != cached_sid || !cached_peer) {
                cached_sid = req.target_id;
                cached_desc = metadata_->getSegmentDescByID(cached_sid);
                cached_peer = getOrConnectPeer(cached_sid, cached_desc);
                if (!cached_peer) {
                    for (size_t l = 0; l < kLanesPerPeer; ++l) {
                        (void)flush_bucket(l);
                    }
                    Slice* sl = getSliceCache().allocate();
                    sl->source_addr = req.source;
                    sl->length = 0;
                    sl->task = &task;
                    sl->ts = 0;
                    sl->status = Slice::PENDING;
                    task.slice_list.push_back(sl);
                    __atomic_fetch_add(&task.slice_count, 1, __ATOMIC_ACQ_REL);
                    sl->markFailed();
                    return Status::InvalidArgument(
                        "RaidTransport: failed to connect peer segment");
                }
            }

            const size_t lidx = (base_lane + ti) % kLanesPerPeer;
            size_t offset = 0;
            while (offset < req.length) {
                const size_t chunk =
                    std::min<size_t>(slice_limit, req.length - offset);
                void* src_ptr = static_cast<uint8_t*>(req.source) + offset;
                const uint64_t dst_addr = req.target_offset + offset;

                Slice* sl = getSliceCache().allocate();
                sl->source_addr = src_ptr;
                sl->length = chunk;
                sl->opcode = req.opcode;
                sl->target_id = req.target_id;
                sl->task = &task;
                sl->ts = 0;
                sl->status = Slice::POSTED;
                task.total_bytes += chunk;
                task.slice_list.push_back(sl);
                __atomic_fetch_add(&task.slice_count, 1, __ATOMIC_ACQ_REL);

                PendingSliceOp op{};
                op.peer = cached_peer.get();
                op.lane_idx = lidx;
                op.slice = sl;
                op.src_ptr = src_ptr;
                op.dst_addr = dst_addr;
                op.length = static_cast<uint32_t>(chunk);
                op.opcode = (req.opcode == TransferRequest::READ)
                                ? IBV_WR_RDMA_READ
                                : IBV_WR_RDMA_WRITE;
                lane_buckets[lidx].push_back(op);

                offset += chunk;
            }
        }
    }

    for (size_t l = 0; l < kLanesPerPeer; ++l) {
        Status fst = flush_bucket(l);
        if (!fst.ok()) return fst;
    }

    return Status::OK();
}

Status RaidTransport::getTransferStatus(BatchID batch_id, size_t task_id,
                                        TransferStatus& status) {
    auto& batch_desc = *reinterpret_cast<BatchDesc*>(batch_id);
    if (task_id >= batch_desc.task_list.size()) {
        return Status::InvalidArgument("RaidTransport: task_id out of range");
    }

    auto& task = batch_desc.task_list[task_id];
    auto check_done = [&]() -> bool {
        const uint64_t ok_n =
            __atomic_load_n(&task.success_slice_count, __ATOMIC_ACQUIRE);
        const uint64_t fail_n =
            __atomic_load_n(&task.failed_slice_count, __ATOMIC_ACQUIRE);
        const uint64_t tot_n =
            __atomic_load_n(&task.slice_count, __ATOMIC_ACQUIRE);
        status.transferred_bytes =
            __atomic_load_n(&task.transferred_bytes, __ATOMIC_RELAXED);
        if (tot_n > 0 && ok_n + fail_n == tot_n) {
            status.s = (fail_n > 0) ? TransferStatusEnum::FAILED
                                    : TransferStatusEnum::COMPLETED;
            __atomic_store_n(&task.is_finished, true, __ATOMIC_RELAXED);
            return true;
        }
        return false;
    };

    if (check_done()) {
        return Status::OK();
    }

    pollAllActiveLanes();
    if (!check_done()) {
        status.s = TransferStatusEnum::WAITING;
    }
    return Status::OK();
}

int RaidTransport::sendRaidNotify(
    const std::string& peer_server_name,
    const TransferMetadata::NotifyDesc& notify) {
    auto pcs = getOrConnectPeerByName(peer_server_name);
    if (!pcs || !pcs->notify_q) {
        LOG(ERROR) << "RaidTransport::sendRaidNotify: peer not connected: "
                   << peer_server_name;
        return ERR_ENDPOINT;
    }

    std::lock_guard<std::mutex> nlk(pcs->notify_mu);
    if (pcs->notify_bucket == UINT64_MAX) {
        uint64_t allocated = 0;
        raid::Status fst = pcs->notify_q->FetchAndAddCas(
            &allocated, /*remote_offset=*/0, /*add_val=*/1, kNotifyRegionId);
        if (!fst.ok()) {
            LOG(ERROR) << "RaidTransport::sendRaidNotify bucket FAA failed: "
                       << fst.ToString();
            return ERR_ENDPOINT;
        }
        pcs->notify_bucket = allocated % kNotifyMaxSenders;
    }

    const uint64_t seq = pcs->next_notify_seq++;
    const size_t ring_slot =
        1 + static_cast<size_t>(pcs->notify_bucket) * kNotifySlotsPerSender +
        (static_cast<size_t>(seq - 1) % kNotifySlotsPerSender);
    const uint64_t uid =
        (static_cast<uint64_t>(local_node_id_) << 32) | (seq & 0xFFFFFFFFULL);

    NotifyWireSlot* staging = &notify_tx_staging_[seq & 15u];
    *staging = NotifyWireSlot{};
    staging->sender_uid = uid;
    staging->name_len = static_cast<uint32_t>(
        std::min<size_t>(notify.name.size(), sizeof(staging->name) - 1));
    staging->msg_len = static_cast<uint32_t>(
        std::min<size_t>(notify.notify_msg.size(), sizeof(staging->msg) - 1));
    std::memcpy(staging->name, notify.name.data(), staging->name_len);
    std::memcpy(staging->msg, notify.notify_msg.data(), staging->msg_len);
    staging->commit_magic = kNotifyMagicBase ^ uid;

    raid::Status wst = pcs->notify_q->Write(
        staging, ring_slot * sizeof(NotifyWireSlot), sizeof(NotifyWireSlot),
        raid::OpSemantics::kExactlyOnce, kNotifyRegionId);
    if (!wst.ok()) {
        LOG(ERROR) << "RaidTransport::sendRaidNotify Write failed: "
                   << wst.ToString();
        return ERR_ENDPOINT;
    }
    return 0;
}

void RaidTransport::notifyPollLoop() {
    std::vector<uint64_t> last_seen(kNotifyRingSlots, 0);
    size_t active_buckets = 0;
    while (notify_running_.load(std::memory_order_acquire)) {
        const uint64_t raw_buckets =
            __atomic_load_n(&notify_ring_[0].sender_uid, __ATOMIC_ACQUIRE);
        if (!raid::IsCasUid(raw_buckets) && raw_buckets > active_buckets) {
            active_buckets = std::min<size_t>(static_cast<size_t>(raw_buckets),
                                              kNotifyMaxSenders);
        }

        int delivered = 0;
        const size_t scan_end = 1 + active_buckets * kNotifySlotsPerSender;
        for (size_t i = 1; i < scan_end; ++i) {
            NotifyWireSlot& slot = notify_ring_[i];
            const uint64_t magic =
                __atomic_load_n(&slot.commit_magic, __ATOMIC_ACQUIRE);
            if (magic == 0) continue;
            const uint64_t uid = slot.sender_uid;
            if (magic != (kNotifyMagicBase ^ uid)) continue;

            if (last_seen[i] != magic) {
                last_seen[i] = magic;
                TransferMetadata::NotifyDesc nd{};
                const size_t nlen =
                    std::min<size_t>(slot.name_len, sizeof(slot.name) - 1);
                const size_t mlen =
                    std::min<size_t>(slot.msg_len, sizeof(slot.msg) - 1);
                nd.name.assign(slot.name, nlen);
                nd.notify_msg.assign(slot.msg, mlen);
                if (metadata_) {
                    metadata_->pushNotify(nd);
                }
                ++delivered;
            }
            __atomic_store_n(&slot.commit_magic, 0ULL, __ATOMIC_RELEASE);
        }
        if (delivered == 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(25));
        }
    }
}

RaidTransport::StatsSnapshot RaidTransport::collectStats() const {
    StatsSnapshot out{};
    std::lock_guard<std::mutex> lk(peers_mu_);
    for (const auto& kv : peers_by_sid_) {
        const auto& pcs = kv.second;
        for (size_t i = 0; i < kLanesPerPeer; ++i) {
            if (pcs->lanes[i] && pcs->lanes[i]->q) {
                const auto st = pcs->lanes[i]->q->GetStats();
                out.ops_rdma_rc += st.ops_rdma_rc;
                out.ops_rdma_dc += st.ops_rdma_dc;
                out.ops_tcp += st.ops_tcp;
                out.failovers += st.failovers;
                out.rebalances += st.rebalances;
                out.pre_failure_retransmits += st.pre_failure_retransmits;
                out.post_failure_skipped += st.post_failure_skipped;
            }
        }
        if (pcs->notify_q) {
            const auto st = pcs->notify_q->GetStats();
            out.ops_rdma_rc += st.ops_rdma_rc;
            out.ops_rdma_dc += st.ops_rdma_dc;
            out.ops_tcp += st.ops_tcp;
            out.failovers += st.failovers;
            out.rebalances += st.rebalances;
            out.pre_failure_retransmits += st.pre_failure_retransmits;
            out.post_failure_skipped += st.post_failure_skipped;
        }
    }
    return out;
}

void RaidTransport::setBlindRetransmit(bool enabled) {
    blind_retransmit_.store(enabled, std::memory_order_release);
    std::lock_guard<std::mutex> lk(peers_mu_);
    for (const auto& kv : peers_by_sid_) {
        const auto& pcs = kv.second;
        for (size_t i = 0; i < kLanesPerPeer; ++i) {
            if (pcs->lanes[i] && pcs->lanes[i]->q) {
                pcs->lanes[i]->q->SetBlindRetransmit(enabled);
            }
        }
        if (pcs->notify_q) {
            pcs->notify_q->SetBlindRetransmit(enabled);
        }
    }
}

void RaidTransport::injectRcErrorForTest() {
    std::lock_guard<std::mutex> lk(peers_mu_);
    for (const auto& kv : peers_by_sid_) {
        const auto& pcs = kv.second;
        for (size_t i = 0; i < kLanesPerPeer; ++i) {
            if (pcs->lanes[i] && pcs->lanes[i]->q) {
                pcs->lanes[i]->q->InjectRcErrorForTest();
            }
        }
        if (pcs->notify_q) {
            pcs->notify_q->InjectRcErrorForTest();
        }
    }
}

}  // namespace mooncake
