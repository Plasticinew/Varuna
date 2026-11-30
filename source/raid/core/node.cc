#include "raid/core/node.h"
#include "peer_session_internal.h"

#include <arpa/inet.h>
#include <pthread.h>
#include <sched.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <unordered_map>

namespace raid {
namespace core {

namespace {

constexpr QueueId kProbeQueueIdFlag = (1ull << 62);
constexpr uint32_t kImmRecvBatchDepth = 1920;
constexpr uint32_t kImmRepostCoalesce = 64;

bool ResolveImmWorkersEnabled(const NodeConfig& cfg) {
    if (cfg.disable_imm_workers) {
        return false;
    }
    if (const char* env = std::getenv("RAID_IMM_SHARDS")) {
        if (std::atoi(env) == 0) {
            return false;
        }
    }
    if (const char* env = std::getenv("RAID_ONESIDED_WITNESS")) {
        if (env[0] != '\0' && std::strcmp(env, "0") != 0) {
            return false;
        }
    }
    return true;
}

uint32_t ResolveConfiguredImmShards(uint32_t cfg_val) {
    if (const char* env = std::getenv("RAID_IMM_SHARDS")) {
        const int parsed = std::atoi(env);
        if (parsed >= 1 && parsed <= 16) {
            return static_cast<uint32_t>(parsed);
        }
    }
    return std::clamp<uint32_t>(cfg_val == 0 ? 1u : cfg_val, 1u, 16u);
}

uint64_t SteadyUs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

QueueId MakeProbeQueueId(NicId local_nic, NicId remote_nic) {
    return kProbeQueueIdFlag | (static_cast<QueueId>(local_nic) << 16) |
           static_cast<QueueId>(remote_nic);
}

bool IsProbeQueueId(QueueId qid) { return (qid & kProbeQueueIdFlag) != 0; }

bool IsRdmaTier(TransportTier t) {
    return t == TransportTier::kRdmaRc || t == TransportTier::kRdmaDc;
}

std::vector<int> ParseCpuListFile(const std::string& path) {
    std::vector<int> cpus;
    std::ifstream f(path);
    std::string line;
    if (!f.is_open() || !std::getline(f, line) || line.empty()) {
        return cpus;
    }
    size_t pos = 0;
    while (pos < line.size()) {
        size_t comma = line.find(',', pos);
        std::string part =
            line.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        size_t dash = part.find('-');
        if (dash == std::string::npos) {
            int c = std::atoi(part.c_str());
            if (c >= 0 && c < CPU_SETSIZE) cpus.push_back(c);
        } else {
            int lo = std::atoi(part.substr(0, dash).c_str());
            int hi = std::atoi(part.substr(dash + 1).c_str());
            for (int c = std::max(0, lo); c <= hi && c < CPU_SETSIZE; ++c) {
                cpus.push_back(c);
            }
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return cpus;
}

int ReadCpuSysfsInt(int cpu, const char* leaf, int fallback) {
    std::ifstream f("/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/topology/" + leaf);
    int val = fallback;
    if (f.is_open() && (f >> val)) {
        return val;
    }
    return fallback;
}

void PinImmWorkerThread(const std::string& mlx_name,
                        size_t nic_idx,
                        uint32_t shard_idx,
                        uint32_t shards_per_nic) {
    const std::vector<int> local_cpus =
        ParseCpuListFile("/sys/class/infiniband/" + mlx_name + "/device/local_cpulist");
    std::vector<int> online_cpus = ParseCpuListFile("/sys/devices/system/cpu/online");
    if (online_cpus.empty()) {
        online_cpus = local_cpus;
    }
    if (online_cpus.empty()) {
        return;
    }

    struct PhysCoreGroup {
        int pkg = 0;
        int core = 0;
        bool is_nic_local = false;
        std::vector<int> threads;
    };
    std::vector<PhysCoreGroup> groups;
    for (int c : online_cpus) {
        const int pkg = ReadCpuSysfsInt(c, "physical_package_id", 0);
        const int core = ReadCpuSysfsInt(c, "core_id", c);
        const bool is_local =
            std::find(local_cpus.begin(), local_cpus.end(), c) != local_cpus.end();
        auto it = std::find_if(groups.begin(), groups.end(), [&](const PhysCoreGroup& g) {
            return g.pkg == pkg && g.core == core;
        });
        if (it == groups.end()) {
            groups.push_back({pkg, core, is_local, {c}});
        } else {
            it->is_nic_local = it->is_nic_local || is_local;
            it->threads.push_back(c);
        }
    }
    for (auto& g : groups) {
        std::sort(g.threads.begin(), g.threads.end());
    }

    const bool has_narrow_numa =
        !local_cpus.empty() && local_cpus.size() < online_cpus.size();
    const int anchor_pkg =
        has_narrow_numa ? ReadCpuSysfsInt(local_cpus[0], "physical_package_id", 0) : 0;
    const int anchor_cpu =
        has_narrow_numa ? local_cpus[0] : groups[groups.size() / 2].threads[0];

    std::sort(groups.begin(), groups.end(), [&](const PhysCoreGroup& a, const PhysCoreGroup& b) {
        if (a.is_nic_local != b.is_nic_local) return a.is_nic_local > b.is_nic_local;
        const bool a_same_pkg = (a.pkg == anchor_pkg);
        const bool b_same_pkg = (b.pkg == anchor_pkg);
        if (a_same_pkg != b_same_pkg) return a_same_pkg > b_same_pkg;
        const bool a_fwd = (a.threads[0] >= anchor_cpu);
        const bool b_fwd = (b.threads[0] >= anchor_cpu);
        if (a_fwd != b_fwd) return a_fwd > b_fwd;
        const int da = std::abs(a.threads[0] - anchor_cpu);
        const int db = std::abs(b.threads[0] - anchor_cpu);
        if (da != db) return da < db;
        return a.threads[0] < b.threads[0];
    });

    const size_t slot = (nic_idx * static_cast<size_t>(shards_per_nic) + shard_idx) % groups.size();
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(groups[slot].threads[0], &set);
    (void)pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
}

bool CreateShardedImmCq(ibv_context* ctx,
                        uint32_t shard_idx,
                        ibv_cq_ex** cq_ex_out,
                        ibv_cq** cq_out) {
    *cq_ex_out = nullptr;
    *cq_out = nullptr;
    if (ctx == nullptr) {
        return false;
    }
    const uint32_t cvec =
        ctx->num_comp_vectors > 0 ? (shard_idx % static_cast<uint32_t>(ctx->num_comp_vectors)) : 0u;
    for (uint32_t depth : {8192u, 4096u, 2048u}) {
        ibv_cq_init_attr_ex attr{};
        attr.cqe = depth;
        attr.comp_vector = cvec;
        attr.wc_flags = IBV_WC_EX_WITH_IMM;
        attr.comp_mask = IBV_CQ_INIT_ATTR_MASK_FLAGS;
        attr.flags = IBV_CREATE_CQ_ATTR_SINGLE_THREADED;
        ibv_cq_ex* cq_ex = ibv_create_cq_ex(ctx, &attr);
        if (cq_ex != nullptr) {
            *cq_ex_out = cq_ex;
            *cq_out = ibv_cq_ex_to_cq(cq_ex);
            return true;
        }
    }
    for (int depth : {8192, 4096, 2048}) {
        ibv_cq* cq = ibv_create_cq(ctx, depth, nullptr, nullptr, static_cast<int>(cvec));
        if (cq != nullptr) {
            *cq_out = cq;
            return true;
        }
    }
    return false;
}

bool CreateSingleThreadedSendCq(ibv_context* ctx,
                                uint32_t depth,
                                uint32_t comp_vec_hint,
                                ibv_cq_ex** cq_ex_out,
                                ibv_cq** cq_out) {
    *cq_ex_out = nullptr;
    *cq_out = nullptr;
    if (ctx == nullptr) {
        return false;
    }
    const uint32_t cvec =
        ctx->num_comp_vectors > 0
            ? (comp_vec_hint % static_cast<uint32_t>(ctx->num_comp_vectors))
            : 0u;
    ibv_cq_init_attr_ex attr{};
    attr.cqe = depth;
    attr.comp_vector = cvec;
    attr.wc_flags = 0;  // Zero extra fields decoded on outbound send completions!
    attr.comp_mask = IBV_CQ_INIT_ATTR_MASK_FLAGS;
    attr.flags = IBV_CREATE_CQ_ATTR_SINGLE_THREADED;
    ibv_cq_ex* cq_ex = ibv_create_cq_ex(ctx, &attr);
    if (cq_ex != nullptr) {
        *cq_ex_out = cq_ex;
        *cq_out = ibv_cq_ex_to_cq(cq_ex);
        return true;
    }
    ibv_cq* cq = ibv_create_cq(ctx, static_cast<int>(depth), nullptr, nullptr,
                               static_cast<int>(cvec));
    if (cq != nullptr) {
        *cq_out = cq;
        return true;
    }
    return false;
}

}  // namespace

Node::Node(NodeConfig cfg)
    : config_(std::move(cfg)),
      tcp_regions_(config_.external_tcp_regions ? config_.external_tcp_regions
                                                : std::make_shared<ServerRegionTable>()),
      routing_policy_(config_.routing) {}

Node::~Node() { Stop(); }

Status Node::Create(const NodeConfig& cfg, std::unique_ptr<Node>* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("Node::Create requires non-null out");
    }

    std::unique_ptr<Node> node(new Node(cfg));

    // Open all configured local RDMA NICs via pure libibverbs (zero rdma_cm).
    node->imm_workers_enabled_ = ResolveImmWorkersEnabled(node->config_);
    node->imm_shards_per_nic_ = node->imm_workers_enabled_
                                    ? ResolveConfiguredImmShards(node->config_.imm_cq_shards_per_nic)
                                    : 1u;
    node->local_nics_.resize(node->config_.nics.size());
    node->imm_shards_.resize(node->config_.nics.size());
    for (size_t i = 0; i < node->config_.nics.size(); ++i) {
        auto nic_cfg = node->config_.nics[i];
        nic_cfg.nic_id = static_cast<NicId>(i);
        Status st = OpenLocalDevice(nic_cfg, &node->local_nics_[i]);
        if (!st.ok()) {
            return st;
        }
        node->imm_shards_[i].resize(node->imm_shards_per_nic_);
        for (uint32_t s = 0; s < node->imm_shards_per_nic_; ++s) {
            auto shard = std::make_unique<ImmCqShard>();
            shard->nic_idx = i;
            shard->shard_idx = s;
            if (!CreateShardedImmCq(node->local_nics_[i].ctx, s, &shard->rcq_ex, &shard->rcq) ||
                shard->rcq == nullptr) {
                return Status::TransportError("Failed to create sharded inbound IMM CQ on NIC " +
                                              std::to_string(i) + " shard " + std::to_string(s));
            }
            node->imm_shards_[i][s] = std::move(shard);
        }
    }

    // Optional DcBridgePlugin initialization (gracefully degrades to pure-Verbs RC if unavailable).
    if (!node->local_nics_.empty() && node->config_.dc_bridge.mode != DcBridgeMode::kDisabled) {
        std::shared_ptr<DcBridgePlugin> plugin = node->config_.dc_bridge.plugin
                                                     ? node->config_.dc_bridge.plugin
                                                     : CreateDefaultDcBridgePlugin();
        if (plugin != nullptr) {
            bool ok = true;
            for (size_t i = 0; i < node->local_nics_.size(); ++i) {
                uint32_t dct_num = 0;
                Status dc_st = plugin->InitLocalNic(
                    static_cast<NicId>(i), node->local_nics_[i].ctx, node->local_nics_[i].pd,
                    node->local_nics_[i].desc, node->config_.dc_bridge.dci_pool_size, &dct_num);
                if (!dc_st.ok()) {
                    ok = false;
                    break;
                }
                node->local_nics_[i].desc.dct_num = dct_num;
            }
            if (ok) {
                node->dc_plugin_ = std::move(plugin);
            } else {
                plugin->Shutdown();
            }
        }
    }

    // Bridge LogicalQueue::inbound_log_ into ServerRegionTable so L2 TcpBond RMA
    // writes/atomics and kTcpRmaReadLog share the EXACT same symmetric completion log!
    node->tcp_regions_->SetExternalLogReader(
        [raw_node = node.get()](uint64_t queue_id,
                                CompletionLogSlot* out_slots,
                                size_t slot_count) -> bool {
            raw_node->DrainAllImmCqs();
            std::vector<std::shared_ptr<PeerSession>> all_peers;
            {
                std::lock_guard<std::mutex> lock(raw_node->peers_mu_);
                for (const auto& kv : raw_node->peers_) {
                    all_peers.push_back(kv.second);
                }
            }
            for (const auto& peer : all_peers) {
                std::shared_ptr<LogicalQueue> q;
                {
                    std::lock_guard<std::mutex> plock(peer->mu);
                    auto it = peer->queues.find(queue_id);
                    if (it != peer->queues.end()) {
                        q = it->second;
                    }
                }
                if (q) {
                    const size_t n = std::min(slot_count, q->inbound_log_.size());
                    std::memcpy(out_slots, q->inbound_log_.data(), n * sizeof(CompletionLogSlot));
                    if (slot_count > n) {
                        std::memset(out_slots + n, 0,
                                    (slot_count - n) * sizeof(CompletionLogSlot));
                    }
                    return true;
                }
            }
            return false;
        });

    *out = std::move(node);
    return Status::Ok();
}

uint32_t Node::SelectImmShard(size_t nic_idx, QueueId qid) noexcept {
    if (imm_shards_per_nic_ <= 1 || IsProbeQueueId(qid)) {
        return 0;
    }
    if (nic_idx < imm_shards_.size() && !imm_shards_[nic_idx].empty() &&
        imm_shards_[nic_idx][0] != nullptr) {
        return imm_shards_[nic_idx][0]->rr_seq.fetch_add(1, std::memory_order_relaxed) %
               imm_shards_per_nic_;
    }
    return static_cast<uint32_t>((qid > 0 ? (qid - 1) : 0) % imm_shards_per_nic_);
}

uint64_t Node::RegisterImmRoute(const std::shared_ptr<LogicalQueue>& q,
                                const std::shared_ptr<LogicalQueue::RcRouteInstance>& inst) {
    if (!q || !inst) {
        return 0;
    }
    const size_t nic_idx = inst->path.local_nic >= 0 ? static_cast<size_t>(inst->path.local_nic) : 0;
    const uint32_t shard_idx = inst->imm_shard;
    std::lock_guard<std::mutex> lock(imm_routes_mu_);
    for (size_t probe = 0; probe < kImmRouteSlotCap; ++probe) {
        const size_t idx = (next_imm_slot_hint_ + probe) & (kImmRouteSlotCap - 1);
        auto& s = imm_route_slots_[idx];
        if (s.route_id.load(std::memory_order_relaxed) == 0) {
            next_imm_slot_hint_ = (idx + 1) & (kImmRouteSlotCap - 1);
            const uint64_t gen = next_imm_gen_++;
            const uint64_t rid = (gen << 12) | static_cast<uint64_t>(idx);
            s.owner_q = q.get();
            s.inbound_log = q->inbound_log_.data();
            s.inbound_log_cap = static_cast<uint32_t>(q->inbound_log_.size());
            s.pending_repost = 0;
            s.qp = inst->qp;
            s.fenced = &inst->fenced;
            s.nic_idx = static_cast<uint16_t>(nic_idx);
            s.shard_idx = static_cast<uint16_t>(shard_idx);
            s.route_id.store(rid, std::memory_order_release);
            if (nic_idx < imm_shards_.size() && shard_idx < imm_shards_[nic_idx].size() &&
                imm_shards_[nic_idx][shard_idx] != nullptr) {
                imm_shards_[nic_idx][shard_idx]->active_routes.fetch_add(1,
                                                                         std::memory_order_acq_rel);
            }
            return rid;
        }
    }
    return 0;
}

void Node::UnregisterImmRoute(uint64_t route_id) {
    if (route_id == 0) return;
    const size_t idx = static_cast<size_t>(route_id) & (kImmRouteSlotCap - 1);
    size_t nic_idx = 0;
    uint32_t shard_idx = 0;
    {
        std::lock_guard<std::mutex> lock(imm_routes_mu_);
        if (imm_route_slots_[idx].route_id.load(std::memory_order_relaxed) != route_id) {
            return;
        }
        nic_idx = imm_route_slots_[idx].nic_idx;
        shard_idx = imm_route_slots_[idx].shard_idx;
    }
    while (DrainImmShardOnce(nic_idx, shard_idx) > 0) {
    }
    ImmCqShard* shard =
        (nic_idx < imm_shards_.size() && shard_idx < imm_shards_[nic_idx].size())
            ? imm_shards_[nic_idx][shard_idx].get()
            : nullptr;
    std::unique_lock<FastSpinLock> poll_lk;
    if (shard != nullptr) {
        poll_lk = std::unique_lock<FastSpinLock>(shard->poll_mu);
    }
    std::lock_guard<std::mutex> lock(imm_routes_mu_);
    auto& s = imm_route_slots_[idx];
    if (s.route_id.load(std::memory_order_relaxed) == route_id) {
        s.route_id.store(0, std::memory_order_release);
        s.owner_q = nullptr;
        s.inbound_log = nullptr;
        s.inbound_log_cap = 0;
        s.pending_repost = 0;
        s.qp = nullptr;
        s.fenced = nullptr;
        if (shard != nullptr) {
            shard->active_routes.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
}

void Node::DetachQueueFromImmRoutes(const LogicalQueue* q) {
    if (q == nullptr) return;
    std::vector<std::unique_lock<FastSpinLock>> poll_lks;
    for (auto& nic_shards : imm_shards_) {
        for (auto& sh : nic_shards) {
            if (sh != nullptr) {
                poll_lks.emplace_back(sh->poll_mu);
            }
        }
    }
    std::lock_guard<std::mutex> lock(imm_routes_mu_);
    for (auto& s : imm_route_slots_) {
        if (s.owner_q == q) {
            s.owner_q = nullptr;
            s.inbound_log = nullptr;
            s.inbound_log_cap = 0;
        }
    }
}

int Node::DrainImmShardOnce(size_t nic_idx, uint32_t shard_idx) {
    if (nic_idx >= imm_shards_.size() || shard_idx >= imm_shards_[nic_idx].size() ||
        imm_shards_[nic_idx][shard_idx] == nullptr ||
        imm_shards_[nic_idx][shard_idx]->rcq == nullptr) {
        return 0;
    }
    ImmCqShard& shard = *imm_shards_[nic_idx][shard_idx];
    std::lock_guard<FastSpinLock> poll_lk(shard.poll_mu);

    struct RepostItem {
        ibv_qp* qp;
        uint32_t count;
        uint64_t rid;
    };
    RepostItem reposts[64];
    size_t n_reposts = 0;

    auto record_imm_cqe = [&](uint64_t rid, bool has_imm, uint32_t raw_imm_be) {
        auto& s = imm_route_slots_[static_cast<size_t>(rid) & (kImmRouteSlotCap - 1)];
        if (s.route_id.load(std::memory_order_acquire) != rid) {
            return;
        }
        if (has_imm && s.inbound_log != nullptr) {
            const uint32_t imm = ntohl(raw_imm_be);
            const uint16_t slot = UnpackImmSlot(imm);
            const uint16_t ts = UnpackImmTimestamp(imm);
            if (slot < s.inbound_log_cap) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
                static_assert(offsetof(CompletionLogSlot, time_stamp) == 0 &&
                                  offsetof(CompletionLogSlot, finished) == 2,
                              "CompletionLogSlot layout must pack (time_stamp, finished) in low u32");
                const uint32_t packed =
                    static_cast<uint32_t>(ts) | (static_cast<uint32_t>(1u) << 16);
                __atomic_store_n(reinterpret_cast<uint32_t*>(&s.inbound_log[slot]), packed,
                                 __ATOMIC_RELEASE);
#else
                s.inbound_log[slot].time_stamp = ts;
                __atomic_store_n(&s.inbound_log[slot].finished, static_cast<uint16_t>(1),
                                 __ATOMIC_RELEASE);
#endif
            }
        }
        if (s.qp != nullptr && s.fenced != nullptr &&
            !s.fenced->load(std::memory_order_relaxed)) {
            if (++s.pending_repost >= kImmRepostCoalesce) {
                reposts[n_reposts++] = {s.qp, s.pending_repost, rid};
                s.pending_repost = 0;
            }
        }
    };

    int n = 0;
    if (shard.rcq_ex != nullptr) {
        ibv_poll_cq_attr attr{};
        const int err = ibv_start_poll(shard.rcq_ex, &attr);
        if (err != 0) {
            return 0;
        }
        do {
            if (shard.rcq_ex->status == IBV_WC_SUCCESS) {
                const bool has_imm =
                    (ibv_wc_read_wc_flags(shard.rcq_ex) & IBV_WC_WITH_IMM) != 0;
                const uint32_t imm_be = has_imm ? ibv_wc_read_imm_data(shard.rcq_ex) : 0u;
                record_imm_cqe(shard.rcq_ex->wr_id, has_imm, imm_be);
            }
            ++n;
        } while (n < 64 && ibv_next_poll(shard.rcq_ex) == 0);
        ibv_end_poll(shard.rcq_ex);
    } else {
        ibv_wc wcs[64];
        n = ibv_poll_cq(shard.rcq, 64, wcs);
        if (n <= 0) {
            return 0;
        }
        for (int i = 0; i < n; ++i) {
            if (wcs[i].status != IBV_WC_SUCCESS) {
                continue;
            }
            const bool has_imm = (wcs[i].wc_flags & IBV_WC_WITH_IMM) != 0;
            record_imm_cqe(wcs[i].wr_id, has_imm, wcs[i].imm_data);
        }
    }

    for (size_t r = 0; r < n_reposts; ++r) {
        (void)PostImmRecvs(reposts[r].qp, reposts[r].count, reposts[r].rid);
    }
    return n;
}

int Node::DrainImmCqOnce(size_t nic_idx) {
    if (nic_idx >= imm_shards_.size()) {
        return 0;
    }
    int total = 0;
    for (uint32_t s = 0; s < imm_shards_[nic_idx].size(); ++s) {
        total += DrainImmShardOnce(nic_idx, s);
    }
    return total;
}

void Node::DrainImmCqBounded(size_t nic_idx) {
    if (nic_idx >= imm_shards_.size()) {
        return;
    }
    // Each shared IMM CQ holds at most kSharedImmCqEntries (8,192 = 128 * 64) entries.
    // Bounded FIFO draining retires 100% of CQEs enqueued prior to QP fencing without
    // livelocking when sibling healthy clients continuously push multi-Mops/s WRITE_WITH_IMM.
    for (uint32_t s = 0; s < imm_shards_[nic_idx].size(); ++s) {
        for (int batch = 0; batch < 128; ++batch) {
            if (DrainImmShardOnce(nic_idx, s) < 64) {
                break;
            }
        }
    }
}

void Node::DrainAllImmCqs() {
    for (size_t i = 0; i < imm_shards_.size(); ++i) {
        DrainImmCqBounded(i);
    }
}

bool Node::IsLocalNicUp(int16_t nic_id) const {
    if (nic_id < 0) {
        return false;
    }
    const auto descs = SnapshotLocalNicDescs();
    const size_t idx = static_cast<size_t>(nic_id);
    return idx < descs.size() && descs[idx].state == NicState::kUp;
}

void Node::ImmCqWorkerLoop(size_t nic_idx, uint32_t shard_idx) {
    if (nic_idx >= imm_shards_.size() || shard_idx >= imm_shards_[nic_idx].size() ||
        imm_shards_[nic_idx][shard_idx] == nullptr ||
        imm_shards_[nic_idx][shard_idx]->rcq == nullptr) {
        return;
    }
    {
        char tname[16];
        std::snprintf(tname, sizeof(tname), "raid_imm_%zu_%u", nic_idx, shard_idx);
        (void)pthread_setname_np(pthread_self(), tname);
    }
    const bool should_pin =
        config_.pin_imm_workers ||
        (std::getenv("RAID_PIN_IMM") != nullptr && std::atoi(std::getenv("RAID_PIN_IMM")) == 1);
    if (should_pin && nic_idx < local_nics_.size()) {
        PinImmWorkerThread(local_nics_[nic_idx].config.mlx_name, nic_idx, shard_idx,
                           imm_shards_per_nic_);
    }
    ImmCqShard& shard = *imm_shards_[nic_idx][shard_idx];
    // Adaptive C0 spin window (~15 ms after last inbound CQE) followed by 25 us sleep:
    // - Pure initiator nodes (0 inbound CQEs) immediately sleep -> 0% CPU, preserving full CPU Turbo Boost.
    // - Active responder shards stay in L1/C0 across sub-15ms RPC inter-arrival gaps, while 1920-deep
    //   per-QP RQ rings absorb >120 full depth=16 bursts on cold wakeup without any RNR NAKs.
    constexpr uint32_t kActiveSpinIters = 2000000u;
    uint32_t idle_spins = kActiveSpinIters;
    while (running_.load(std::memory_order_acquire)) {
        if (shard.active_routes.load(std::memory_order_acquire) == 0) {
            idle_spins = kActiveSpinIters;
            std::this_thread::sleep_for(std::chrono::microseconds(50));
            continue;
        }
        if (DrainImmShardOnce(nic_idx, shard_idx) > 0) {
            idle_spins = 0;
            continue;
        }
        if (idle_spins < kActiveSpinIters) {
            ++idle_spins;
#if defined(__x86_64__) || defined(_M_X64)
            __builtin_ia32_pause();
#endif
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(25));
        }
    }
}

uint16_t Node::AcquireQueueUidSlot() {
    std::lock_guard<std::mutex> lk(uid_slot_mu_);
    const size_t words = uid_slot_bitmap_.size();
    const size_t start_word = (uid_slot_cursor_ / 64u) % words;
    for (size_t off = 0; off < words; ++off) {
        const size_t w = (start_word + off) % words;
        const uint64_t inv = ~uid_slot_bitmap_[w];
        if (inv != 0ULL) {
            const unsigned bit = static_cast<unsigned>(__builtin_ctzll(inv));
            uid_slot_bitmap_[w] |= (1ULL << bit);
            const uint16_t slot = static_cast<uint16_t>(w * 64u + bit);
            uid_slot_cursor_ =
                static_cast<uint16_t>((slot + 1u) & (kMaxCasUidQueueSlots - 1u));
            return slot;
        }
    }
    const uint16_t fallback = uid_slot_cursor_;
    uid_slot_cursor_ =
        static_cast<uint16_t>((uid_slot_cursor_ + 1u) & (kMaxCasUidQueueSlots - 1u));
    return fallback;
}

void Node::ReleaseQueueUidSlot(uint16_t slot) {
    if (slot >= kMaxCasUidQueueSlots) {
        return;
    }
    std::lock_guard<std::mutex> lk(uid_slot_mu_);
    uid_slot_bitmap_[slot / 64u] &= ~(1ULL << (slot % 64u));
}

bool Node::ShouldUseDcBridge(size_t affected_queues) const {
    if (!dc_plugin_) {
        return false;
    }
    switch (config_.dc_bridge.mode) {
        case DcBridgeMode::kDisabled:
            return false;
        case DcBridgeMode::kAlways:
            return affected_queues > 0;
        case DcBridgeMode::kAutoByThreshold:
            return affected_queues > config_.dc_bridge.qp_threshold;
    }
    return false;
}

bool Node::EnsurePeerDcPath(const std::shared_ptr<PeerSession>& peer, PathId path) {
    if (!dc_plugin_ || !peer || !path.valid()) {
        return false;
    }
    if (dc_plugin_->HasUsablePath(peer->peer_node_id, path)) {
        return true;
    }
    const auto local_descs = SnapshotLocalNicDescs();
    if (static_cast<size_t>(path.local_nic) >= local_descs.size()) {
        return false;
    }
    NicDesc rdesc{};
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        if (static_cast<size_t>(path.remote_nic) >= peer->remote_nics.size()) {
            return false;
        }
        rdesc = peer->remote_nics[static_cast<size_t>(path.remote_nic)];
    }
    return dc_plugin_->EnsureUsablePath(
        peer->peer_node_id, path, local_descs[static_cast<size_t>(path.local_nic)], rdesc);
}

void Node::SyncPeerDcPaths(const std::shared_ptr<PeerSession>& peer) {
    if (!dc_plugin_ || !peer) {
        return;
    }
    DcBridgePlugin::PathAllowFn allow_fn;
    {
        std::lock_guard<std::mutex> lock(policy_mu_);
        allow_fn = routing_policy_.allow_path;
    }
    const auto local_descs = SnapshotLocalNicDescs();
    std::vector<NicDesc> remote_descs;
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        remote_descs = peer->remote_nics;
    }
    dc_plugin_->SyncPeerPaths(peer->peer_node_id, local_descs, remote_descs, allow_fn);
}

std::vector<uint16_t> Node::ControlBoundPorts() const {
    return ctrl_mux_ ? ctrl_mux_->BoundPorts() : std::vector<uint16_t>{};
}

void Node::UseEphemeralControlPorts() {
    if (running_.load()) {
        return;
    }
    for (auto& d : local_nics_) {
        d.desc.ctrl_port = 0;
    }
    for (auto& b : config_.tcp_binds) {
        b.port = 0;
    }
}

Status Node::RegisterMemory(void* ptr, size_t size, MemRegion* out, RegId requested_id) {
    if (ptr == nullptr || size == 0 || out == nullptr) {
        return Status::InvalidArgument("RegisterMemory requires non-null ptr, size > 0, and out");
    }

    uint32_t reg_id = requested_id;
    // Check if already registered in shared tcp_regions_ (e.g. by upper raid::Engine).
    RemoteRegion existing{};
    if (reg_id == 0 || !tcp_regions_->LookupRegion(reg_id, &existing).ok()) {
        Status st = tcp_regions_->RegisterRegion(ptr, size, &reg_id);
        if (!st.ok()) {
            return st;
        }
    }

    LocalMrRecord rec{};
    rec.region_id = reg_id;
    rec.addr = static_cast<uint8_t*>(ptr);
    rec.size = size;
    rec.mrs.resize(local_nics_.size(), nullptr);
    rec.lkeys.resize(local_nics_.size(), 0);
    rec.rkeys.resize(local_nics_.size(), 0);

    const int access = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ |
                       IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_ATOMIC;
    for (size_t i = 0; i < local_nics_.size(); ++i) {
        rec.mrs[i] = ibv_reg_mr(local_nics_[i].pd, ptr, size, access);
        if (rec.mrs[i] == nullptr) {
            for (auto* m : rec.mrs) {
                if (m) ibv_dereg_mr(m);
            }
            (void)tcp_regions_->UnregisterRegion(reg_id);
            return Status::TransportError("ibv_reg_mr failed on local_nic=" + std::to_string(i));
        }
        rec.lkeys[i] = rec.mrs[i]->lkey;
        rec.rkeys[i] = rec.mrs[i]->rkey;
    }

    MrDesc wire_mr{};
    wire_mr.region_id = reg_id;
    wire_mr.addr = reinterpret_cast<uintptr_t>(ptr);
    wire_mr.size = size;
    wire_mr.rkeys = rec.rkeys;

    {
        std::lock_guard<std::mutex> lock(mr_mu_);
        local_mrs_[reg_id] = std::move(rec);
    }

    if (ctrl_mux_) {
        ctrl_mux_->SetLocalTopology(SnapshotLocalNicDescs(), SnapshotLocalMrDescs());
        MrSyncMsg sync{true, wire_mr};
        ctrl_mux_->BroadcastToAllPeers(CtrlOpcode::kMrSync, EncodeMrSync(sync));
    }

    out->addr = ptr;
    out->size = size;
    out->region_id = reg_id;
    return Status::Ok();
}

Status Node::UnregisterMemory(const MemRegion& mr) {
    if (!mr.valid()) {
        return Status::InvalidArgument("Invalid MemRegion");
    }
    LocalMrRecord removed{};
    {
        std::lock_guard<std::mutex> lock(mr_mu_);
        auto it = local_mrs_.find(mr.region_id);
        if (it == local_mrs_.end()) {
            return Status::NotFound("MemRegion not registered");
        }
        removed = std::move(it->second);
        local_mrs_.erase(it);
    }
    for (auto* m : removed.mrs) {
        if (m) ibv_dereg_mr(m);
    }
    (void)tcp_regions_->UnregisterRegion(mr.region_id);

    if (ctrl_mux_) {
        ctrl_mux_->SetLocalTopology(SnapshotLocalNicDescs(), SnapshotLocalMrDescs());
        MrDesc d{};
        d.region_id = mr.region_id;
        MrSyncMsg sync{false, d};
        ctrl_mux_->BroadcastToAllPeers(CtrlOpcode::kMrSync, EncodeMrSync(sync));
    }
    return Status::Ok();
}

bool Node::FindLocalMrForBuf(const void* buf, size_t len, NicId nic_id, uint32_t* lkey_out) const {
    if (buf == nullptr) {
        return false;
    }
    const auto p = reinterpret_cast<uintptr_t>(buf);
    std::lock_guard<std::mutex> lock(mr_mu_);
    for (const auto& kv : local_mrs_) {
        const auto base = reinterpret_cast<uintptr_t>(kv.second.addr);
        if (p >= base && (p - base) <= kv.second.size && len <= kv.second.size - (p - base)) {
            if (nic_id < kv.second.lkeys.size()) {
                *lkey_out = kv.second.lkeys[nic_id];
                return true;
            }
        }
    }
    return false;
}

bool Node::LookupLocalMrRecord(const void* buf, size_t len, LocalMrRecord* out) const {
    if (buf == nullptr || out == nullptr) {
        return false;
    }
    const auto p = reinterpret_cast<uintptr_t>(buf);
    std::lock_guard<std::mutex> lock(mr_mu_);
    for (const auto& kv : local_mrs_) {
        const auto base = reinterpret_cast<uintptr_t>(kv.second.addr);
        if (p >= base && (p - base) <= kv.second.size && len <= kv.second.size - (p - base)) {
            *out = kv.second;
            return true;
        }
    }
    return false;
}

bool Node::LookupLocalMrById(RegId region_id, LocalMrRecord* out) const {
    if (out == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mr_mu_);
    if (local_mrs_.empty()) {
        return false;
    }
    if (region_id == 0) {
        auto best = local_mrs_.begin();
        for (auto it = local_mrs_.begin(); it != local_mrs_.end(); ++it) {
            if (it->first < best->first) {
                best = it;
            }
        }
        *out = best->second;
        return true;
    }
    auto it = local_mrs_.find(region_id);
    if (it == local_mrs_.end()) {
        return false;
    }
    *out = it->second;
    return true;
}

std::vector<MrDesc> Node::SnapshotLocalMrDescs() const {
    std::lock_guard<std::mutex> lock(mr_mu_);
    std::vector<MrDesc> out;
    out.reserve(local_mrs_.size());
    for (const auto& kv : local_mrs_) {
        MrDesc d{};
        d.region_id = kv.second.region_id;
        d.addr = reinterpret_cast<uintptr_t>(kv.second.addr);
        d.size = kv.second.size;
        d.rkeys = kv.second.rkeys;
        out.push_back(std::move(d));
    }
    return out;
}

std::vector<NicDesc> Node::SnapshotLocalNicDescs() const {
    if (nic_monitor_) {
        return nic_monitor_->SnapshotDescs();
    }
    std::vector<NicDesc> out;
    out.reserve(local_nics_.size());
    for (const auto& d : local_nics_) {
        out.push_back(d.desc);
    }
    return out;
}

Status Node::Start() {
    if (running_.exchange(true)) {
        return Status::Ok();
    }

    ControlMuxConfig mux_cfg{};
    mux_cfg.node_id = config_.node_id;
    if (!config_.tcp_binds.empty()) {
        mux_cfg.binds = config_.tcp_binds;
    } else {
        for (const auto& d : local_nics_) {
            mux_cfg.binds.push_back(
                {d.desc.nic_id, d.desc.eth_name, d.desc.ip, d.desc.ctrl_port});
        }
    }
    if (mux_cfg.binds.empty()) {
        running_.store(false);
        return Status::InvalidArgument("Node::Start requires at least one NIC or tcp_bind");
    }

    nic_monitor_ = std::make_unique<NicMonitor>(config_.nic_poll_ms);
    for (const auto& d : local_nics_) {
        Status st = nic_monitor_->AddDevice(d);
        if (!st.ok()) {
            running_.store(false);
            return st;
        }
    }
    nic_monitor_->SetCallback([this](const NicMonitorEvent& ev) { OnLocalNicEvent(ev); });

    ctrl_mux_ = std::make_unique<ControlMux>(mux_cfg);
    ctrl_mux_->SetLocalTopology(SnapshotLocalNicDescs(), SnapshotLocalMrDescs());
    ctrl_mux_->SetMessageHandler([this](const ControlMessage& msg) { OnControlMessage(msg); });
    ctrl_mux_->SetPeerConnectedCallback([this](const PeerSnapshot& snap) { OnPeerConnected(snap); });

    Status st = ctrl_mux_->Start();
    if (!st.ok()) {
        running_.store(false);
        return st;
    }

    // Backfill bound ports into local_nics_ descriptors if ephemeral ports (0) were requested.
    const auto bound_ports = ctrl_mux_->BoundPorts();
    for (size_t i = 0; i < local_nics_.size() && i < bound_ports.size(); ++i) {
        if (local_nics_[i].desc.ctrl_port == 0 && mux_cfg.binds[i].ip == local_nics_[i].desc.ip) {
            local_nics_[i].desc.ctrl_port = bound_ports[i];
        }
    }
    ctrl_mux_->SetLocalTopology(SnapshotLocalNicDescs(), SnapshotLocalMrDescs());

    if (!local_nics_.empty()) {
        st = nic_monitor_->Start();
        if (!st.ok()) {
            ctrl_mux_->Stop();
            running_.store(false);
            return st;
        }
    }

    if (imm_workers_enabled_) {
        imm_workers_.reserve(local_nics_.size() * imm_shards_per_nic_);
        for (size_t i = 0; i < local_nics_.size(); ++i) {
            for (uint32_t s = 0; s < imm_shards_per_nic_; ++s) {
                imm_workers_.emplace_back(&Node::ImmCqWorkerLoop, this, i, s);
            }
        }
    }

    reaper_stop_.store(false, std::memory_order_release);
    rc_reaper_thread_ = std::thread(&Node::RcReaperLoop, this);
    async_switch_thread_ = std::thread(&Node::AsyncSwitchLoop, this);
    qp_req_thread_ = std::thread(&Node::QpReqWorkerLoop, this);
    probe_thread_ = std::thread(&Node::ProbeAndRebalanceLoop, this);
    return Status::Ok();
}

void Node::Stop() {
    if (!running_.exchange(false)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(probe_sleep_mu_);
        probe_sleep_cv_.notify_all();
    }
    {
        std::lock_guard<std::mutex> lock(async_mu_);
        async_tasks_.clear();
        async_cv_.notify_all();
    }
    {
        std::lock_guard<std::mutex> lock(qp_req_mu_);
        qp_req_tasks_.clear();
        qp_req_cv_.notify_all();
    }
    if (probe_thread_.joinable()) {
        probe_thread_.join();
    }
    if (async_switch_thread_.joinable()) {
        async_switch_thread_.join();
    }
    if (qp_req_thread_.joinable()) {
        qp_req_thread_.join();
    }
    if (nic_monitor_) {
        nic_monitor_->Stop();
    }
    {
        std::lock_guard<std::mutex> lock(reaper_mu_);
        reaper_stop_.store(true, std::memory_order_release);
        reaper_cv_.notify_all();
    }
    if (rc_reaper_thread_.joinable()) {
        rc_reaper_thread_.join();
    }
    for (auto& t : imm_workers_) {
        if (t.joinable()) {
            t.join();
        }
    }
    imm_workers_.clear();

    std::vector<std::shared_ptr<PeerSession>> all_peers;
    {
        std::lock_guard<std::mutex> lock(peers_mu_);
        for (const auto& kv : peers_) {
            all_peers.push_back(kv.second);
        }
        peers_.clear();
    }

    for (const auto& peer : all_peers) {
        std::vector<std::shared_ptr<LogicalQueue>> qs;
        {
            std::lock_guard<std::mutex> plock(peer->mu);
            for (const auto& qkv : peer->queues) {
                qs.push_back(qkv.second);
            }
            peer->queues.clear();
        }
        for (const auto& q : qs) {
            q->Shutdown();
        }
        peer->DestroyProbeResources();
    }

    if (ctrl_mux_) {
        ctrl_mux_->Stop();
    }

    if (dc_plugin_) {
        dc_plugin_->Shutdown();
        dc_plugin_.reset();
    }

    {
        std::lock_guard<std::mutex> lock(imm_routes_mu_);
        for (auto& s : imm_route_slots_) {
            s.route_id.store(0, std::memory_order_relaxed);
            s.owner_q = nullptr;
            s.inbound_log = nullptr;
            s.inbound_log_cap = 0;
            s.qp = nullptr;
            s.fenced = nullptr;
        }
    }
    for (auto& nic_shards : imm_shards_) {
        for (auto& sh : nic_shards) {
            if (sh != nullptr && sh->rcq != nullptr) {
                ibv_destroy_cq(sh->rcq);
                sh->rcq_ex = nullptr;
                sh->rcq = nullptr;
            }
        }
    }
    imm_shards_.clear();

    {
        std::lock_guard<std::mutex> alk(tcp_atomic_mu_);
        DestroyLoopbackAtomicsLocked();
    }

    {
        std::lock_guard<std::mutex> lock(mr_mu_);
        for (auto& kv : local_mrs_) {
            for (auto* m : kv.second.mrs) {
                if (m) ibv_dereg_mr(m);
            }
        }
        local_mrs_.clear();
    }

    for (auto& d : local_nics_) {
        CloseLocalDevice(&d);
    }
    local_nics_.clear();
}

std::shared_ptr<PeerSession> Node::GetOrCreatePeerSession(NodeId peer_id) {
    std::lock_guard<std::mutex> lock(peers_mu_);
    auto it = peers_.find(peer_id);
    if (it != peers_.end()) {
        return it->second;
    }
    auto ps = std::make_shared<PeerSession>(peer_id, local_nics_.size(), config_.health);
    peers_[peer_id] = ps;
    return ps;
}

std::shared_ptr<PeerSession> Node::FindPeerSession(NodeId peer_id) const {
    std::lock_guard<std::mutex> lock(peers_mu_);
    auto it = peers_.find(peer_id);
    return it == peers_.end() ? nullptr : it->second;
}

void Node::OnPeerConnected(const PeerSnapshot& snap) {
    auto peer = GetOrCreatePeerSession(snap.peer_node_id);
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        peer->UpdateRemoteTopologyLocked(snap.remote_nics, snap.remote_mrs);
    }
    SyncPeerDcPaths(peer);
}

Status Node::ConnectPeer(const std::string& seed_ip, uint16_t seed_port, NodeId* peer_id_out) {
    if (!ctrl_mux_) {
        return Status::NotConnected("Node is not started");
    }
    NodeId pid = 0;
    std::vector<NicDesc> remote_nics;
    Status st = ctrl_mux_->ConnectPeer(seed_ip, seed_port, &pid, &remote_nics);
    if (!st.ok()) {
        return st;
    }
    PeerSnapshot snap{};
    if (ctrl_mux_->GetPeerSnapshot(pid, &snap)) {
        OnPeerConnected(snap);
    }
    if (peer_id_out != nullptr) {
        *peer_id_out = pid;
    }
    return Status::Ok();
}

std::vector<NicDesc> Node::GetPeerNicView(NodeId peer_id) const {
    auto peer = FindPeerSession(peer_id);
    if (!peer) {
        return {};
    }
    std::lock_guard<std::mutex> lock(peer->mu);
    return peer->remote_nics;
}

bool Node::LookupPeerRegion(NodeId peer_id, RegId region_id, RemoteRegion* out) const {
    if (out == nullptr) {
        return false;
    }
    auto peer = FindPeerSession(peer_id);
    if (!peer) {
        return false;
    }
    std::lock_guard<std::mutex> lock(peer->mu);
    MrDesc mr{};
    if (!peer->LookupRemoteMrLocked(region_id, &mr)) {
        return false;
    }
    out->base_addr = mr.addr;
    out->size = static_cast<size_t>(mr.size);
    out->region_id = mr.region_id;
    return true;
}

bool Node::ResolveRemoteAddress(NodeId peer_id,
                                uintptr_t remote_addr,
                                size_t length,
                                RegId* region_id_out,
                                uint64_t* offset_out) const {
    auto peer = FindPeerSession(peer_id);
    if (!peer) {
        return false;
    }
    std::lock_guard<std::mutex> lock(peer->mu);
    for (const auto& kv : peer->remote_mrs) {
        const auto& mr = kv.second;
        if (remote_addr >= mr.addr && (remote_addr - mr.addr) <= mr.size &&
            length <= mr.size - (remote_addr - mr.addr)) {
            if (region_id_out != nullptr) *region_id_out = mr.region_id;
            if (offset_out != nullptr) *offset_out = remote_addr - mr.addr;
            return true;
        }
    }
    return false;
}

bool Node::GetPeerDefaultRegion(NodeId peer_id,
                                uint64_t* base_addr_out,
                                uint32_t* rkey0_out) const {
    auto peer = FindPeerSession(peer_id);
    if (!peer) {
        return false;
    }
    std::lock_guard<std::mutex> lock(peer->mu);
    MrDesc mr{};
    if (!peer->LookupRemoteMrLocked(0, &mr)) {
        return false;
    }
    if (base_addr_out != nullptr) *base_addr_out = mr.addr;
    if (rkey0_out != nullptr) *rkey0_out = mr.rkeys.empty() ? 0 : mr.rkeys[0];
    return true;
}

void Node::SetIncomingQueueCallback(IncomingQueueCallback cb) {
    std::lock_guard<std::mutex> lock(cb_mu_);
    incoming_queue_cb_ = std::move(cb);
}

void Node::SetFailoverCallback(FailoverCallback cb) {
    std::lock_guard<std::mutex> lock(cb_mu_);
    failover_cb_ = std::move(cb);
}

void Node::SetRoutingPolicy(RoutingPolicy policy) {
    {
        std::lock_guard<std::mutex> lock(policy_mu_);
        routing_policy_ = std::move(policy);
    }
    std::vector<std::shared_ptr<PeerSession>> all_peers;
    {
        std::lock_guard<std::mutex> lock(peers_mu_);
        all_peers.reserve(peers_.size());
        for (const auto& kv : peers_) {
            all_peers.push_back(kv.second);
        }
    }
    for (const auto& peer : all_peers) {
        SyncPeerDcPaths(peer);
    }
}

void Node::EmitFailoverEvent(const FailoverEvent& ev) {
    FailoverCallback cb;
    {
        std::lock_guard<std::mutex> lock(cb_mu_);
        cb = failover_cb_;
    }
    if (cb) {
        cb(ev);
    }
}

std::shared_ptr<LogicalQueue> Node::GetQueue(NodeId peer_id, QueueId queue_id) const {
    auto peer = FindPeerSession(peer_id);
    if (!peer) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(peer->mu);
    auto it = peer->queues.find(queue_id);
    return it == peer->queues.end() ? nullptr : it->second;
}

// Build candidate list for `RoutingPolicy` by combining LocalNic state, RemoteNic state,
// and 2D PathHealthMonitor[i][j].
static std::vector<PathCandidate> BuildCandidates(
    const std::vector<NicDesc>& local_nics,
    const std::shared_ptr<PeerSession>& peer,
    const RoutingPolicy& policy) {
    std::vector<PathCandidate> out;
    std::lock_guard<std::mutex> lock(peer->mu);
    peer->EnsureMatricesLocked();

    // Count active queues per 2D path for load-aware policies across both RC and DC tiers.
    std::vector<std::vector<uint32_t>> load(
        local_nics.size(), std::vector<uint32_t>(peer->remote_nics.size(), 0));
    for (const auto& kv : peer->queues) {
        if (IsRdmaTier(kv.second->CurrentTier())) {
            PathId p = kv.second->CurrentPath();
            if (p.valid() && static_cast<size_t>(p.local_nic) < load.size() &&
                static_cast<size_t>(p.remote_nic) < load[p.local_nic].size()) {
                load[p.local_nic][p.remote_nic]++;
            }
        }
    }

    for (size_t i = 0; i < local_nics.size(); ++i) {
        for (size_t j = 0; j < peer->remote_nics.size(); ++j) {
            if (policy.allow_path && !policy.allow_path(local_nics[i], peer->remote_nics[j])) {
                continue;
            }
            PathCandidate c{};
            c.path = {static_cast<int16_t>(i), static_cast<int16_t>(j)};
            c.local_rail = local_nics[i].rail_id;
            c.remote_rail = peer->remote_nics[j].rail_id;
            c.local_state = local_nics[i].state;
            c.remote_state = peer->remote_nics[j].state;
            c.health_state = peer->path_health[i][j]->State();
            c.active_queues = load[i][j];
            out.push_back(c);
        }
    }
    return out;
}

static void AdjustCandidateLoad(std::vector<PathCandidate>* candidates,
                                PathId old_path,
                                PathId new_path) {
    if (candidates == nullptr || old_path == new_path) {
        return;
    }
    for (auto& c : *candidates) {
        if (old_path.valid() && c.path == old_path && c.active_queues > 0) {
            c.active_queues--;
        }
        if (new_path.valid() && c.path == new_path) {
            c.active_queues++;
        }
    }
}

Status Node::OpenQueue(NodeId peer_id,
                       std::shared_ptr<LogicalQueue>* out,
                       QueueId explicit_queue_id) {
    if (out == nullptr) {
        return Status::InvalidArgument("OpenQueue requires non-null out");
    }
    auto peer = FindPeerSession(peer_id);
    if (!peer) {
        return Status::NotConnected("PeerSession not connected for node_id=" +
                                    std::to_string(peer_id));
    }

    const QueueId qid = (explicit_queue_id != 0)
                            ? explicit_queue_id
                            : ((static_cast<uint64_t>(config_.node_id) << 32) |
                               next_queue_seq_.fetch_add(1));

    auto q = std::shared_ptr<LogicalQueue>(new LogicalQueue(this, peer, qid));
    Status st = q->InitializeLocalLog();
    if (!st.ok()) {
        return st;
    }

    // Reserve epoch 1 BEFORE inserting into `peer->queues` so background ProbeAndRebalanceLoop
    // never races with initial route establishment!
    (void)q->TryReserveOpenEpoch(1);
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        peer->queues[qid] = q;
    }

    RoutingPolicy pol;
    {
        std::lock_guard<std::mutex> lock(policy_mu_);
        pol = routing_policy_;
    }

    const auto local_descs = SnapshotLocalNicDescs();
    const auto candidates = BuildCandidates(local_descs, peer, pol);
    const PathId chosen = pol.select_path ? pol.select_path(candidates, PathId{}, qid) : PathId{};

    if (chosen.valid()) {
        st = OpenRcBatchOnPath(peer, {q}, {chosen}, {1}, "initial_open", /*is_rebalance=*/false);
        if (st.ok() || q->CurrentEpoch() >= 1) {
            *out = std::move(q);
            return Status::Ok();
        }
    }

    if (config_.enable_tcp_fallback) {
        q->InstallActiveRoute(nullptr, TransportTier::kTcp, PathId{}, 1, "initial_tcp_fallback",
                              /*is_rebalance=*/false);
        *out = std::move(q);
        return Status::Ok();
    }

    q->ClearPendingOpenEpoch(1);
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        peer->queues.erase(qid);
    }
    return Status::AllPathsFailed("Failed to open RDMA or TCP route for LogicalQueue");
}

Status Node::OpenQueueBatch(NodeId peer_id,
                            size_t count,
                            std::vector<std::shared_ptr<LogicalQueue>>* out,
                            QueueId explicit_base_queue_id) {
    if (out == nullptr) {
        return Status::InvalidArgument("OpenQueueBatch requires non-null out");
    }
    out->clear();
    if (count == 0) {
        return Status::Ok();
    }
    auto peer = FindPeerSession(peer_id);
    if (!peer) {
        return Status::NotConnected("PeerSession not connected for node_id=" +
                                    std::to_string(peer_id));
    }

    RoutingPolicy pol;
    {
        std::lock_guard<std::mutex> lock(policy_mu_);
        pol = routing_policy_;
    }

    std::vector<std::shared_ptr<LogicalQueue>> created;
    created.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const QueueId qid = (explicit_base_queue_id != 0)
                                ? (explicit_base_queue_id + i)
                                : ((static_cast<uint64_t>(config_.node_id) << 32) |
                                   next_queue_seq_.fetch_add(1));
        auto q = std::shared_ptr<LogicalQueue>(new LogicalQueue(this, peer, qid));
        Status st = q->InitializeLocalLog();
        if (!st.ok()) {
            return st;
        }
        (void)q->TryReserveOpenEpoch(1);
        created.push_back(std::move(q));
    }

    {
        std::lock_guard<std::mutex> lock(peer->mu);
        for (const auto& q : created) {
            peer->queues[q->queue_id()] = q;
        }
    }

    constexpr size_t kOpenChunk = 64;
    for (size_t off = 0; off < created.size(); off += kOpenChunk) {
        const size_t n = std::min(kOpenChunk, created.size() - off);
        const auto local_descs = SnapshotLocalNicDescs();
        auto candidates = BuildCandidates(local_descs, peer, pol);

        std::vector<std::shared_ptr<LogicalQueue>> rc_qs;
        std::vector<PathId> rc_paths;
        std::vector<uint64_t> rc_epochs;
        rc_qs.reserve(n);
        rc_paths.reserve(n);
        rc_epochs.reserve(n);

        for (size_t i = 0; i < n; ++i) {
            auto& q = created[off + i];
            const PathId chosen =
                pol.select_path ? pol.select_path(candidates, PathId{}, q->queue_id()) : PathId{};
            if (chosen.valid()) {
                AdjustCandidateLoad(&candidates, PathId{}, chosen);
                rc_qs.push_back(q);
                rc_paths.push_back(chosen);
                rc_epochs.push_back(1);
            } else if (config_.enable_tcp_fallback) {
                q->InstallActiveRoute(nullptr, TransportTier::kTcp, PathId{}, 1,
                                      "initial_tcp_fallback", /*is_rebalance=*/false);
            } else {
                return Status::AllPathsFailed("No usable RDMA path in OpenQueueBatch");
            }
        }

        if (!rc_qs.empty()) {
            Status st = OpenRcBatchOnPath(peer, rc_qs, rc_paths, rc_epochs, "initial_batch_open",
                                          /*is_rebalance=*/false);
            if (!st.ok()) {
                if (!config_.enable_tcp_fallback) {
                    return st;
                }
                for (auto& q : rc_qs) {
                    if (q->CurrentEpoch() == 0) {
                        q->InstallActiveRoute(nullptr, TransportTier::kTcp, PathId{}, 1,
                                              "initial_tcp_fallback", /*is_rebalance=*/false);
                    }
                }
            }
        }
    }

    *out = std::move(created);
    return Status::Ok();
}

Status Node::OpenRcBatchOnPath(const std::shared_ptr<PeerSession>& peer,
                               const std::vector<std::shared_ptr<LogicalQueue>>& queues,
                               const std::vector<PathId>& target_paths,
                               const std::vector<uint64_t>& new_epochs,
                               const std::string& reason,
                               bool is_rebalance,
                               uint64_t start_us_override) {
    if (queues.empty() || queues.size() != target_paths.size() ||
        queues.size() != new_epochs.size()) {
        return Status::InvalidArgument("OpenRcBatchOnPath vector size mismatch");
    }

    const uint64_t t0 = start_us_override != 0 ? start_us_override : SteadyUs();
    const auto local_descs = SnapshotLocalNicDescs();
    std::vector<NicDesc> remote_descs;
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        remote_descs = peer->remote_nics;
    }

    QpOpenBatchReq req{};
    req.entries.reserve(queues.size());
    std::vector<std::shared_ptr<LogicalQueue::RcRouteInstance>> local_insts(queues.size());
    std::vector<QpEndpointInfo> local_eps(queues.size());

    auto clear_pending_upto = [&](size_t count) {
        for (size_t k = 0; k < count; ++k) {
            queues[k]->ClearPendingOpenEpoch(new_epochs[k]);
        }
    };

    for (size_t i = 0; i < queues.size(); ++i) {
        if (queues[i]->PendingOpenEpoch() != new_epochs[i]) {
            (void)queues[i]->TryReserveOpenEpoch(new_epochs[i]);
        }
        const PathId path = target_paths[i];
        if (!path.valid() || static_cast<size_t>(path.local_nic) >= local_nics_.size() ||
            static_cast<size_t>(path.remote_nic) >= remote_descs.size()) {
            clear_pending_upto(i + 1);
            return Status::InvalidArgument("Invalid PathId in OpenRcBatchOnPath");
        }
        auto& ldev = local_nics_[path.local_nic];
        const uint32_t imm_shard =
            SelectImmShard(static_cast<size_t>(path.local_nic), queues[i]->queue_id());
        ibv_cq* shared_rcq = imm_shards_[path.local_nic][imm_shard]->rcq;
        const auto& ldesc = local_descs[path.local_nic];
        const auto& rdesc = remote_descs[path.remote_nic];

        auto inst = std::make_shared<LogicalQueue::RcRouteInstance>();
        inst->owner_node = this;
        inst->path_epoch = new_epochs[i];
        inst->path = path;
        inst->imm_shard = static_cast<uint16_t>(imm_shard);
        if (!CreateSingleThreadedSendCq(ldev.ctx, 512, imm_shard, &inst->scq_ex, &inst->scq) ||
            inst->scq == nullptr || shared_rcq == nullptr) {
            clear_pending_upto(i + 1);
            return Status::TransportError("ibv_create_cq failed");
        }

        RcQpCreateAttrs cattrs{};
        cattrs.max_send_wr = 512;
        cattrs.max_recv_wr = imm_workers_enabled_ ? 2048 : 16;
        Status st = CreateFullDuplexRcQp(ldev.pd, inst->scq, shared_rcq, cattrs, &inst->qp);
        if (!st.ok()) {
            clear_pending_upto(i + 1);
            return st;
        }
        st = TransitionRcQpToInit(inst->qp, ldesc.port_num);
        if (!st.ok()) {
            clear_pending_upto(i + 1);
            return st;
        }
        if (imm_workers_enabled_) {
            inst->route_id = RegisterImmRoute(queues[i], inst);
            st = PostImmRecvs(inst->qp, kImmRecvBatchDepth, inst->route_id);
            if (!st.ok()) {
                clear_pending_upto(i + 1);
                return st;
            }
        }

        QpEndpointInfo ep{};
        ep.qpn = inst->qp->qp_num;
        ep.psn = static_cast<uint32_t>((queues[i]->queue_id() * 131u + new_epochs[i] * 17u) &
                                       0xFFFFFFu);
        ep.lid = ldesc.lid;
        ep.port_num = ldesc.port_num;
        ep.gid_index = ldesc.gid_index;
        ep.mtu = ldesc.mtu;
        ep.gid = ldesc.gid;

        QpOpenEntry ent{};
        ent.queue_id = queues[i]->queue_id();
        ent.path_epoch = new_epochs[i];
        ent.src_nic = static_cast<NicId>(path.local_nic);
        ent.dst_nic = static_cast<NicId>(path.remote_nic);
        ent.src_nic_epoch = ldesc.epoch;
        ent.dst_nic_epoch = rdesc.epoch;
        ent.qp = ep;
        ent.inbound_log_addr = reinterpret_cast<uintptr_t>(queues[i]->inbound_log_.data());
        ent.inbound_log_rkeys = queues[i]->inbound_log_rkeys_;
        req.entries.push_back(std::move(ent));

        local_insts[i] = std::move(inst);
        local_eps[i] = ep;
    }

    CtrlOpcode resp_op{};
    std::vector<uint8_t> resp_buf;
    Status rpc_st = ctrl_mux_->SendRequest(peer->peer_node_id, CtrlOpcode::kQpOpenReq,
                                           EncodeQpOpenBatchReq(req), &resp_op, &resp_buf,
                                           config_.health.op_timeout_ms);
    if (!rpc_st.ok()) {
        for (size_t i = 0; i < local_insts.size(); ++i) {
            queues[i]->ClearPendingOpenEpoch(new_epochs[i]);
            local_insts[i].reset();
        }
        return rpc_st;
    }

    QpOpenBatchResp resp{};
    Status dec_st = DecodeQpOpenBatchResp(resp_buf.data(), resp_buf.size(), &resp);
    if (!dec_st.ok() || resp.results.size() != queues.size()) {
        for (size_t i = 0; i < local_insts.size(); ++i) {
            queues[i]->ClearPendingOpenEpoch(new_epochs[i]);
            local_insts[i].reset();
        }
        return Status::TransportError("Malformed kQpOpenResp");
    }

    bool all_ok = true;
    bool topo_updated = false;
    for (size_t i = 0; i < queues.size(); ++i) {
        const auto& res = resp.results[i];
        if (res.has_fresh_nic) {
            std::lock_guard<std::mutex> lock(peer->mu);
            if (peer->ApplyRemoteNicDescLocked(res.fresh_nic)) {
                topo_updated = true;
            }
        }
        if (res.status != QpOpenStatus::kOk) {
            queues[i]->ClearPendingOpenEpoch(new_epochs[i]);
            if (res.status != QpOpenStatus::kStaleEpoch ||
                queues[i]->CurrentEpoch() < new_epochs[i]) {
                all_ok = false;
            }
            local_insts[i].reset();
            continue;
        }

        Status st = TransitionRcQpToRtr(local_insts[i]->qp, local_eps[i], res.qp);
        if (st.ok()) {
            RcQpRtsAttrs rts{};
            rts.sq_psn = local_eps[i].psn;
            rts.timeout = config_.rc_ack_timeout;
            rts.retry_cnt = 2;
            rts.rnr_retry = 7;
            st = TransitionRcQpToRts(local_insts[i]->qp, rts);
        }
        if (!st.ok()) {
            queues[i]->ClearPendingOpenEpoch(new_epochs[i]);
            all_ok = false;
            local_insts[i].reset();
            continue;
        }

        queues[i]->SetRemoteLogInfo(res.inbound_log_addr, res.inbound_log_rkeys);

        auto inst = std::move(local_insts[i]);
        inst->peer_rtr_ready = true;

        (void)ctrl_mux_->SendOneWay(
            peer->peer_node_id, CtrlOpcode::kQpReadyAck,
            EncodeQpReadyAck({queues[i]->queue_id(), new_epochs[i]}));

        const uint64_t dur_us = SteadyUs() - t0;
        if (!is_rebalance && new_epochs[i] > 1) {
            queues[i]->MarkRemoteEpochFenced(new_epochs[i] - 1);
        }
        queues[i]->InstallActiveRoute(std::move(inst), TransportTier::kRdmaRc, target_paths[i],
                                      new_epochs[i], reason, is_rebalance, dur_us);
    }

    if (topo_updated) {
        SyncPeerDcPaths(peer);
    }

    return all_ok ? Status::Ok() : Status::TransportError("One or more QPs rejected in batch open");
}

void Node::HandleQpOpenReq(NodeId src_node, uint64_t corr_id, const QpOpenBatchReq& req) {
    auto peer = GetOrCreatePeerSession(src_node);
    const auto local_descs = SnapshotLocalNicDescs();

    QpOpenBatchResp resp{};
    resp.results.reserve(req.entries.size());
    std::vector<std::shared_ptr<LogicalQueue>> newly_created_queues;
    uint64_t fenced_nic_mask = 0;

    for (const auto& ent : req.entries) {
        QpOpenResult res{};
        res.queue_id = ent.queue_id;
        res.path_epoch = ent.path_epoch;

        // Validate target local NIC state & epoch!
        if (ent.dst_nic >= local_nics_.size() || ent.dst_nic >= local_descs.size()) {
            res.status = QpOpenStatus::kInternalError;
            resp.results.push_back(res);
            continue;
        }

        const auto& ldesc = local_descs[ent.dst_nic];
        if (ldesc.state != NicState::kUp) {
            res.status = QpOpenStatus::kNicDown;
            res.has_fresh_nic = true;
            res.fresh_nic = ldesc;
            resp.results.push_back(res);
            continue;
        }

        // Dedicated lightweight Probe RC QP (not registered in peer->queues).
        if (IsProbeQueueId(ent.queue_id)) {
            auto& ldev = local_nics_[ent.dst_nic];
            ibv_cq* cq = ibv_create_cq(ldev.ctx, 32, nullptr, nullptr, 0);
            ibv_qp* qp = nullptr;
            RcQpCreateAttrs cattrs{};
            cattrs.max_send_wr = 16;
            cattrs.max_recv_wr = 16;
            if (cq == nullptr || !CreateFullDuplexRcQp(ldev.pd, cq, cq, cattrs, &qp).ok() ||
                !TransitionRcQpToInit(qp, ldesc.port_num).ok()) {
                if (qp) ibv_destroy_qp(qp);
                if (cq) ibv_destroy_cq(cq);
                res.status = QpOpenStatus::kInternalError;
                resp.results.push_back(res);
                continue;
            }
            QpEndpointInfo ep{};
            ep.qpn = qp->qp_num;
            ep.psn = 0x55AA00u;
            ep.lid = ldesc.lid;
            ep.port_num = ldesc.port_num;
            ep.gid_index = ldesc.gid_index;
            ep.mtu = ldesc.mtu;
            ep.gid = ldesc.gid;
            if (!TransitionRcQpToRtr(qp, ep, ent.qp).ok()) {
                ibv_destroy_qp(qp);
                ibv_destroy_cq(cq);
                res.status = QpOpenStatus::kInternalError;
                resp.results.push_back(res);
                continue;
            }
            RcQpRtsAttrs rts{};
            rts.sq_psn = ep.psn;
            rts.timeout = config_.rc_ack_timeout;
            (void)TransitionRcQpToRts(qp, rts);

            {
                std::lock_guard<std::mutex> plock(peer->mu);
                peer->EnsureMatricesLocked();
                if (ent.dst_nic < peer->probe_qps.size() &&
                    ent.src_nic < peer->probe_qps[ent.dst_nic].size()) {
                    PeerSession::DestroyOneProbeQp(&peer->probe_qps[ent.dst_nic][ent.src_nic]);
                    peer->probe_qps[ent.dst_nic][ent.src_nic] = {
                        ldesc.epoch, ent.src_nic_epoch, cq, qp};
                }
            }
            res.status = QpOpenStatus::kOk;
            res.qp = ep;
            resp.results.push_back(res);
            continue;
        }

        // Lookup or create symmetric LogicalQueue on Responder!
        std::shared_ptr<LogicalQueue> q;
        bool is_new = false;
        {
            std::lock_guard<std::mutex> plock(peer->mu);
            auto it = peer->queues.find(ent.queue_id);
            if (it != peer->queues.end()) {
                q = it->second;
            }
        }
        if (!q) {
            q = std::shared_ptr<LogicalQueue>(new LogicalQueue(this, peer, ent.queue_id));
            if (!q->InitializeLocalLog().ok()) {
                res.status = QpOpenStatus::kInternalError;
                resp.results.push_back(res);
                continue;
            }
            std::lock_guard<std::mutex> plock(peer->mu);
            auto [it, inserted] = peer->queues.emplace(ent.queue_id, q);
            q = it->second;
            is_new = inserted;
        }

        // Deterministic Symmetric Tie-Breaker & Strict Monotonic Epoch check:
        const uint64_t cur_ep = q->CurrentEpoch();
        const uint64_t pend_ep = q->PendingOpenEpoch();
        if (ent.path_epoch <= cur_ep ||
            (ent.path_epoch <= pend_ep && src_node > config_.node_id)) {
            res.status = QpOpenStatus::kStaleEpoch;
            resp.results.push_back(res);
            continue;
        }

        auto& ldev = local_nics_[ent.dst_nic];
        const uint32_t imm_shard =
            SelectImmShard(static_cast<size_t>(ent.dst_nic), q->queue_id());
        ibv_cq* shared_rcq = imm_shards_[ent.dst_nic][imm_shard]->rcq;
        auto inst = std::make_shared<LogicalQueue::RcRouteInstance>();
        inst->owner_node = this;
        inst->path_epoch = ent.path_epoch;
        inst->peer_rtr_ready = false;  // Unblocked ~100us later by kQpReadyAck!
        inst->path = {static_cast<int16_t>(ent.dst_nic), static_cast<int16_t>(ent.src_nic)};
        inst->imm_shard = static_cast<uint16_t>(imm_shard);
        (void)CreateSingleThreadedSendCq(ldev.ctx, 512, imm_shard, &inst->scq_ex, &inst->scq);

        RcQpCreateAttrs cattrs{};
        cattrs.max_send_wr = 512;
        cattrs.max_recv_wr = imm_workers_enabled_ ? 2048 : 16;
        Status st = (inst->scq && shared_rcq)
                        ? CreateFullDuplexRcQp(ldev.pd, inst->scq, shared_rcq, cattrs, &inst->qp)
                        : Status::TransportError("cq alloc failed");
        if (st.ok()) st = TransitionRcQpToInit(inst->qp, ldesc.port_num);
        if (st.ok() && imm_workers_enabled_) {
            inst->route_id = RegisterImmRoute(q, inst);
            st = PostImmRecvs(inst->qp, kImmRecvBatchDepth, inst->route_id);
        }

        QpEndpointInfo ep{};
        if (st.ok()) {
            ep.qpn = inst->qp->qp_num;
            ep.psn = static_cast<uint32_t>((ent.queue_id * 197u + ent.path_epoch * 31u) &
                                           0xFFFFFFu);
            ep.lid = ldesc.lid;
            ep.port_num = ldesc.port_num;
            ep.gid_index = ldesc.gid_index;
            ep.mtu = ldesc.mtu;
            ep.gid = ldesc.gid;
            st = TransitionRcQpToRtr(inst->qp, ep, ent.qp);
        }
        if (st.ok()) {
            RcQpRtsAttrs rts{};
            rts.sq_psn = ep.psn;
            rts.timeout = config_.rc_ack_timeout;
            rts.retry_cnt = 2;
            rts.rnr_retry = 7;
            st = TransitionRcQpToRts(inst->qp, rts);
        }

        if (!st.ok()) {
            inst.reset();
            res.status = QpOpenStatus::kInternalError;
            resp.results.push_back(res);
            continue;
        }

        q->SetRemoteLogInfo(ent.inbound_log_addr, ent.inbound_log_rkeys);

        const bool is_upgrade = (q->CurrentTier() == TransportTier::kRdmaDc ||
                                 q->CurrentTier() == TransportTier::kTcp);
        if (!is_new && !is_upgrade && ent.path_epoch > 1) {
            int16_t prev_nic = -1;
            int16_t cur_nic = -1;
            q->HardFenceNoDrainForRemote(ent.path_epoch - 1, &prev_nic, &cur_nic);
            if (prev_nic >= 0 && prev_nic < 64) {
                fenced_nic_mask |= (1ULL << static_cast<unsigned>(prev_nic));
            }
            if (cur_nic >= 0 && cur_nic < 64) {
                fenced_nic_mask |= (1ULL << static_cast<unsigned>(cur_nic));
            }
        }
        const PathId rsp_path = inst->path;
        q->InstallActiveRoute(std::move(inst), TransportTier::kRdmaRc, rsp_path, ent.path_epoch,
                              is_upgrade ? "peer_rebalance_rc" : "peer_qp_open", is_upgrade);

        res.status = QpOpenStatus::kOk;
        res.qp = ep;
        res.inbound_log_addr = reinterpret_cast<uintptr_t>(q->inbound_log_.data());
        res.inbound_log_rkeys = q->inbound_log_rkeys_;
        resp.results.push_back(res);

        if (is_new) {
            newly_created_queues.push_back(q);
        }
    }

    for (size_t nic_i = 0; nic_i < local_nics_.size() && nic_i < 64; ++nic_i) {
        if ((fenced_nic_mask & (1ULL << nic_i)) != 0ULL) {
            DrainImmCqBounded(nic_i);
        }
    }

    (void)ctrl_mux_->SendResponse(src_node, CtrlOpcode::kQpOpenResp, corr_id,
                                  EncodeQpOpenBatchResp(resp));

    if (!newly_created_queues.empty()) {
        IncomingQueueCallback cb;
        {
            std::lock_guard<std::mutex> lock(cb_mu_);
            cb = incoming_queue_cb_;
        }
        if (cb) {
            for (auto& q : newly_created_queues) {
                cb(q);
            }
        }
    }
}

void Node::HandleQpReadyAck(NodeId src_node, const QpReadyAckMsg& ack) {
    auto q = GetQueue(src_node, ack.queue_id);
    if (q) {
        q->MarkEpochPeerReady(ack.path_epoch);
    }
}

void Node::HandleQpFence(NodeId src_node, uint64_t corr_id, const QpFenceMsg& msg) {
    auto q = GetQueue(src_node, msg.queue_id);
    if (q) {
        q->HardFenceEpochForRemote(msg.old_path_epoch);
    }
    QpFenceAckMsg ack{msg.queue_id, msg.old_path_epoch, 0};
    (void)ctrl_mux_->SendResponse(src_node, CtrlOpcode::kQpFenceAck, corr_id,
                                  EncodeQpFenceAck(ack));
}

void Node::HandleQpFenceBatch(NodeId src_node, uint64_t corr_id, const QpFenceBatchMsg& msg) {
    uint64_t touched_nic_mask = 0;
    uint32_t fenced_count = 0;
    auto peer = FindPeerSession(src_node);
    if (peer) {
        std::vector<std::pair<std::shared_ptr<LogicalQueue>, uint64_t>> batch;
        batch.reserve(msg.entries.size());
        {
            std::lock_guard<std::mutex> lock(peer->mu);
            for (const auto& ent : msg.entries) {
                auto it = peer->queues.find(ent.queue_id);
                if (it != peer->queues.end() && it->second) {
                    batch.emplace_back(it->second, ent.old_path_epoch);
                }
            }
        }
        for (const auto& item : batch) {
            int16_t prev_nic = -1;
            int16_t cur_nic = -1;
            item.first->HardFenceNoDrainForRemote(item.second, &prev_nic, &cur_nic);
            if (prev_nic >= 0 && prev_nic < 64) {
                touched_nic_mask |= (1ULL << static_cast<unsigned>(prev_nic));
            }
            if (cur_nic >= 0 && cur_nic < 64) {
                touched_nic_mask |= (1ULL << static_cast<unsigned>(cur_nic));
            }
            ++fenced_count;
        }
    }
    for (size_t nic_i = 0; nic_i < local_nics_.size() && nic_i < 64; ++nic_i) {
        if ((touched_nic_mask & (1ULL << nic_i)) != 0ULL) {
            DrainImmCqBounded(nic_i);
        }
    }
    QpFenceBatchAckMsg ack{fenced_count, 0};
    (void)ctrl_mux_->SendResponse(src_node, CtrlOpcode::kQpFenceBatchAck, corr_id,
                                  EncodeQpFenceBatchAck(ack));
}

void Node::DestroyLoopbackAtomicsLocked() {
    for (auto& eng : loopback_atomics_) {
        if (eng.qp != nullptr) {
            ibv_destroy_qp(eng.qp);
            eng.qp = nullptr;
        }
        if (eng.cq != nullptr) {
            ibv_destroy_cq(eng.cq);
            eng.cq = nullptr;
        }
        if (eng.bounce_mr != nullptr) {
            ibv_dereg_mr(eng.bounce_mr);
            eng.bounce_mr = nullptr;
        }
        if (eng.bounce_u64 != nullptr) {
            std::free(eng.bounce_u64);
            eng.bounce_u64 = nullptr;
        }
        eng.nic_epoch = 0;
    }
    loopback_atomics_.clear();
}

int Node::SelectHealthyLoopbackNicLocked() const {
    if (local_nics_.empty()) {
        return -1;
    }
    const auto local_descs = SnapshotLocalNicDescs();
    const size_t n = std::min(local_nics_.size(), local_descs.size());
    if (n == 0) {
        return -1;
    }

    // Prefer the local HCA currently terminating active responder RDMA queues from healthy
    // peers so HCA loopback atomics serialize inside the exact same ASIC atomic cache
    // (`IBV_ATOMIC_HCA`) as concurrent 1-sided RDMA initiators.
    std::vector<uint32_t> active_rdma_on_nic(n, 0);
    {
        std::vector<std::shared_ptr<PeerSession>> all_peers;
        {
            std::lock_guard<std::mutex> lock(peers_mu_);
            all_peers.reserve(peers_.size());
            for (const auto& kv : peers_) {
                all_peers.push_back(kv.second);
            }
        }
        for (const auto& p : all_peers) {
            if (!p) continue;
            std::lock_guard<std::mutex> plk(p->mu);
            for (const auto& qkv : p->queues) {
                if (!qkv.second || !IsRdmaTier(qkv.second->CurrentTier())) continue;
                const PathId path = qkv.second->CurrentPath();
                if (path.local_nic >= 0 && static_cast<size_t>(path.local_nic) < n) {
                    active_rdma_on_nic[static_cast<size_t>(path.local_nic)]++;
                }
            }
        }
    }

    int best_active = -1;
    uint32_t best_count = 0;
    int first_up = -1;
    for (size_t i = 0; i < n; ++i) {
        if (local_descs[i].state != NicState::kUp || local_nics_[i].ctx == nullptr ||
            local_nics_[i].pd == nullptr) {
            continue;
        }
        if (first_up < 0) {
            first_up = static_cast<int>(i);
        }
        if (active_rdma_on_nic[i] > best_count) {
            best_count = active_rdma_on_nic[i];
            best_active = static_cast<int>(i);
        }
    }
    return best_active >= 0 ? best_active : first_up;
}

bool Node::EnsureLoopbackQpLocked(size_t nic_idx, const NicDesc& ldesc) {
    if (nic_idx >= local_nics_.size() || ldesc.state != NicState::kUp) {
        return false;
    }
    if (loopback_atomics_.size() < local_nics_.size()) {
        loopback_atomics_.resize(local_nics_.size());
    }
    auto& eng = loopback_atomics_[nic_idx];
    if (eng.qp != nullptr && eng.cq != nullptr && eng.bounce_mr != nullptr &&
        eng.nic_epoch == ldesc.epoch) {
        return true;
    }

    if (eng.qp != nullptr) {
        ibv_destroy_qp(eng.qp);
        eng.qp = nullptr;
    }
    if (eng.cq != nullptr) {
        ibv_destroy_cq(eng.cq);
        eng.cq = nullptr;
    }

    auto& ldev = local_nics_[nic_idx];
    if (eng.bounce_u64 == nullptr) {
        void* raw = nullptr;
        if (posix_memalign(&raw, 64, 64) != 0 || raw == nullptr) {
            return false;
        }
        std::memset(raw, 0, 64);
        eng.bounce_u64 = static_cast<uint64_t*>(raw);
    }
    if (eng.bounce_mr == nullptr) {
        eng.bounce_mr = ibv_reg_mr(ldev.pd, eng.bounce_u64, 64, IBV_ACCESS_LOCAL_WRITE);
        if (eng.bounce_mr == nullptr) {
            return false;
        }
    }

    eng.cq = ibv_create_cq(ldev.ctx, 16, nullptr, nullptr, 0);
    if (eng.cq == nullptr) {
        return false;
    }

    RcQpCreateAttrs cattrs{};
    cattrs.max_send_wr = 16;
    cattrs.max_recv_wr = 4;
    if (!CreateFullDuplexRcQp(ldev.pd, eng.cq, eng.cq, cattrs, &eng.qp).ok() ||
        !TransitionRcQpToInit(eng.qp, ldesc.port_num).ok()) {
        if (eng.qp != nullptr) {
            ibv_destroy_qp(eng.qp);
            eng.qp = nullptr;
        }
        ibv_destroy_cq(eng.cq);
        eng.cq = nullptr;
        return false;
    }

    QpEndpointInfo ep{};
    ep.qpn = eng.qp->qp_num;
    ep.psn = static_cast<uint32_t>((0x3A5C00u + nic_idx * 97u + ldesc.epoch * 13u) & 0xFFFFFFu);
    ep.lid = ldesc.lid;
    ep.port_num = ldesc.port_num;
    ep.gid_index = ldesc.gid_index;
    ep.mtu = ldesc.mtu;
    ep.gid = ldesc.gid;

    RcQpRtsAttrs rts{};
    rts.sq_psn = ep.psn;
    rts.timeout = 8;  // ~1 ms local loopback timeout
    rts.retry_cnt = 1;
    rts.rnr_retry = 1;
    if (!TransitionRcQpToRtr(eng.qp, ep, ep).ok() || !TransitionRcQpToRts(eng.qp, rts).ok()) {
        ibv_destroy_qp(eng.qp);
        eng.qp = nullptr;
        ibv_destroy_cq(eng.cq);
        eng.cq = nullptr;
        return false;
    }

    eng.nic_epoch = ldesc.epoch;
    return true;
}

Status Node::ExecuteLoopbackCasLocked(size_t nic_idx,
                                      RegId region_id,
                                      uint64_t offset,
                                      uint64_t expected,
                                      uint64_t desired,
                                      uint64_t* old_out) {
    if (old_out == nullptr) {
        return Status::InvalidArgument("Loopback CAS requires non-null old_out");
    }
    LocalMrRecord mr{};
    if (!LookupLocalMrById(region_id, &mr) || nic_idx >= mr.rkeys.size() ||
        mr.rkeys[nic_idx] == 0) {
        return Status::NotSupported("Region not registered on local RDMA NIC");
    }
    if (offset > mr.size || sizeof(uint64_t) > mr.size - offset) {
        return Status::OutOfBounds("CAS range exceeds registered region");
    }
    const uint64_t remote_addr = reinterpret_cast<uintptr_t>(mr.addr) + offset;
    if ((remote_addr & (alignof(uint64_t) - 1u)) != 0) {
        return Status::InvalidArgument("CAS target must be 8-byte aligned");
    }

    const auto local_descs = SnapshotLocalNicDescs();
    if (nic_idx >= local_descs.size() || !EnsureLoopbackQpLocked(nic_idx, local_descs[nic_idx])) {
        return Status::TransportError("Loopback QP unavailable");
    }

    auto& eng = loopback_atomics_[nic_idx];
    *eng.bounce_u64 = 0;

    ibv_sge sge{reinterpret_cast<uintptr_t>(eng.bounce_u64), sizeof(uint64_t),
                eng.bounce_mr->lkey};
    ibv_send_wr wr{};
    ibv_send_wr* bad_wr = nullptr;
    wr.wr_id = 1;
    wr.sg_list = &sge;
    wr.num_sge = 1;
    wr.opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
    wr.send_flags = IBV_SEND_SIGNALED;
    wr.wr.atomic.remote_addr = remote_addr;
    wr.wr.atomic.rkey = mr.rkeys[nic_idx];
    wr.wr.atomic.compare_add = expected;
    wr.wr.atomic.swap = desired;

    if (ibv_post_send(eng.qp, &wr, &bad_wr) != 0) {
        ibv_destroy_qp(eng.qp);
        eng.qp = nullptr;
        return Status::TransportError("Loopback CAS ibv_post_send failed");
    }

    ibv_wc wc{};
    const uint64_t deadline_us = SteadyUs() + 50000ULL;
    int n = 0;
    while ((n = ibv_poll_cq(eng.cq, 1, &wc)) == 0) {
        if (SteadyUs() >= deadline_us) {
            break;
        }
#if defined(__x86_64__) || defined(_M_X64)
        __builtin_ia32_pause();
#endif
    }
    if (n <= 0 || wc.status != IBV_WC_SUCCESS) {
        ibv_destroy_qp(eng.qp);
        eng.qp = nullptr;
        return Status::TransportError("Loopback CAS completion failed");
    }

    const uint64_t observed = *eng.bounce_u64;
    if (!IsCasUid(expected) && IsCasUid(observed)) {
        // Because `!IsCasUid(expected)` and `IsCasUid(observed)` are disjoint, the hardware
        // CAS left memory untouched while atomically observing the in-flight 2-phase CasUid.
        return Status::Again("CAS target temporarily claimed by in-flight 2-phase CAS UID");
    }
    *old_out = observed;
    return Status::Ok();
}

Status Node::ExecuteLoopbackFaaLocked(size_t nic_idx,
                                      RegId region_id,
                                      uint64_t offset,
                                      uint64_t add_val,
                                      uint64_t* old_out) {
    if (old_out == nullptr) {
        return Status::InvalidArgument("Loopback FAA requires non-null old_out");
    }
    LocalMrRecord mr{};
    if (!LookupLocalMrById(region_id, &mr) || nic_idx >= mr.rkeys.size() ||
        mr.rkeys[nic_idx] == 0) {
        return Status::NotSupported("Region not registered on local RDMA NIC");
    }
    if (offset > mr.size || sizeof(uint64_t) > mr.size - offset) {
        return Status::OutOfBounds("FAA range exceeds registered region");
    }
    const uintptr_t target_addr = reinterpret_cast<uintptr_t>(mr.addr) + offset;
    if ((target_addr & (alignof(uint64_t) - 1u)) != 0) {
        return Status::InvalidArgument("FAA target must be 8-byte aligned");
    }

    uint64_t cur = __atomic_load_n(reinterpret_cast<const uint64_t*>(target_addr),
                                   __ATOMIC_RELAXED);
    for (int iter = 0; iter < 1024; ++iter) {
        if (IsCasUid(cur)) {
            return Status::Again("FAA target temporarily claimed by in-flight 2-phase CAS UID");
        }
        uint64_t observed = 0;
        Status cst = ExecuteLoopbackCasLocked(nic_idx, region_id, offset, cur, cur + add_val,
                                              &observed);
        if (!cst.ok()) {
            return cst;
        }
        if (observed == cur) {
            *old_out = cur;
            return Status::Ok();
        }
        cur = observed;
    }
    return Status::Again("Loopback FAA contention retry budget exceeded");
}

void Node::HardFenceAllPeerRcQueues() {
    std::vector<std::shared_ptr<PeerSession>> all_peers;
    {
        std::lock_guard<std::mutex> lock(peers_mu_);
        all_peers.reserve(peers_.size());
        for (const auto& kv : peers_) {
            all_peers.push_back(kv.second);
        }
    }
    uint64_t touched_nic_mask = 0;
    for (const auto& p : all_peers) {
        if (!p) continue;
        std::vector<std::shared_ptr<LogicalQueue>> qs;
        {
            std::lock_guard<std::mutex> plk(p->mu);
            qs.reserve(p->queues.size());
            for (const auto& qkv : p->queues) {
                if (qkv.second) qs.push_back(qkv.second);
            }
        }
        for (const auto& lq : qs) {
            int16_t prev_nic = -1;
            int16_t cur_nic = -1;
            lq->HardFenceNoDrainForRemote(UINT64_MAX, &prev_nic, &cur_nic);
            if (prev_nic >= 0 && prev_nic < 64) {
                touched_nic_mask |= (1ULL << static_cast<unsigned>(prev_nic));
            }
            if (cur_nic >= 0 && cur_nic < 64) {
                touched_nic_mask |= (1ULL << static_cast<unsigned>(cur_nic));
            }
        }
    }
    for (size_t nic_i = 0; nic_i < local_nics_.size() && nic_i < 64; ++nic_i) {
        if ((touched_nic_mask & (1ULL << nic_i)) != 0ULL) {
            DrainImmCqBounded(nic_i);
        }
    }
}

void Node::HandleMrSync(NodeId src_node, const MrSyncMsg& msg) {
    auto peer = GetOrCreatePeerSession(src_node);
    std::lock_guard<std::mutex> lock(peer->mu);
    if (msg.is_register) {
        peer->remote_mrs[msg.mr.region_id] = msg.mr;
    } else {
        peer->remote_mrs.erase(msg.mr.region_id);
    }
}

void Node::HandleTcpRmaRequest(const ControlMessage& msg) {
    TcpRmaWireReq req{};
    TcpRmaWireResp resp{};
    Status st = DecodeTcpRmaReq(msg.payload.data(), msg.payload.size(), &req);
    if (!st.ok()) {
        resp.status_code = static_cast<uint32_t>(st.code());
        (void)ctrl_mux_->SendResponse(msg.src_node_id, CtrlOpcode::kTcpRmaResp, msg.corr_id,
                                      EncodeTcpRmaResp(resp));
        return;
    }

    auto q = GetQueue(msg.src_node_id, req.queue_id);
    const uint32_t table_imm = q ? 0u : req.imm_tag;

    auto record_queue_inbound_log = [&](uint64_t cas_old) {
        if (req.imm_tag == 0 || !q) return;
        const uint16_t slot = UnpackImmSlot(req.imm_tag);
        const uint16_t ts = UnpackImmTimestamp(req.imm_tag);
        if (slot < q->inbound_log_.size()) {
            q->inbound_log_[slot].time_stamp = ts;
            q->inbound_log_[slot].cas_old_value = cas_old;
            __atomic_store_n(&q->inbound_log_[slot].finished, static_cast<uint16_t>(1),
                             __ATOMIC_RELEASE);
        }
    };

    auto record_table_inbound_log = [&](uint64_t cas_old) {
        if (table_imm == 0 || !tcp_regions_) return;
        CompletionLogSlot* slots = tcp_regions_->LogBuffer(req.queue_id);
        const uint16_t slot = UnpackImmSlot(table_imm);
        const uint16_t ts = UnpackImmTimestamp(table_imm);
        if (slots != nullptr && slot < kDefaultLogSlots) {
            slots[slot].time_stamp = ts;
            slots[slot].cas_old_value = cas_old;
            __atomic_store_n(&slots[slot].finished, static_cast<uint16_t>(1), __ATOMIC_RELEASE);
        }
    };

    switch (msg.opcode) {
        case CtrlOpcode::kTcpRmaRead: {
            resp.data.resize(req.length);
            st = tcp_regions_->Read(req.region_id, req.remote_offset, resp.data.data(), req.length);
            if (!st.ok()) resp.data.clear();
            break;
        }
        case CtrlOpcode::kTcpRmaWrite: {
            st = tcp_regions_->Write(req.region_id, req.remote_offset, req.data.data(),
                                     static_cast<uint32_t>(req.data.size()), req.queue_id,
                                     table_imm);
            if (st.ok()) record_queue_inbound_log(0);
            break;
        }
        case CtrlOpcode::kTcpRmaCas: {
            std::lock_guard<std::mutex> alk(tcp_atomic_mu_);
            if (q && q->CurrentTier() == TransportTier::kTcp) {
                q->HardFenceEpochForRemote(UINT64_MAX);
            }
            uint64_t old_v = 0;
            bool used_loopback = false;
            const int lb_nic = SelectHealthyLoopbackNicLocked();
            if (lb_nic >= 0) {
                Status lbst = ExecuteLoopbackCasLocked(
                    static_cast<size_t>(lb_nic), req.region_id, req.remote_offset,
                    req.compare_or_arg, req.swap_or_add, &old_v);
                if (lbst.code() != StatusCode::kTransportError &&
                    lbst.code() != StatusCode::kNotSupported) {
                    st = lbst;
                    used_loopback = true;
                    if (st.ok()) {
                        record_table_inbound_log(old_v);
                    }
                }
            }
            if (!used_loopback) {
                if (lb_nic < 0) {
                    HardFenceAllPeerRcQueues();
                }
                st = tcp_regions_->CompareAndSwap(req.region_id, req.remote_offset,
                                                  req.compare_or_arg, req.swap_or_add, &old_v,
                                                  req.queue_id, table_imm);
            }
            resp.atomic_old_value = old_v;
            if (st.ok()) record_queue_inbound_log(old_v);
            break;
        }
        case CtrlOpcode::kTcpRmaFaa: {
            std::lock_guard<std::mutex> alk(tcp_atomic_mu_);
            if (q && q->CurrentTier() == TransportTier::kTcp) {
                q->HardFenceEpochForRemote(UINT64_MAX);
            }
            uint64_t old_v = 0;
            bool used_loopback = false;
            const int lb_nic = SelectHealthyLoopbackNicLocked();
            if (lb_nic >= 0) {
                Status lbst = ExecuteLoopbackFaaLocked(
                    static_cast<size_t>(lb_nic), req.region_id, req.remote_offset, req.swap_or_add,
                    &old_v);
                if (lbst.code() != StatusCode::kTransportError &&
                    lbst.code() != StatusCode::kNotSupported) {
                    st = lbst;
                    used_loopback = true;
                    if (st.ok()) {
                        record_table_inbound_log(old_v);
                    }
                }
            }
            if (!used_loopback) {
                if (lb_nic < 0) {
                    HardFenceAllPeerRcQueues();
                }
                st = tcp_regions_->FetchAndAdd(req.region_id, req.remote_offset, req.swap_or_add,
                                               &old_v, req.queue_id, table_imm);
            }
            resp.atomic_old_value = old_v;
            if (st.ok()) record_queue_inbound_log(old_v);
            break;
        }
        case CtrlOpcode::kTcpRmaReadLog: {
            DrainAllImmCqs();
            const size_t slots = kDefaultLogSlots;
            resp.data.resize(slots * sizeof(CompletionLogSlot), 0);
            if (q) {
                const size_t copy_n = std::min(slots, q->inbound_log_.size());
                std::memcpy(resp.data.data(), q->inbound_log_.data(),
                            copy_n * sizeof(CompletionLogSlot));
                st = Status::Ok();
            } else {
                st = tcp_regions_->ReadCompletionLog(
                    req.queue_id, reinterpret_cast<CompletionLogSlot*>(resp.data.data()), slots);
            }
            break;
        }
        default:
            st = Status::NotSupported("Unknown TCP RMA opcode");
            break;
    }

    resp.status_code = static_cast<uint32_t>(st.code());
    (void)ctrl_mux_->SendResponse(msg.src_node_id, CtrlOpcode::kTcpRmaResp, msg.corr_id,
                                  EncodeTcpRmaResp(resp));
}

void Node::OnControlMessage(const ControlMessage& msg) {
    switch (msg.opcode) {
        case CtrlOpcode::kNicEvent: {
            NicEventMsg ev{};
            if (DecodeNicEvent(msg.payload.data(), msg.payload.size(), &ev).ok()) {
                std::lock_guard<std::mutex> lk(qp_req_mu_);
                qp_req_tasks_.push_back([this, ev]() { HandleRemoteNicEvent(ev); });
                qp_req_cv_.notify_one();
            }
            break;
        }
        case CtrlOpcode::kQpOpenReq: {
            QpOpenBatchReq req{};
            if (DecodeQpOpenBatchReq(msg.payload.data(), msg.payload.size(), &req).ok()) {
                const NodeId src = msg.src_node_id;
                const uint64_t cid = msg.corr_id;
                std::lock_guard<std::mutex> lk(qp_req_mu_);
                qp_req_tasks_.push_back(
                    [this, src, cid, req = std::move(req)]() { HandleQpOpenReq(src, cid, req); });
                qp_req_cv_.notify_one();
            }
            break;
        }
        case CtrlOpcode::kQpReadyAck: {
            QpReadyAckMsg ack{};
            if (DecodeQpReadyAck(msg.payload.data(), msg.payload.size(), &ack).ok()) {
                HandleQpReadyAck(msg.src_node_id, ack);
            }
            break;
        }
        case CtrlOpcode::kQpFence: {
            QpFenceMsg f{};
            if (DecodeQpFence(msg.payload.data(), msg.payload.size(), &f).ok()) {
                HandleQpFence(msg.src_node_id, msg.corr_id, f);
            }
            break;
        }
        case CtrlOpcode::kQpFenceBatch: {
            QpFenceBatchMsg fb{};
            if (DecodeQpFenceBatch(msg.payload.data(), msg.payload.size(), &fb).ok()) {
                HandleQpFenceBatch(msg.src_node_id, msg.corr_id, fb);
            }
            break;
        }
        case CtrlOpcode::kMrSync: {
            MrSyncMsg m{};
            if (DecodeMrSync(msg.payload.data(), msg.payload.size(), &m).ok()) {
                HandleMrSync(msg.src_node_id, m);
            }
            break;
        }
        case CtrlOpcode::kTcpRmaRead:
        case CtrlOpcode::kTcpRmaWrite:
        case CtrlOpcode::kTcpRmaCas:
        case CtrlOpcode::kTcpRmaFaa:
        case CtrlOpcode::kTcpRmaReadLog:
            HandleTcpRmaRequest(msg);
            break;
        default:
            break;
    }
}

void Node::AsyncSwitchLoop() {
    while (running_.load(std::memory_order_acquire)) {
        std::function<void()> fn;
        {
            std::unique_lock<std::mutex> lock(async_mu_);
            async_cv_.wait(lock, [&]() {
                return !running_.load(std::memory_order_acquire) || !async_tasks_.empty();
            });
            if (!running_.load(std::memory_order_acquire)) {
                break;
            }
            fn = std::move(async_tasks_.front());
            async_tasks_.pop_front();
        }
        if (fn) {
            fn();
        }
    }
}

void Node::EnqueueAsyncTask(std::function<void()> task) {
    if (!running_.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(async_mu_);
    async_tasks_.push_back(std::move(task));
    async_cv_.notify_one();
}

void Node::QpReqWorkerLoop() {
    while (running_.load(std::memory_order_acquire)) {
        std::function<void()> fn;
        {
            std::unique_lock<std::mutex> lock(qp_req_mu_);
            qp_req_cv_.wait(lock, [&]() {
                return !running_.load(std::memory_order_acquire) || !qp_req_tasks_.empty();
            });
            if (!running_.load(std::memory_order_acquire)) {
                break;
            }
            fn = std::move(qp_req_tasks_.front());
            qp_req_tasks_.pop_front();
        }
        if (fn) {
            fn();
        }
    }
}

void Node::RetireRcRouteAsync(std::shared_ptr<LogicalQueue::RcRouteInstance> inst) {
    if (!inst) {
        return;
    }
    std::lock_guard<std::mutex> lock(reaper_mu_);
    if (reaper_stop_.load(std::memory_order_acquire) || !rc_reaper_thread_.joinable()) {
        inst.reset();
        return;
    }
    rc_reap_queue_.push_back(std::move(inst));
    reaper_cv_.notify_one();
}

void Node::RcReaperLoop() {
    while (true) {
        std::shared_ptr<LogicalQueue::RcRouteInstance> inst;
        {
            std::unique_lock<std::mutex> lock(reaper_mu_);
            reaper_cv_.wait(lock, [&]() {
                return reaper_stop_.load(std::memory_order_acquire) || !rc_reap_queue_.empty();
            });
            if (rc_reap_queue_.empty() && reaper_stop_.load(std::memory_order_acquire)) {
                break;
            }
            inst = std::move(rc_reap_queue_.front());
            rc_reap_queue_.pop_front();
        }
        inst.reset();
    }
}

void Node::RebuildDcQueuesInBatches(const std::shared_ptr<PeerSession>& peer,
                                    std::vector<std::shared_ptr<LogicalQueue>> queues,
                                    const std::string& reason) {
    if (!peer || queues.empty() || !running_.load() ||
        !config_.dc_bridge.enable_bg_rc_rebuild) {
        return;
    }

    // Let smaller NodeId lead background DC -> RC upgrade so both peers don't
    // redundantly allocate competing RC QPs for the same LogicalQueues.
    if (config_.node_id > peer->peer_node_id) {
        const uint32_t wait_ms = std::min<uint32_t>(
            5000, std::max<uint32_t>(200, static_cast<uint32_t>(queues.size()) * 8));
        std::unique_lock<std::mutex> slk(peer->switch_mu);
        peer->switch_cv.wait_for(slk, std::chrono::milliseconds(wait_ms), [&]() {
            if (!running_.load()) return true;
            for (const auto& q : queues) {
                if (q && q->CurrentTier() == TransportTier::kRdmaDc) {
                    return false;
                }
            }
            return true;
        });
    }

    RoutingPolicy pol;
    {
        std::lock_guard<std::mutex> lock(policy_mu_);
        pol = routing_policy_;
    }

    const size_t batch_cap = config_.dc_bridge.rc_rebuild_batch_size > 0
                                 ? config_.dc_bridge.rc_rebuild_batch_size
                                 : 32;

    size_t offset = 0;
    while (offset < queues.size() && running_.load()) {
        const auto local_descs = SnapshotLocalNicDescs();
        auto candidates = BuildCandidates(local_descs, peer, pol);

        std::vector<std::shared_ptr<LogicalQueue>> batch_q;
        std::vector<PathId> batch_paths;
        std::vector<uint64_t> batch_epochs;
        batch_q.reserve(batch_cap);
        batch_paths.reserve(batch_cap);
        batch_epochs.reserve(batch_cap);

        while (offset < queues.size() && batch_q.size() < batch_cap) {
            auto& q = queues[offset++];
            if (!q || q->CurrentTier() != TransportTier::kRdmaDc) {
                continue;
            }
            const PathId cur_p = q->CurrentPath();
            const PathId target =
                pol.select_path ? pol.select_path(candidates, cur_p, q->queue_id()) : cur_p;
            if (!target.valid()) {
                continue;
            }
            AdjustCandidateLoad(&candidates, cur_p, target);
            batch_q.push_back(q);
            batch_paths.push_back(target);
            batch_epochs.push_back(q->CurrentEpoch() + 1);
        }

        if (!batch_q.empty()) {
            (void)OpenRcBatchOnPath(peer, batch_q, batch_paths, batch_epochs, reason,
                                    /*is_rebalance=*/true);
        }
    }
}

// ==================== Fast-Path Bilateral NIC Event Handlers ====================

void Node::OnLocalNicEvent(const NicMonitorEvent& ev) {
    NicDesc broadcast_desc = ev.desc;
    if (ev.new_state == NicState::kDown) {
        broadcast_desc.dct_num = 0;
    } else if (dc_plugin_) {
        uint32_t fresh_dct = 0;
        if (dc_plugin_->RefreshLocalNic(ev.nic_id, ev.desc, &fresh_dct).ok()) {
            broadcast_desc.dct_num = fresh_dct;
            if (nic_monitor_) {
                nic_monitor_->UpdateDctNum(ev.nic_id, fresh_dct);
            }
            if (ev.nic_id < local_nics_.size()) {
                local_nics_[ev.nic_id].desc.dct_num = fresh_dct;
            }
        }
    }

    // 1) Drain dead NIC's inbound IMM CQ (< 2us ring read) BEFORE broadcasting kNicEvent(kDown)
    //    so by the time peers receive kNicEvent(kDown), this dead port's inbound CompletionLog
    //    is 100% finalized with zero mlx5 firmware ioctl delay!
    if (ev.new_state == NicState::kDown) {
        DrainImmCqBounded(ev.nic_id);
    }
    if (ctrl_mux_) {
        ctrl_mux_->SetLocalTopology(SnapshotLocalNicDescs(), SnapshotLocalMrDescs());
        if (ev.new_state == NicState::kDown) {
            ctrl_mux_->RetireSubflowsForFault(static_cast<int>(ev.nic_id), "");
        }
        NicEventMsg wire{};
        wire.node_id = config_.node_id;
        wire.nic_id = ev.nic_id;
        wire.new_state = ev.new_state;
        wire.nic_epoch = ev.epoch;
        wire.alive_mask = ev.alive_mask;
        wire.desc = broadcast_desc;
        if (!(config_.disable_bilateral_push && ev.new_state == NicState::kDown)) {
            ctrl_mux_->BroadcastToAllPeers(CtrlOpcode::kNicEvent, EncodeNicEvent(wire));
        }
        if (ev.new_state == NicState::kUp) {
            EnqueueAsyncTask([this]() {
                if (ctrl_mux_) ctrl_mux_->ReplenishAllSubflows();
            });
        }
    }

    std::vector<std::shared_ptr<PeerSession>> all_peers;
    {
        std::lock_guard<std::mutex> lock(peers_mu_);
        for (const auto& kv : peers_) {
            all_peers.push_back(kv.second);
        }
    }

    if (ev.new_state == NicState::kDown) {
        const int16_t broken_local = static_cast<int16_t>(ev.nic_id);
        RoutingPolicy pol;
        {
            std::lock_guard<std::mutex> lock(policy_mu_);
            pol = routing_policy_;
        }
        const auto local_descs = SnapshotLocalNicDescs();

        // 2) Switch affected queues FIRST using already-live backup routes, before tearing down
        //    dead-NIC DC AHs in the background!
        for (const auto& peer : all_peers) {
            std::vector<std::shared_ptr<LogicalQueue>> affected;
            {
                std::lock_guard<std::mutex> plock(peer->mu);
                peer->EnsureMatricesLocked();
                if (ev.nic_id < peer->path_health.size()) {
                    for (auto& hm : peer->path_health[ev.nic_id]) {
                        if (hm) hm->TripImmediately();
                    }
                }
                for (const auto& kv : peer->queues) {
                    const auto& q = kv.second;
                    if (IsRdmaTier(q->CurrentTier()) &&
                        q->CurrentPath().local_nic == broken_local) {
                        affected.push_back(q);
                    }
                }
            }
            if (affected.empty()) {
                continue;
            }

            const std::string rsn = "local_nic_down:" + ev.trigger;
            if (ShouldUseDcBridge(affected.size())) {
                const uint64_t t0 = SteadyUs();
                auto candidates = BuildCandidates(local_descs, peer, pol);
                std::vector<std::shared_ptr<LogicalQueue>> bridged_dc;
                bool any_unbridged = false;

                peer->batch_switch_inflight.fetch_add(1);
                struct DcPlanItem {
                    std::shared_ptr<LogicalQueue> q;
                    PathId next_path;
                    uint64_t old_ep = 0;
                };
                std::vector<DcPlanItem> dc_plan;
                std::vector<std::pair<std::shared_ptr<LogicalQueue>, uint64_t>> fence_targets;
                dc_plan.reserve(affected.size());
                fence_targets.reserve(affected.size());

                // Soft-or-hard fence local dead-NIC QPs in ~50ns for idle QPs while tracking
                // which QPs actually had unacknowledged WQEs in flight at fault time.
                std::vector<uint8_t> had_inflight(affected.size(), 0);
                for (size_t qi = 0; qi < affected.size(); ++qi) {
                    if (affected[qi]->CurrentPath().local_nic == broken_local) {
                        had_inflight[qi] =
                            affected[qi]->FenceCurrentRcAndCheckInflight() ? 1u : 0u;
                    }
                }

                for (size_t qi = 0; qi < affected.size(); ++qi) {
                    const auto& q = affected[qi];
                    const PathId cur_p = q->CurrentPath();
                    if (cur_p.local_nic != broken_local) {
                        continue;
                    }
                    const PathId next_path =
                        pol.select_path ? pol.select_path(candidates, cur_p, q->queue_id())
                                        : PathId{};
                    if (next_path.valid() && EnsurePeerDcPath(peer, next_path)) {
                        AdjustCandidateLoad(&candidates, cur_p, next_path);
                        const uint64_t old_ep = q->CurrentEpoch();
                        dc_plan.push_back({q, next_path, old_ep});
                        if (q->CurrentTier() == TransportTier::kRdmaRc && old_ep > 0) {
                            if (had_inflight[qi] != 0u) {
                                fence_targets.emplace_back(q, old_ep);
                            } else {
                                // Idle QP had zero unacknowledged WQEs in flight when fenced.
                                q->MarkRemoteEpochFenced(old_ep);
                            }
                        }
                    } else {
                        q->FenceCurrentRcImmediately();
                        any_unbridged = true;
                    }
                }

                // Enforce Fence-Before-Switch for QPs with in-flight WQEs in 1 batched OOB RTT
                // before activating RDMA_DC routes.
                if (!config_.disable_bilateral_push && !fence_targets.empty()) {
                    FenceRemoteQueuesBatch(peer->peer_node_id, fence_targets);
                }

                for (const auto& item : dc_plan) {
                    const uint64_t next_ep = std::max(item.old_ep, item.q->CurrentEpoch()) + 1;
                    item.q->InstallActiveRoute(nullptr, TransportTier::kRdmaDc, item.next_path,
                                               next_ep, rsn + "->dc_bridge",
                                               /*is_rebalance=*/false, SteadyUs() - t0);
                    bridged_dc.push_back(item.q);
                }

                if (!bridged_dc.empty() && config_.node_id <= peer->peer_node_id) {
                    EnqueueAsyncTask([this, peer, bridged_dc = std::move(bridged_dc)]() mutable {
                        RebuildDcQueuesInBatches(peer, std::move(bridged_dc), "dc_bg_rc_rebuild");
                    });
                }
                if (any_unbridged) {
                    EnqueueAsyncTask([this, peer, broken_local, rsn]() {
                        (void)SwitchAffectedQueues(peer, broken_local, /*broken_remote=*/-1, rsn);
                        peer->batch_switch_inflight.fetch_sub(1);
                        std::lock_guard<std::mutex> slk(peer->switch_mu);
                        peer->switch_cv.notify_all();
                    });
                } else {
                    peer->batch_switch_inflight.fetch_sub(1);
                    std::lock_guard<std::mutex> slk(peer->switch_mu);
                    peer->switch_cv.notify_all();
                }
            } else {
                peer->batch_switch_inflight.fetch_add(1);
                for (const auto& q : affected) {
                    q->FenceCurrentRcImmediately();
                }
                EnqueueAsyncTask([this, peer, broken_local, rsn]() {
                    (void)SwitchAffectedQueues(peer, broken_local, /*broken_remote=*/-1, rsn);
                    peer->batch_switch_inflight.fetch_sub(1);
                    std::lock_guard<std::mutex> slk(peer->switch_mu);
                    peer->switch_cv.notify_all();
                });
            }
        }

        (void)DrainImmCqOnce(ev.nic_id);
        if (dc_plugin_ && !all_peers.empty()) {
            EnqueueAsyncTask([this, all_peers = std::move(all_peers)]() {
                for (const auto& peer : all_peers) {
                    SyncPeerDcPaths(peer);
                }
            });
        }
    } else if (ev.new_state == NicState::kUp) {
        for (const auto& peer : all_peers) {
            SyncPeerDcPaths(peer);
        }
        std::lock_guard<std::mutex> lock(probe_sleep_mu_);
        probe_sleep_cv_.notify_all();
    }
}

void Node::HandleRemoteNicEvent(const NicEventMsg& ev) {
    auto peer = GetOrCreatePeerSession(ev.node_id);
    bool accepted = false;
    std::vector<std::shared_ptr<LogicalQueue>> affected;
    const int16_t broken_remote = static_cast<int16_t>(ev.nic_id);
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        accepted = peer->ApplyRemoteNicDescLocked(ev.desc);
        if (accepted && ev.new_state == NicState::kDown) {
            peer->EnsureMatricesLocked();
            for (size_t i = 0; i < peer->path_health.size(); ++i) {
                if (ev.nic_id < peer->path_health[i].size() && peer->path_health[i][ev.nic_id]) {
                    peer->path_health[i][ev.nic_id]->TripImmediately();
                }
            }
            for (const auto& kv : peer->queues) {
                const auto& q = kv.second;
                if (IsRdmaTier(q->CurrentTier()) &&
                    q->CurrentPath().remote_nic == broken_remote) {
                    affected.push_back(q);
                }
            }
        }
    }
    if (!accepted) {
        return;
    }

    if (ctrl_mux_) {
        ctrl_mux_->UpdateRemoteNicState(ev.node_id, ev.desc);
    }

    if (ev.new_state == NicState::kDown) {
        if (ctrl_mux_ && !ev.desc.ip.empty()) {
            ctrl_mux_->RetireSubflowsForFault(-1, ev.desc.ip);
        }

        if (!affected.empty()) {
            const std::string rsn = "remote_nic_down_push";
            if (ShouldUseDcBridge(affected.size())) {
                RoutingPolicy pol;
                {
                    std::lock_guard<std::mutex> lock(policy_mu_);
                    pol = routing_policy_;
                }
                const uint64_t t0 = SteadyUs();
                const auto local_descs = SnapshotLocalNicDescs();
                auto candidates = BuildCandidates(local_descs, peer, pol);
                std::vector<std::shared_ptr<LogicalQueue>> bridged_dc;
                bool any_unbridged = false;

                peer->batch_switch_inflight.fetch_add(1);
                // Fence all affected dead RC QPs upfront so no sibling worker can post a
                // 500ms-stalling atomic on an unfenced dead QP while holding `tier_atomic_mu`
                // during `multi_remote_hca_active` DC bridge installation.
                for (const auto& q : affected) {
                    if (q->CurrentPath().remote_nic == broken_remote) {
                        q->FenceCurrentRcImmediately();
                    }
                }
                struct DcPlanItem {
                    std::shared_ptr<LogicalQueue> q;
                    PathId next_path;
                    uint64_t old_ep = 0;
                };
                std::vector<DcPlanItem> dc_plan;
                dc_plan.reserve(affected.size());

                for (const auto& q : affected) {
                    const PathId cur_p = q->CurrentPath();
                    if (cur_p.remote_nic != broken_remote) {
                        continue;
                    }
                    const PathId next_path =
                        pol.select_path ? pol.select_path(candidates, cur_p, q->queue_id())
                                        : PathId{};
                    if (next_path.valid() && EnsurePeerDcPath(peer, next_path)) {
                        AdjustCandidateLoad(&candidates, cur_p, next_path);
                        const uint64_t old_ep = q->CurrentEpoch();
                        dc_plan.push_back({q, next_path, old_ep});
                    } else {
                        q->FenceCurrentRcImmediately();
                        any_unbridged = true;
                    }
                }

                // Remote responder's physical port is kDown and its IMM CQ was drained prior to
                // broadcasting kNicEvent(kDown): mark prior RC epoch fenced without triggering
                // synchronous per-QP firmware ibv_modify_qp(ERR) storms on the dead remote port!
                for (const auto& item : dc_plan) {
                    if (item.old_ep > 0) {
                        item.q->MarkRemoteEpochFenced(item.old_ep);
                    }
                    const uint64_t next_ep = std::max(item.old_ep, item.q->CurrentEpoch()) + 1;
                    item.q->InstallActiveRoute(nullptr, TransportTier::kRdmaDc, item.next_path,
                                               next_ep, rsn + "->dc_bridge",
                                               /*is_rebalance=*/false, SteadyUs() - t0);
                    bridged_dc.push_back(item.q);
                }

                if (!bridged_dc.empty() && config_.node_id <= peer->peer_node_id) {
                    EnqueueAsyncTask([this, peer, bridged_dc = std::move(bridged_dc)]() mutable {
                        RebuildDcQueuesInBatches(peer, std::move(bridged_dc), "dc_bg_rc_rebuild");
                    });
                }
                if (any_unbridged) {
                    EnqueueAsyncTask([this, peer, broken_remote, rsn]() {
                        (void)SwitchAffectedQueues(peer, /*broken_local=*/-1, broken_remote, rsn);
                        peer->batch_switch_inflight.fetch_sub(1);
                        std::lock_guard<std::mutex> slk(peer->switch_mu);
                        peer->switch_cv.notify_all();
                    });
                } else {
                    peer->batch_switch_inflight.fetch_sub(1);
                    std::lock_guard<std::mutex> slk(peer->switch_mu);
                    peer->switch_cv.notify_all();
                }
            } else {
                peer->batch_switch_inflight.fetch_add(1);
                for (const auto& q : affected) {
                    q->FenceCurrentRcImmediately();
                }
                EnqueueAsyncTask([this, peer, broken_remote, rsn]() {
                    (void)SwitchAffectedQueues(peer, /*broken_local=*/-1, broken_remote, rsn);
                    peer->batch_switch_inflight.fetch_sub(1);
                    std::lock_guard<std::mutex> slk(peer->switch_mu);
                    peer->switch_cv.notify_all();
                });
            }
        }

        DrainAllImmCqs();
        if (dc_plugin_) {
            EnqueueAsyncTask([this, peer]() { SyncPeerDcPaths(peer); });
        }
    } else if (ev.new_state == NicState::kUp) {
        SyncPeerDcPaths(peer);
        std::lock_guard<std::mutex> lock(probe_sleep_mu_);
        probe_sleep_cv_.notify_all();
    }
}

Status Node::SwitchAffectedQueues(const std::shared_ptr<PeerSession>& peer,
                                  int16_t broken_local_nic,
                                  int16_t broken_remote_nic,
                                  const std::string& reason) {
    std::vector<std::shared_ptr<LogicalQueue>> affected;
    std::vector<uint64_t> expected_epochs;
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        for (const auto& kv : peer->queues) {
            const auto& q = kv.second;
            if (!IsRdmaTier(q->CurrentTier())) {
                continue;
            }
            const PathId p = q->CurrentPath();
            if ((broken_local_nic >= 0 && p.local_nic == broken_local_nic) ||
                (broken_remote_nic >= 0 && p.remote_nic == broken_remote_nic)) {
                affected.push_back(q);
                expected_epochs.push_back(q->CurrentEpoch());
            }
        }
    }

    if (affected.empty()) {
        return Status::Ok();
    }

    const uint64_t batch_start_us = SteadyUs();

    for (const auto& q : affected) {
        q->FenceCurrentRcImmediately();
    }

    // Bilateral initiator coordination:
    // Let smaller NodeId drive batched kQpOpenReq first; larger NodeId waits on switch_cv
    // and wakes up in microseconds as soon as HandleQpOpenReq installs the peer-opened batch!
    if (config_.node_id > peer->peer_node_id) {
        const uint32_t wait_ms = std::min<uint32_t>(
            5000, std::max<uint32_t>(200, static_cast<uint32_t>(affected.size()) * 8));
        std::unique_lock<std::mutex> slk(peer->switch_mu);
        peer->switch_cv.wait_for(slk, std::chrono::milliseconds(wait_ms), [&]() {
            if (!running_.load()) return true;
            for (size_t i = 0; i < affected.size(); ++i) {
                if (affected[i]->CurrentEpoch() <= expected_epochs[i]) {
                    return false;
                }
            }
            return true;
        });
    }

    RoutingPolicy pol;
    {
        std::lock_guard<std::mutex> lock(policy_mu_);
        pol = routing_policy_;
    }

    constexpr size_t kSwitchChunk = 64;
    for (int attempt = 0; attempt < 3; ++attempt) {
        const auto local_descs = SnapshotLocalNicDescs();
        auto candidates = BuildCandidates(local_descs, peer, pol);

        std::vector<std::shared_ptr<LogicalQueue>> to_open_rc;
        std::vector<PathId> target_paths;
        std::vector<uint64_t> new_epochs;
        std::vector<std::pair<std::shared_ptr<LogicalQueue>, uint64_t>> tcp_to_install;

        for (size_t i = 0; i < affected.size(); ++i) {
            const auto& q = affected[i];
            if (q->CurrentEpoch() > expected_epochs[i]) {
                continue;
            }
            const PathId cur_p = q->CurrentPath();
            const PathId next_path =
                pol.select_path ? pol.select_path(candidates, cur_p, q->queue_id()) : PathId{};
            const uint64_t next_ep = expected_epochs[i] + 1 + static_cast<uint64_t>(attempt);
            if (next_path.valid()) {
                AdjustCandidateLoad(&candidates, cur_p, next_path);
                to_open_rc.push_back(q);
                target_paths.push_back(next_path);
                new_epochs.push_back(next_ep);
            } else if (config_.enable_tcp_fallback) {
                tcp_to_install.emplace_back(q, expected_epochs[i]);
            }
        }

        if (!tcp_to_install.empty()) {
            if (!(broken_local_nic >= 0 && config_.disable_bilateral_push)) {
                FenceRemoteQueuesBatch(peer->peer_node_id, tcp_to_install);
            }
            for (const auto& item : tcp_to_install) {
                const uint64_t next_ep =
                    std::max(item.second, item.first->CurrentEpoch()) + 1 +
                    static_cast<uint64_t>(attempt);
                item.first->InstallActiveRoute(nullptr, TransportTier::kTcp, PathId{}, next_ep,
                                               reason + "->tcp_fallback", /*is_rebalance=*/false,
                                               SteadyUs() - batch_start_us);
            }
        }

        if (to_open_rc.empty()) {
            return Status::Ok();
        }

        bool all_chunks_ok = true;
        for (size_t off = 0; off < to_open_rc.size(); off += kSwitchChunk) {
            const size_t n = std::min(kSwitchChunk, to_open_rc.size() - off);
            std::vector<std::shared_ptr<LogicalQueue>> cq(to_open_rc.begin() + off,
                                                          to_open_rc.begin() + off + n);
            std::vector<PathId> cp(target_paths.begin() + off, target_paths.begin() + off + n);
            std::vector<uint64_t> ce(new_epochs.begin() + off, new_epochs.begin() + off + n);
            Status st = OpenRcBatchOnPath(peer, cq, cp, ce, reason, /*is_rebalance=*/false,
                                          batch_start_us);
            if (!st.ok()) {
                all_chunks_ok = false;
            }
        }
        if (all_chunks_ok) {
            return Status::Ok();
        }
    }

    if (config_.enable_tcp_fallback) {
        std::vector<std::pair<std::shared_ptr<LogicalQueue>, uint64_t>> tcp_rem;
        for (size_t i = 0; i < affected.size(); ++i) {
            if (affected[i]->CurrentEpoch() == expected_epochs[i]) {
                tcp_rem.emplace_back(affected[i], expected_epochs[i]);
            }
        }
        if (!tcp_rem.empty()) {
            if (!(broken_local_nic >= 0 && config_.disable_bilateral_push)) {
                FenceRemoteQueuesBatch(peer->peer_node_id, tcp_rem);
            }
            for (const auto& item : tcp_rem) {
                if (item.first->CurrentEpoch() == item.second) {
                    item.first->InstallActiveRoute(
                        nullptr, TransportTier::kTcp, PathId{}, item.second + 4,
                        reason + "->rc_open_failed_tcp", /*is_rebalance=*/false);
                }
            }
        }
    }
    return Status::Ok();
}

void Node::FenceRemoteQueueEpoch(NodeId peer_node_id, QueueId queue_id, uint64_t old_epoch) {
    if (old_epoch == 0 || !ctrl_mux_) {
        return;
    }
    auto q = GetQueue(peer_node_id, queue_id);
    if (q && q->IsRemoteEpochFenced(old_epoch)) {
        return;
    }
    CtrlOpcode fop{};
    std::vector<uint8_t> fbuf;
    Status fst = ctrl_mux_->SendRequest(
        peer_node_id, CtrlOpcode::kQpFence,
        EncodeQpFence({queue_id, old_epoch}), &fop, &fbuf, 500);
    if (fst.ok() && fop == CtrlOpcode::kQpFenceAck && q) {
        q->MarkRemoteEpochFenced(old_epoch);
    }
}

void Node::FenceRemoteQueuesBatch(
    NodeId peer_node_id,
    const std::vector<std::pair<std::shared_ptr<LogicalQueue>, uint64_t>>& targets) {
    if (targets.empty() || !ctrl_mux_) {
        return;
    }
    QpFenceBatchMsg req{};
    std::vector<std::pair<std::shared_ptr<LogicalQueue>, uint64_t>> pending;
    req.entries.reserve(targets.size());
    pending.reserve(targets.size());
    for (const auto& item : targets) {
        if (!item.first || item.second == 0 || item.first->IsRemoteEpochFenced(item.second)) {
            continue;
        }
        req.entries.push_back({item.first->queue_id(), item.second});
        pending.push_back(item);
    }
    if (req.entries.empty()) {
        return;
    }
    CtrlOpcode fop{};
    std::vector<uint8_t> fbuf;
    Status fst = ctrl_mux_->SendRequest(
        peer_node_id, CtrlOpcode::kQpFenceBatch, EncodeQpFenceBatch(req), &fop, &fbuf, 500);
    if (fst.ok() && fop == CtrlOpcode::kQpFenceBatchAck) {
        for (const auto& item : pending) {
            item.first->MarkRemoteEpochFenced(item.second);
        }
    }
}

Status Node::SwitchSingleQueue(const std::shared_ptr<LogicalQueue>& q,
                               uint64_t expected_epoch,
                               const std::string& reason,
                               bool fence_remote_explicitly) {
    if (!q) {
        return Status::InvalidArgument("Null queue in SwitchSingleQueue");
    }
    if (q->CurrentEpoch() != expected_epoch) {
        if (fence_remote_explicitly) {
            FenceRemoteQueueEpoch(q->peer_->peer_node_id, q->queue_id(), expected_epoch);
        }
        return Status::Ok();
    }

    const uint64_t sw_t0 = SteadyUs();
    const bool was_rc = (q->CurrentTier() == TransportTier::kRdmaRc && expected_epoch > 0);
    q->FenceCurrentRcImmediately();

    // Coalesce onto an already-running PeerSession batch switch if one is in flight!
    if (q->peer_->batch_switch_inflight.load() > 0) {
        {
            std::unique_lock<std::mutex> slk(q->peer_->switch_mu);
            q->peer_->switch_cv.wait_for(slk, std::chrono::milliseconds(5000), [&]() {
                return !running_.load() || q->CurrentEpoch() != expected_epoch ||
                       q->peer_->batch_switch_inflight.load() == 0;
            });
        }
        if (q->CurrentEpoch() != expected_epoch) {
            if (fence_remote_explicitly) {
                FenceRemoteQueueEpoch(q->peer_->peer_node_id, q->queue_id(), expected_epoch);
            }
            return Status::Ok();
        }
    }

    // Fence-and-Drain-Before-Replay Invariant: unconditionally fence responder's old RC QP and
    // drain its inbound IMM CQ before the initiator inspects `inbound_log_` or replays, even when
    // `kNicEvent(kDown)` already arrived.
    if (fence_remote_explicitly || was_rc) {
        FenceRemoteQueueEpoch(q->peer_->peer_node_id, q->queue_id(), expected_epoch);
    }

    if (q->CurrentEpoch() != expected_epoch) {
        return Status::Ok();
    }

    RoutingPolicy pol;
    {
        std::lock_guard<std::mutex> lock(policy_mu_);
        pol = routing_policy_;
    }

    // If DcBridge is enabled (kAlways, or kAutoByThreshold when peer queue scale exceeds
    // threshold), bridge immediately via DCQP first instead of stalling on 1-by-1 RC setup.
    size_t peer_q_count = 1;
    {
        std::lock_guard<std::mutex> plk(q->peer_->mu);
        peer_q_count = std::max<size_t>(1, q->peer_->queues.size());
    }
    if (ShouldUseDcBridge(peer_q_count)) {
        const auto local_descs = SnapshotLocalNicDescs();
        const auto candidates = BuildCandidates(local_descs, q->peer_, pol);
        const PathId next_path =
            pol.select_path ? pol.select_path(candidates, q->CurrentPath(), q->queue_id())
                            : PathId{};
        if (next_path.valid() && EnsurePeerDcPath(q->peer_, next_path)) {
            const uint64_t next_ep = expected_epoch + 1;
            q->InstallActiveRoute(nullptr, TransportTier::kRdmaDc, next_path, next_ep,
                                  reason + "->dc_bridge", /*is_rebalance=*/false,
                                  SteadyUs() - sw_t0);
            if (config_.node_id <= q->peer_->peer_node_id) {
                auto peer_sp = q->peer_;
                EnqueueAsyncTask([this, peer_sp, q]() {
                    RebuildDcQueuesInBatches(peer_sp, {q}, "dc_bg_rc_rebuild");
                });
            }
            return Status::Ok();
        }
    }

    for (int attempt = 0; attempt < 3; ++attempt) {
        if (q->CurrentEpoch() != expected_epoch) {
            return Status::Ok();
        }
        const auto local_descs = SnapshotLocalNicDescs();
        const auto candidates = BuildCandidates(local_descs, q->peer_, pol);
        const PathId next_path =
            pol.select_path ? pol.select_path(candidates, q->CurrentPath(), q->queue_id())
                            : PathId{};
        const uint64_t base_ep =
            std::max({expected_epoch, q->CurrentEpoch(), q->PendingOpenEpoch()});
        const uint64_t next_ep = base_ep + 1 + static_cast<uint64_t>(attempt);

        if (!next_path.valid()) {
            break;
        }
        Status st = OpenRcBatchOnPath(q->peer_, {q}, {next_path}, {next_ep}, reason,
                                      /*is_rebalance=*/false, sw_t0);
        if (st.ok() || q->CurrentEpoch() > expected_epoch) {
            return Status::Ok();
        }
    }

    if (config_.enable_tcp_fallback && q->GetTransportPolicy() != TransportPolicy::kForceRdma) {
        const uint64_t next_ep = q->CurrentEpoch() + 1;
        q->InstallActiveRoute(nullptr, TransportTier::kTcp, PathId{}, next_ep,
                              reason + "->tcp_fallback", /*is_rebalance=*/false,
                              SteadyUs() - sw_t0);
        return Status::Ok();
    }
    return Status::AllPathsFailed("No surviving RDMA or TCP path for queue_id=" +
                                  std::to_string(q->queue_id()));
}

// ==================== Background Health Probe & Sticky Rebalance ====================

bool Node::ProbePathOnce(const std::shared_ptr<PeerSession>& peer,
                         NicId local_nic,
                         NicId remote_nic) {
    const auto local_descs = SnapshotLocalNicDescs();
    if (local_nic >= local_descs.size() || local_descs[local_nic].state != NicState::kUp) {
        return false;
    }

    NicDesc rdesc{};
    MrDesc rmr{};
    PathHealthMonitor* hm = nullptr;
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        peer->EnsureMatricesLocked();
        if (remote_nic >= peer->remote_nics.size() ||
            peer->remote_nics[remote_nic].state != NicState::kUp) {
            return false;
        }
        rdesc = peer->remote_nics[remote_nic];
        hm = peer->path_health[local_nic][remote_nic].get();
        (void)peer->LookupRemoteMrLocked(0, &rmr);
    }
    if (hm == nullptr || hm->IsHealthy()) {
        return false;
    }

    const uint64_t token = hm->TryAdmitProbe();
    if (token == 0) {
        return false;
    }

    peer->probes_sent.fetch_add(1);
    const uint64_t t0 = SteadyUs();
    auto& ldev = local_nics_[local_nic];
    const auto& ldesc = local_descs[local_nic];

    ibv_cq* cq = ibv_create_cq(ldev.ctx, 16, nullptr, nullptr, 0);
    ibv_qp* qp = nullptr;
    RcQpCreateAttrs cattrs{};
    cattrs.max_send_wr = 8;
    cattrs.max_recv_wr = 8;
    bool ok = (cq != nullptr) && CreateFullDuplexRcQp(ldev.pd, cq, cq, cattrs, &qp).ok() &&
              TransitionRcQpToInit(qp, ldesc.port_num).ok();

    QpEndpointInfo lep{};
    if (ok) {
        lep.qpn = qp->qp_num;
        lep.psn = 0x331100u;
        lep.lid = ldesc.lid;
        lep.port_num = ldesc.port_num;
        lep.gid_index = ldesc.gid_index;
        lep.mtu = ldesc.mtu;
        lep.gid = ldesc.gid;

        QpOpenBatchReq req{};
        QpOpenEntry ent{};
        ent.queue_id = MakeProbeQueueId(local_nic, remote_nic);
        ent.path_epoch = 1;
        ent.src_nic = local_nic;
        ent.dst_nic = remote_nic;
        ent.src_nic_epoch = ldesc.epoch;
        ent.dst_nic_epoch = rdesc.epoch;
        ent.qp = lep;
        req.entries.push_back(ent);

        CtrlOpcode rop{};
        std::vector<uint8_t> rbuf;
        QpOpenBatchResp resp{};
        ok = ctrl_mux_->SendRequest(peer->peer_node_id, CtrlOpcode::kQpOpenReq,
                                    EncodeQpOpenBatchReq(req), &rop, &rbuf, 1000)
                 .ok() &&
             DecodeQpOpenBatchResp(rbuf.data(), rbuf.size(), &resp).ok() &&
             resp.results.size() == 1;
        if (ok && resp.results[0].has_fresh_nic) {
            std::lock_guard<std::mutex> lock(peer->mu);
            (void)peer->ApplyRemoteNicDescLocked(resp.results[0].fresh_nic);
        }
        ok = ok && (resp.results[0].status == QpOpenStatus::kOk);
        if (ok) {
            ok = TransitionRcQpToRtr(qp, lep, resp.results[0].qp).ok();
        }
        if (ok) {
            RcQpRtsAttrs rts{};
            rts.sq_psn = lep.psn;
            rts.timeout = 12;
            ok = TransitionRcQpToRts(qp, rts).ok();
        }
    }

    uint64_t scratch = 0;
    ibv_mr* smr = nullptr;
    if (ok && rmr.size >= sizeof(uint64_t) && remote_nic < rmr.rkeys.size()) {
        smr = ibv_reg_mr(ldev.pd, &scratch, sizeof(scratch), IBV_ACCESS_LOCAL_WRITE);
        if (smr != nullptr) {
            ibv_sge sge{reinterpret_cast<uintptr_t>(&scratch), sizeof(uint64_t), smr->lkey};
            ibv_send_wr wr{};
            ibv_send_wr* bad = nullptr;
            wr.wr_id = 77;
            wr.sg_list = &sge;
            wr.num_sge = 1;
            wr.opcode = IBV_WR_RDMA_READ;
            wr.send_flags = IBV_SEND_SIGNALED;
            wr.wr.rdma.remote_addr = rmr.addr;
            wr.wr.rdma.rkey = rmr.rkeys[remote_nic];
            ok = (ibv_post_send(qp, &wr, &bad) == 0);
            if (ok) {
                const uint64_t deadline = SteadyUs() + 500000ull;
                ibv_wc wc{};
                ok = false;
                while (SteadyUs() < deadline) {
                    int n = ibv_poll_cq(cq, 1, &wc);
                    if (n > 0) {
                        ok = (wc.status == IBV_WC_SUCCESS);
                        break;
                    }
                    if (n < 0) break;
                }
            }
        } else {
            ok = false;
        }
    }

    // Fence and destroy QP BEFORE deregistering stack MR `smr` so a late RDMA READ response
    // on timeout can never DMA into `scratch` after `smr` is deregistered.
    if (qp) {
        (void)FenceQpToError(qp);
        ibv_destroy_qp(qp);
        qp = nullptr;
    }
    if (cq) {
        ibv_destroy_cq(cq);
        cq = nullptr;
    }
    if (smr) {
        ibv_dereg_mr(smr);
        smr = nullptr;
    }

    if (!ok) {
        peer->probes_failed.fetch_add(1);
        hm->RecordProbeFailure(token);
        return false;
    }

    peer->probes_succeeded.fetch_add(1);
    const uint64_t rtt_us = SteadyUs() - t0;
    const bool restored = hm->RecordProbeSuccess(token, rtt_us);
    if (restored) {
        SyncPeerDcPaths(peer);
    }
    return restored;
}

bool Node::ProbeAndRebalancePeerOnce(const std::shared_ptr<PeerSession>& peer,
                                     const std::vector<NicDesc>& local_descs,
                                     const RoutingPolicy& pol) {
    if (!peer) return false;
    size_t rcount = 0;
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        rcount = peer->remote_nics.size();
    }

    for (size_t i = 0; i < local_descs.size(); ++i) {
        for (size_t j = 0; j < rcount; ++j) {
            (void)ProbePathOnce(peer, static_cast<NicId>(i), static_cast<NicId>(j));
        }
    }

    if (peer->batch_switch_inflight.load() > 0) {
        return false;
    }

    auto candidates = BuildCandidates(local_descs, peer, pol);
    std::vector<std::shared_ptr<LogicalQueue>> qs;
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        for (const auto& kv : peer->queues) {
            qs.push_back(kv.second);
        }
    }

    const size_t batch_cap = config_.dc_bridge.rc_rebuild_batch_size > 0
                                 ? config_.dc_bridge.rc_rebuild_batch_size
                                 : 32;
    std::vector<std::shared_ptr<LogicalQueue>> reb_qs;
    std::vector<PathId> reb_paths;
    std::vector<uint64_t> reb_epochs;
    std::vector<std::shared_ptr<LogicalQueue>> fail_qs;
    std::vector<PathId> fail_paths;
    std::vector<uint64_t> fail_epochs;
    bool any_rebalanced = false;

    for (const auto& q : qs) {
        if (q->GetTransportPolicy() == TransportPolicy::kForceTcp) {
            continue;
        }
        const TransportTier cur_tier = q->active_tier_.load();
        if (cur_tier == TransportTier::kNone || q->PendingOpenEpoch() != 0 ||
            (cur_tier == TransportTier::kRdmaDc && !config_.dc_bridge.enable_bg_rc_rebuild)) {
            continue;
        }
        // Prefer smaller NodeId for symmetric queues, EXCEPT when queue started on TCP
        // (`!HasRemoteLogInfo()`, so peer doesn't even know this queue exists yet!).
        if (config_.node_id > peer->peer_node_id && q->HasRemoteLogInfo()) {
            continue;
        }
        const PathId cur_path = q->CurrentPath();
        const PathId best_path =
            pol.select_path ? pol.select_path(candidates, PathId{}, q->queue_id()) : PathId{};
        if (!best_path.valid()) {
            continue;
        }
        const PathCandidate* cur_cand = nullptr;
        const PathCandidate* best_cand = nullptr;
        for (const auto& c : candidates) {
            if (c.path == cur_path) cur_cand = &c;
            if (c.path == best_path) best_cand = &c;
        }
        if (best_cand != nullptr && pol.should_rebalance &&
            pol.should_rebalance(cur_cand, *best_cand, cur_tier)) {
            // Never enter the Quiesce Barrier (`is_rebalance=true`) when switching off a broken RC
            // path: in-flight ops on a dead NIC would stall until RC ack timeout instead of
            // fencing immediately!
            const bool broken_rc_failover =
                (cur_tier == TransportTier::kRdmaRc) &&
                (cur_cand == nullptr || !cur_cand->IsUsableRdma());
            AdjustCandidateLoad(&candidates, IsRdmaTier(cur_tier) ? cur_path : PathId{}, best_path);
            if (broken_rc_failover) {
                fail_qs.push_back(q);
                fail_paths.push_back(best_path);
                fail_epochs.push_back(q->CurrentEpoch() + 1);
                if (fail_qs.size() >= batch_cap) {
                    if (OpenRcBatchOnPath(peer, fail_qs, fail_paths, fail_epochs, "auto_failover",
                                          /*is_rebalance=*/false)
                            .ok()) {
                        any_rebalanced = true;
                    }
                    fail_qs.clear();
                    fail_paths.clear();
                    fail_epochs.clear();
                }
            } else {
                reb_qs.push_back(q);
                reb_paths.push_back(best_path);
                reb_epochs.push_back(q->CurrentEpoch() + 1);
                if (reb_qs.size() >= batch_cap) {
                    if (OpenRcBatchOnPath(peer, reb_qs, reb_paths, reb_epochs, "auto_rebalance",
                                          /*is_rebalance=*/true)
                            .ok()) {
                        any_rebalanced = true;
                    }
                    reb_qs.clear();
                    reb_paths.clear();
                    reb_epochs.clear();
                }
            }
        }
    }

    if (!fail_qs.empty()) {
        if (OpenRcBatchOnPath(peer, fail_qs, fail_paths, fail_epochs, "auto_failover",
                              /*is_rebalance=*/false)
                .ok()) {
            any_rebalanced = true;
        }
    }
    if (!reb_qs.empty()) {
        if (OpenRcBatchOnPath(peer, reb_qs, reb_paths, reb_epochs, "auto_rebalance",
                              /*is_rebalance=*/true)
                .ok()) {
            any_rebalanced = true;
        }
    }
    return any_rebalanced;
}

bool Node::RunProbeCycleForPeer(NodeId peer_id) {
    auto peer = FindPeerSession(peer_id);
    if (!peer) return false;
    RoutingPolicy pol;
    {
        std::lock_guard<std::mutex> lock(policy_mu_);
        pol = routing_policy_;
    }
    return ProbeAndRebalancePeerOnce(peer, SnapshotLocalNicDescs(), pol);
}

void Node::ProbeAndRebalanceLoop() {
    const uint32_t sleep_ms = config_.health.probe_interval_ms > 0
                                  ? std::min<uint32_t>(config_.health.probe_interval_ms, 100)
                                  : 100;
    while (running_.load()) {
        if (config_.health.enable_auto_upgrade) {
            std::vector<std::shared_ptr<PeerSession>> all_peers;
            {
                std::lock_guard<std::mutex> lock(peers_mu_);
                for (const auto& kv : peers_) {
                    all_peers.push_back(kv.second);
                }
            }

            RoutingPolicy pol;
            {
                std::lock_guard<std::mutex> lock(policy_mu_);
                pol = routing_policy_;
            }

            const auto local_descs = SnapshotLocalNicDescs();
            for (const auto& peer : all_peers) {
                (void)ProbeAndRebalancePeerOnce(peer, local_descs, pol);
            }
        }

        std::unique_lock<std::mutex> lock(probe_sleep_mu_);
        probe_sleep_cv_.wait_for(lock, std::chrono::milliseconds(sleep_ms),
                                 [this]() { return !running_.load(); });
    }
}

}  // namespace core
}  // namespace raid
