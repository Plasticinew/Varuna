#include "raid/core/node.h"
#include "peer_session_internal.h"

#include <arpa/inet.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <thread>

namespace raid {
namespace core {

namespace {

constexpr size_t kBounceMetaReserve = 512;

bool EnvFlagEnabled(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && v[0] == '1';
}

bool SlowTwoPhaseCasForced() {
    static int cached = -1;
    if (cached < 0) {
        cached = EnvFlagEnabled("RAID_SLOW_PATH") ? 1 : 0;
        if (cached != 0) {
            std::fprintf(stderr, "RAID_SLOW_PATH force two-phase CAS\n");
            std::fflush(stderr);
        }
    }
    return cached != 0;
}

// 1-RTT Read-Verify CAS is safe iff:
//   1) per-queue cas_fast_path is enabled and RAID_SLOW_PATH is not forced;
//   2) compare_val != swap_val (otherwise pre- and post-fault memory states coincide);
//   3) swap_val != 0 (unlock/reset CAS(holder -> 0) can suffer ABA re-acquire/release before
//      recovery reads the target word, e.g., Motor worker.cc:828);
//   4) neither compare_val nor swap_val lies in the reserved 64-bit CasUid tag namespace.
inline bool RequiresTwoPhaseCas(bool cas_fast_path_enabled,
                                uint64_t compare_val,
                                uint64_t swap_val) noexcept {
    return !cas_fast_path_enabled || SlowTwoPhaseCasForced() || compare_val == swap_val ||
           swap_val == 0ULL || IsCasUid(compare_val) || IsCasUid(swap_val);
}

bool CasFaaForced() {
    static int cached = -1;
    if (cached < 0) {
        cached = EnvFlagEnabled("RAID_FAA_CAS") ? 1 : 0;
        if (cached != 0) {
            std::fprintf(stderr, "RAID_FAA_CAS force CAS-based Exactly-Once FAA\n");
            std::fflush(stderr);
        }
    }
    return cached != 0;
}

uint64_t SteadyNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

uint64_t RealtimeWallNs() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

void EmitPathEventStdout(const char* name, int device) {
    std::printf("EVENT t_ns=%lu wall_ns=%lu name=%s device=%d\n",
                static_cast<unsigned long>(SteadyNs()),
                static_cast<unsigned long>(RealtimeWallNs()), name, device);
    std::fflush(stdout);
}

bool AdaptiveWitnessEnabled() {
    static const int cached = EnvFlagEnabled("RAID_ADAPTIVE_WITNESS") ? 1 : 0;
    return cached != 0;
}

uint64_t SteadyUs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

bool WcIsPathError(ibv_wc_status st) {
    return st == IBV_WC_RETRY_EXC_ERR || st == IBV_WC_RNR_RETRY_EXC_ERR ||
           st == IBV_WC_WR_FLUSH_ERR || st == IBV_WC_REM_ABORT_ERR ||
           st == IBV_WC_GENERAL_ERR || st == IBV_WC_FATAL_ERR;
}

}  // namespace

// ==================== LogicalQueue::RcRouteInstance ====================

LogicalQueue::RcRouteInstance::~RcRouteInstance() {
    fenced.store(true, std::memory_order_release);
    MarkPeerRtrReady();
    if (qp != nullptr) {
        EnsureHwFenced();
    }
    if (owner_node != nullptr && path.local_nic >= 0) {
        while (owner_node->DrainImmShardOnce(static_cast<size_t>(path.local_nic), imm_shard) > 0) {
        }
    }
    if (owner_node != nullptr && route_id != 0) {
        owner_node->UnregisterImmRoute(route_id);
        route_id = 0;
    }
    if (qp != nullptr) {
        ibv_destroy_qp(qp);
        qp = nullptr;
    }
    if (scq != nullptr) {
        scq_ex = nullptr;
        ibv_destroy_cq(scq);
        scq = nullptr;
    }
}

// ==================== LogicalQueue ====================

struct LogicalQueue::AsyncChainState {
    static constexpr size_t kSlotCap = kDefaultLogSlots;  // 1024 (power of 2)
    static constexpr size_t kSpanCap = 2048;              // power of 2
    static constexpr size_t kSmallPayloadCap = 64;        // 64 KiB hot L2-resident slab
    static constexpr size_t kInlinePayloadCap = 1024;     // 1 MiB slab for 65..1024B writes
    static constexpr uint64_t kAppMagicWrId = 0xdeadbeefcafebabeULL;

    struct WitnessWrAux {
        ibv_send_wr log_wr{};
        ibv_sge log_sge{};
        CompletionLogSlot log_slot{};
    };

    struct WrSlot {
        uint64_t seq = 0;
        uint16_t slot = 0;
        uint16_t ts = 0;
        ibv_wr_opcode orig_opcode = IBV_WR_RDMA_READ;
        void* local_addr = nullptr;
        uint32_t length = 0;
        RegId region_id = 0;
        uint64_t remote_offset = 0;
        uint64_t compare_val = 0;
        uint64_t swap_val = 0;
        uint32_t orig_flags = 0;
        bool active = false;

        uint8_t* small_ptr = nullptr;
        uint8_t* inline_ptr = nullptr;
        const void* saved_ptr = nullptr;
        WitnessWrAux* witness_ptr = nullptr;

        const void* SavedWritePayload() const {
            return saved_ptr != nullptr ? saved_ptr : local_addr;
        }
    };

    struct Span {
        uint64_t span_seq = 0;
        uint64_t begin_seq = 0;
        uint64_t end_seq = 0;
        uint64_t user_wr_id = 0;
        uint32_t hw_wr_count = 0;
        bool deliver_to_user = false;
        bool completed = true;
    };

    FastSpinLock mu;
    std::array<WrSlot, kSlotCap> slots{};
    std::array<Span, kSpanCap> spans{};
    std::unique_ptr<uint8_t[]> small_bufs;
    std::unique_ptr<uint8_t[]> inline_bufs;
    std::unique_ptr<WitnessWrAux[]> witness_aux;

    uint64_t head_seq = 0;
    uint64_t tail_seq = 0;
    uint64_t head_span = 1;
    uint64_t next_span = 1;
    uint64_t last_posted_span = 0;

    uint32_t rc_inflight_spans = 0;
    uint32_t rc_inflight_wrs = 0;
    bool holding_sq_inflight = false;
    bool posted_rc_rtr_verified = false;
    std::shared_ptr<RcRouteInstance> posted_rc;
    uint64_t posted_epoch = 0;
    uint64_t last_failover_count = 0;

    // Flat inline ring buffer for ready user WR IDs (zero heap/deque chunk overhead on hot path).
    static constexpr size_t kReadyCap = 4096;  // power of 2
    std::array<uint64_t, kReadyCap> ready_ring{};
    size_t ready_head = 0;
    size_t ready_tail = 0;

    bool ReadyEmpty() const { return ready_head == ready_tail; }
    void PushReady(uint64_t uid) {
        ready_ring[ready_tail & (kReadyCap - 1)] = uid;
        ++ready_tail;
    }
    uint64_t PopReadyFront() {
        const uint64_t uid = ready_ring[ready_head & (kReadyCap - 1)];
        ++ready_head;
        return uid;
    }
    void PopReadyBackIf(uint64_t uid) {
        if (ready_tail > ready_head &&
            ready_ring[(ready_tail - 1) & (kReadyCap - 1)] == uid) {
            --ready_tail;
        }
    }
    void EraseReady(uint64_t uid) {
        size_t w = ready_head;
        for (size_t r = ready_head; r < ready_tail; ++r) {
            const uint64_t v = ready_ring[r & (kReadyCap - 1)];
            if (v != uid) {
                ready_ring[w & (kReadyCap - 1)] = v;
                ++w;
            }
        }
        ready_tail = w;
    }

    // Per-queue lock-free MR caches (avoids touching Node::mr_mu_ / PeerSession::mu on fast path).
    bool has_local_cache = false;
    uintptr_t local_base = 0;
    size_t local_size = 0;
    std::vector<uint32_t> local_lkeys;

    bool has_remote_cache = false;
    RegId remote_reg_id = 0;
    uintptr_t remote_base = 0;
    size_t remote_size = 0;
    std::vector<uint32_t> remote_rkeys;

    void MarkSpanCompleted(uint64_t cqe_span_seq, bool queue_for_user) {
        auto& sp = spans[cqe_span_seq & (kSpanCap - 1)];
        if (sp.span_seq != cqe_span_seq || sp.completed) {
            return;
        }
        sp.completed = true;
        for (uint64_t s = sp.begin_seq; s < sp.end_seq; ++s) {
            auto& ws = slots[s & (kSlotCap - 1)];
            if (ws.seq == s) {
                ws.active = false;
            }
        }
        if (sp.span_seq == head_span && sp.begin_seq == head_seq) {
            head_seq = sp.end_seq;
            head_span = sp.span_seq + 1;
        }
        while (head_seq < tail_seq) {
            const auto& head_ws = slots[head_seq & (kSlotCap - 1)];
            if (head_ws.seq == head_seq && head_ws.active) {
                break;
            }
            ++head_seq;
        }
        while (head_span < next_span) {
            const auto& head_sp = spans[head_span & (kSpanCap - 1)];
            if (head_sp.span_seq == head_span && !head_sp.completed) {
                break;
            }
            ++head_span;
        }
        if (rc_inflight_spans > 0) {
            --rc_inflight_spans;
        }
        if (rc_inflight_wrs >= sp.hw_wr_count) {
            rc_inflight_wrs -= sp.hw_wr_count;
        } else {
            rc_inflight_wrs = 0;
        }
        if (queue_for_user && sp.deliver_to_user) {
            PushReady(sp.user_wr_id);
        }
    }
};

LogicalQueue::LogicalQueue(Node* node, std::shared_ptr<PeerSession> peer, QueueId queue_id)
    : node_(node),
      peer_(std::move(peer)),
      queue_id_(queue_id),
      uid_qslot_(node != nullptr ? node->AcquireQueueUidSlot() : 0),
      inbound_log_(kDefaultLogSlots) {
    blind_retransmit_.store(node_->config_.health.blind_retransmit ||
                            EnvFlagEnabled("RAID_FULL_RETRANSMIT"));
    if (EnvFlagEnabled("RAID_FAA_BLIND")) {
        default_faa_mode_.store(FaaMode::kBlindRetransmit);
    }
    if (EnvFlagEnabled("RAID_FAA_CAS") || SlowTwoPhaseCasForced()) {
        chain_faa_mode_.store(FaaMode::kCasExactlyOnce);
    }
    recovery_telemetry_.store(node_->config_.enable_recovery_telemetry ||
                              EnvFlagEnabled("RAID_TELEMETRY"));
    onesided_witness_.store(EnvFlagEnabled("RAID_ONESIDED_WITNESS"));
    (void)SlowTwoPhaseCasForced();
}

LogicalQueue::~LogicalQueue() { Shutdown(); }

Status LogicalQueue::InitializeLocalLog() {
    if (posix_memalign(reinterpret_cast<void**>(&bounce_buf_), 4096, bounce_size_) != 0 ||
        bounce_buf_ == nullptr) {
        return Status::Internal("posix_memalign failed for LogicalQueue bounce buffer");
    }
    std::memset(bounce_buf_, 0, bounce_size_);

    const int access = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ |
                       IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_ATOMIC;

    bounce_mrs_.resize(node_->local_nics_.size(), nullptr);
    inbound_log_mrs_.resize(node_->local_nics_.size(), nullptr);
    inbound_log_rkeys_.resize(node_->local_nics_.size(), 0);

    for (size_t i = 0; i < node_->local_nics_.size(); ++i) {
        ibv_pd* pd = node_->local_nics_[i].pd;
        bounce_mrs_[i] = ibv_reg_mr(pd, bounce_buf_, bounce_size_, access);
        inbound_log_mrs_[i] = ibv_reg_mr(
            pd, inbound_log_.data(), inbound_log_.size() * sizeof(CompletionLogSlot), access);
        if (bounce_mrs_[i] == nullptr || inbound_log_mrs_[i] == nullptr) {
            return Status::TransportError("ibv_reg_mr failed for LogicalQueue log/bounce");
        }
        inbound_log_rkeys_[i] = inbound_log_mrs_[i]->rkey;
    }
    return Status::Ok();
}

void LogicalQueue::Shutdown() {
    if (closed_.exchange(true)) {
        return;
    }

    if (node_ != nullptr) {
        node_->DetachQueueFromImmRoutes(this);
        node_->ReleaseQueueUidSlot(uid_qslot_);
    }

    if (chain_state_) {
        std::lock_guard<FastSpinLock> clk(chain_state_->mu);
        if (chain_state_->posted_rc && chain_state_->holding_sq_inflight) {
            chain_state_->posted_rc->sq_inflight.fetch_sub(1, std::memory_order_seq_cst);
            chain_state_->holding_sq_inflight = false;
        }
        chain_state_->posted_rc.reset();
    }
    chain_state_.reset();

    std::shared_ptr<RcRouteInstance> cur;
    {
        std::lock_guard<std::mutex> lock(route_mu_);
        cur = std::move(active_rc_);
        active_tier_.store(TransportTier::kNone);
    }
    if (cur) {
        cur->fenced.store(true);
        cur->MarkPeerRtrReady();
        cur.reset();
    }

    for (auto* mr : bounce_mrs_) {
        if (mr != nullptr) {
            ibv_dereg_mr(mr);
        }
    }
    bounce_mrs_.clear();

    for (auto* mr : inbound_log_mrs_) {
        if (mr != nullptr) {
            ibv_dereg_mr(mr);
        }
    }
    inbound_log_mrs_.clear();

    if (bounce_buf_ != nullptr) {
        std::free(bounce_buf_);
        bounce_buf_ = nullptr;
    }
}

NodeId LogicalQueue::peer_node_id() const { return peer_ ? peer_->peer_node_id : 0; }

TransportTier LogicalQueue::CurrentTier() const {
    if (policy_.load(std::memory_order_acquire) == TransportPolicy::kForceTcp) {
        return TransportTier::kTcp;
    }
    return active_tier_.load(std::memory_order_acquire);
}

PathId LogicalQueue::CurrentPath() const {
    std::lock_guard<std::mutex> lock(route_mu_);
    return active_path_;
}

uint64_t LogicalQueue::CurrentEpoch() const { return path_epoch_.load(std::memory_order_acquire); }

QueueStats LogicalQueue::GetStats() const {
    QueueStats s{};
    s.active_tier = CurrentTier();
    {
        std::lock_guard<std::mutex> lock(route_mu_);
        s.active_path = active_path_;
    }
    s.path_epoch = path_epoch_.load();
    s.ops_rdma_rc = stat_ops_rdma_rc_.load();
    s.ops_rdma_dc = stat_ops_rdma_dc_.load();
    s.ops_tcp = stat_ops_tcp_.load();
    s.failovers = stat_failovers_.load();
    s.rebalances = stat_rebalances_.load();
    s.pre_failure_retransmits = stat_pre_failure_retransmits_.load();
    s.post_failure_skipped = stat_post_failure_skipped_.load();
    if (peer_) {
        s.probes_sent = peer_->probes_sent.load();
        s.probes_succeeded = peer_->probes_succeeded.load();
        s.probes_failed = peer_->probes_failed.load();
    }
    return s;
}

Status LogicalQueue::SetTransportPolicy(TransportPolicy policy) {
    if (policy == TransportPolicy::kForceTcp && !node_->config_.enable_tcp_fallback) {
        return Status::NotSupported("TCP fallback is disabled on this Node");
    }

    if (policy == TransportPolicy::kForceRdma &&
        active_tier_.load() == TransportTier::kTcp) {
        (void)node_->SwitchSingleQueue(shared_from_this(), CurrentEpoch(),
                                       "policy_force_rdma", /*fence_remote_explicitly=*/false);
        if (active_tier_.load() != TransportTier::kRdmaRc &&
            active_tier_.load() != TransportTier::kRdmaDc) {
            return Status::NotConnected("No healthy RDMA path available for kForceRdma");
        }
    }

    TransportTier before = CurrentTier();
    PathId cur_path{};
    uint64_t ep = 0;
    {
        std::unique_lock<std::mutex> glock(gate_mu_);
        gate_cv_.wait(glock, [this]() { return !switching_; });
        switching_ = true;
        gate_cv_.wait(glock, [this]() { return inflight_ops_ == 0; });
        policy_.store(policy, std::memory_order_release);
        {
            std::lock_guard<std::mutex> rlock(route_mu_);
            cur_path = active_path_;
            ep = path_epoch_.load();
        }
        switching_ = false;
    }
    gate_cv_.notify_all();

    TransportTier after = CurrentTier();
    if (peer_) {
        if (after == TransportTier::kTcp) {
            peer_->tcp_mode_active.store(true, std::memory_order_seq_cst);
        } else if (peer_->tcp_mode_active.load(std::memory_order_acquire) ||
                   peer_->multi_remote_hca_active.load(std::memory_order_acquire)) {
            std::unique_lock<std::shared_mutex> tlk(peer_->tier_atomic_mu);
            peer_->RefreshTcpModeFlag();
        }
    }
    if (before != after && before != TransportTier::kNone) {
        const uint64_t new_ep = path_epoch_.fetch_add(1) + 1;
        FailoverEvent ev{};
        ev.queue_id = queue_id_;
        ev.peer_node_id = peer_->peer_node_id;
        ev.path_epoch = new_ep;
        ev.from_tier = before;
        ev.to_tier = after;
        ev.from_path = cur_path;
        ev.to_path = (after == TransportTier::kTcp) ? PathId{} : cur_path;
        ev.reason = (policy == TransportPolicy::kForceTcp) ? "policy_force_tcp"
                                                           : "policy_update";
        ev.is_rebalance = (before == TransportTier::kTcp && after != TransportTier::kTcp);
        if (ev.is_rebalance) {
            stat_rebalances_.fetch_add(1);
        } else {
            stat_failovers_.fetch_add(1);
        }
        node_->EmitFailoverEvent(ev);
        (void)ep;
    }
    return Status::Ok();
}

void LogicalQueue::FenceCurrentRcImmediately() {
    (void)FenceCurrentRcAndCheckInflight();
}

bool LogicalQueue::FenceCurrentRcAndCheckInflight() {
    std::shared_ptr<RcRouteInstance> cur;
    {
        std::lock_guard<std::mutex> lock(route_mu_);
        cur = active_rc_;
    }
    bool had_inflight = false;
    if (cur) {
        // Dekker invariant with `PostSendChain` / `ExecuteRdmaOnce`: store `fenced = true`
        // BEFORE loading `sq_inflight` so no worker can post on `cur` while returning false.
        cur->SoftOrHardFence();
        if (cur->hw_fenced.load(std::memory_order_acquire) ||
            cur->sq_inflight.load(std::memory_order_seq_cst) > 0) {
            had_inflight = true;
        }
    }
    return had_inflight;
}

void LogicalQueue::HardFenceNoDrainForRemote(uint64_t max_epoch,
                                             int16_t* prev_nic_out,
                                             int16_t* cur_nic_out) {
    std::shared_ptr<RcRouteInstance> cur;
    std::shared_ptr<RcRouteInstance> prev;
    {
        std::lock_guard<std::mutex> lock(route_mu_);
        if (active_rc_ && active_rc_->path_epoch <= max_epoch) {
            cur = active_rc_;
        }
        auto p = last_retired_rc_.lock();
        if (p && p->path_epoch <= max_epoch) {
            prev = std::move(p);
        }
    }
    int16_t prev_nic = -1;
    int16_t cur_nic = -1;
    if (prev) {
        prev_nic = prev->path.local_nic;
        if (node_ != nullptr && !node_->IsLocalNicUp(prev_nic)) {
            prev->SoftOrHardFence();
        } else {
            prev->fenced.store(true, std::memory_order_seq_cst);
            prev->MarkPeerRtrReady();
            prev->EnsureHwFenced();
        }
    }
    if (cur) {
        cur_nic = cur->path.local_nic;
        if (node_ != nullptr && !node_->IsLocalNicUp(cur_nic)) {
            cur->SoftOrHardFence();
        } else {
            cur->fenced.store(true, std::memory_order_seq_cst);
            cur->MarkPeerRtrReady();
            cur->EnsureHwFenced();
        }
    }
    if (prev_nic_out != nullptr) *prev_nic_out = prev_nic;
    if (cur_nic_out != nullptr) *cur_nic_out = cur_nic;
}

void LogicalQueue::HardFenceEpochForRemote(uint64_t max_epoch) {
    int16_t prev_nic = -1;
    int16_t cur_nic = -1;
    HardFenceNoDrainForRemote(max_epoch, &prev_nic, &cur_nic);
    if (node_ != nullptr) {
        if (prev_nic >= 0) {
            node_->DrainImmCqBounded(static_cast<size_t>(prev_nic));
        }
        if (cur_nic >= 0 && cur_nic != prev_nic) {
            node_->DrainImmCqBounded(static_cast<size_t>(cur_nic));
        }
    }
}

void LogicalQueue::MarkRemoteEpochFenced(uint64_t epoch) {
    uint64_t cur = remote_fenced_epoch_.load(std::memory_order_relaxed);
    while (cur < epoch &&
           !remote_fenced_epoch_.compare_exchange_weak(
               cur, epoch, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

bool LogicalQueue::IsRemoteEpochFenced(uint64_t epoch) const {
    return epoch == 0 || remote_fenced_epoch_.load(std::memory_order_acquire) >= epoch;
}

void LogicalQueue::SetRemoteLogInfo(uint64_t addr, std::vector<uint32_t> rkeys) {
    std::lock_guard<std::mutex> lock(route_mu_);
    remote_log_addr_ = addr;
    remote_log_rkeys_ = std::move(rkeys);
}

bool LogicalQueue::GetRemoteLogAccess(NicId remote_nic,
                                      uint64_t* addr_out,
                                      uint32_t* rkey_out) const {
    std::lock_guard<std::mutex> lock(route_mu_);
    if (remote_log_addr_ == 0 || remote_nic >= remote_log_rkeys_.size() ||
        remote_log_rkeys_[remote_nic] == 0) {
        return false;
    }
    if (addr_out != nullptr) *addr_out = remote_log_addr_;
    if (rkey_out != nullptr) *rkey_out = remote_log_rkeys_[remote_nic];
    return true;
}

bool LogicalQueue::HasRemoteLogInfo() const {
    std::lock_guard<std::mutex> lock(route_mu_);
    return remote_log_addr_ != 0;
}

bool LogicalQueue::TryReserveOpenEpoch(uint64_t epoch) {
    std::lock_guard<std::mutex> lock(route_mu_);
    if (epoch <= path_epoch_.load() || epoch <= pending_open_epoch_) {
        return false;
    }
    pending_open_epoch_ = epoch;
    return true;
}

void LogicalQueue::ClearPendingOpenEpoch(uint64_t epoch) {
    std::lock_guard<std::mutex> lock(route_mu_);
    if (pending_open_epoch_ == epoch) {
        pending_open_epoch_ = 0;
    }
}

uint64_t LogicalQueue::PendingOpenEpoch() const {
    std::lock_guard<std::mutex> lock(route_mu_);
    return pending_open_epoch_;
}

void LogicalQueue::MarkEpochPeerReady(uint64_t epoch) {
    std::shared_ptr<RcRouteInstance> cur;
    {
        std::lock_guard<std::mutex> lock(route_mu_);
        if (active_rc_ && active_rc_->path_epoch == epoch) {
            cur = active_rc_;
        }
    }
    if (cur) {
        cur->MarkPeerRtrReady();
    }
}

void LogicalQueue::InstallActiveRoute(std::shared_ptr<RcRouteInstance> new_route,
                                      TransportTier new_tier,
                                      PathId new_path,
                                      uint64_t new_epoch,
                                      const std::string& reason,
                                      bool is_rebalance,
                                      uint64_t duration_us) {
    if (peer_) {
        peer_->PreActivateRoute(queue_id_, new_tier, new_path, policy_.load());
    }

    TransportTier prev_tier = TransportTier::kNone;
    PathId prev_path{};
    bool changed = false;
    std::shared_ptr<RcRouteInstance> retired_rc;

    {
        std::unique_lock<std::mutex> glock(gate_mu_);
        gate_cv_.wait(glock, [this]() { return !switching_; });
        if (new_epoch <= path_epoch_.load()) {
            retired_rc = std::move(new_route);
        } else {
            if (is_rebalance) {
                // Quiesce Barrier: wait for all in-flight operations on the old route to drain!
                switching_ = true;
                gate_cv_.wait(glock, [this]() { return inflight_ops_ == 0; });
            }

            {
                std::lock_guard<std::mutex> rlock(route_mu_);
                if (new_epoch <= path_epoch_.load()) {
                    retired_rc = std::move(new_route);
                } else {
                    prev_tier = active_tier_.load();
                    prev_path = active_path_;
                    if (active_rc_ && active_rc_ != new_route) {
                        if (!is_rebalance) {
                            active_rc_->SoftOrHardFence();
                        }
                        last_retired_rc_ = active_rc_;
                        retired_rc = std::move(active_rc_);
                    }
                    active_rc_ = std::move(new_route);
                    active_path_ = new_path;
                    active_tier_.store(new_tier, std::memory_order_release);
                    path_epoch_.store(new_epoch, std::memory_order_release);
                    if (pending_open_epoch_ <= new_epoch) {
                        pending_open_epoch_ = 0;
                    }
                    changed = (prev_tier != new_tier) || (prev_path != new_path) || (new_epoch > 1);
                }
            }

            if (is_rebalance) {
                switching_ = false;
            }
        }
    }
    gate_cv_.notify_all();

    if (peer_) {
        if (new_tier == TransportTier::kTcp || policy_.load() == TransportPolicy::kForceTcp) {
            peer_->tcp_mode_active.store(true, std::memory_order_seq_cst);
        }
        if (peer_->tcp_mode_active.load(std::memory_order_acquire) ||
            peer_->multi_remote_hca_active.load(std::memory_order_acquire)) {
            std::unique_lock<std::shared_mutex> tlk(peer_->tier_atomic_mu);
            peer_->RefreshTcpModeFlag();
        }
    }

    if (retired_rc) {
        if (!is_rebalance) {
            retired_rc->SoftOrHardFence();
        } else {
            retired_rc->MarkPeerRtrReady();
        }
        if (node_ != nullptr) {
            node_->RetireRcRouteAsync(std::move(retired_rc));
        } else {
            retired_rc.reset();
        }
    }

    if (peer_) {
        std::lock_guard<std::mutex> slk(peer_->switch_mu);
        peer_->switch_cv.notify_all();
    }

    if (changed && prev_tier != TransportTier::kNone) {
        if (recovery_telemetry_.load(std::memory_order_relaxed)) {
            if (!is_rebalance) {
                EmitPathEventStdout("switch_start", prev_path.local_nic);
                if (new_tier == TransportTier::kRdmaDc) {
                    EmitPathEventStdout("dcqp_active", new_path.local_nic);
                } else if (new_tier == TransportTier::kRdmaRc) {
                    EmitPathEventStdout("rc_ready", new_path.local_nic);
                }
            } else if (new_tier == TransportTier::kRdmaRc) {
                EmitPathEventStdout("rc_ready", new_path.local_nic);
            }
        }
        if (is_rebalance) {
            stat_rebalances_.fetch_add(1);
        } else {
            stat_failovers_.fetch_add(1);
        }
        FailoverEvent ev{};
        ev.queue_id = queue_id_;
        ev.peer_node_id = peer_->peer_node_id;
        ev.path_epoch = new_epoch;
        ev.from_tier = prev_tier;
        ev.to_tier = new_tier;
        ev.from_path = prev_path;
        ev.to_path = new_path;
        ev.reason = reason;
        ev.duration_us = duration_us;
        ev.is_rebalance = is_rebalance;
        node_->EmitFailoverEvent(ev);
    }
}

Status LogicalQueue::Read(void* local_buf,
                          uint64_t remote_offset,
                          uint32_t length,
                          RegId region_id) {
    OpDesc op{};
    op.op = OpType::kRead;
    op.semantics = OpSemantics::kIdempotent;
    op.region_id = region_id;
    op.local_buf = local_buf;
    op.remote_offset = remote_offset;
    op.length = length;
    return Execute(op, nullptr);
}

Status LogicalQueue::Write(const void* local_buf,
                           uint64_t remote_offset,
                           uint32_t length,
                           OpSemantics semantics,
                           RegId region_id) {
    OpDesc op{};
    op.op = OpType::kWrite;
    op.semantics = semantics;
    op.region_id = region_id;
    op.local_buf = const_cast<void*>(local_buf);
    op.remote_offset = remote_offset;
    op.length = length;
    return Execute(op, nullptr);
}

Status LogicalQueue::CompareAndSwap(uint64_t* old_val,
                                    uint64_t remote_offset,
                                    uint64_t expected,
                                    uint64_t desired,
                                    RegId region_id) {
    OpDesc op{};
    op.op = OpType::kCas;
    op.semantics = OpSemantics::kExactlyOnce;
    op.region_id = region_id;
    op.local_buf = old_val;
    op.remote_offset = remote_offset;
    op.length = sizeof(uint64_t);
    op.compare_val = expected;
    op.swap_or_add = desired;
    return Execute(op, old_val);
}

Status LogicalQueue::FetchAndAdd(uint64_t* old_val,
                                 uint64_t remote_offset,
                                 uint64_t add_val,
                                 RegId region_id) {
    return FetchAndAdd(old_val, remote_offset, add_val, region_id,
                       ToOpSemantics(default_faa_mode_.load(std::memory_order_acquire)));
}

Status LogicalQueue::FetchAndAdd(uint64_t* old_val,
                                 uint64_t remote_offset,
                                 uint64_t add_val,
                                 RegId region_id,
                                 OpSemantics semantics) {
    OpDesc op{};
    op.op = OpType::kFaa;
    op.semantics = semantics;
    op.region_id = region_id;
    op.local_buf = old_val;
    op.remote_offset = remote_offset;
    op.length = sizeof(uint64_t);
    op.swap_or_add = add_val;
    return Execute(op, old_val);
}

Status LogicalQueue::FetchAndAdd(uint64_t* old_val,
                                 uint64_t remote_offset,
                                 uint64_t add_val,
                                 OpSemantics semantics,
                                 RegId region_id) {
    return FetchAndAdd(old_val, remote_offset, add_val, region_id, semantics);
}

Status LogicalQueue::FetchAndAdd(uint64_t* old_val,
                                 uint64_t remote_offset,
                                 uint64_t add_val,
                                 FaaMode mode,
                                 RegId region_id) {
    return FetchAndAdd(old_val, remote_offset, add_val, region_id, ToOpSemantics(mode));
}

Status LogicalQueue::ExecuteRdmaOnce(const std::shared_ptr<RcRouteInstance>& route,
                                     const OpDesc& op,
                                     uint16_t slot,
                                     uint16_t ts,
                                     uint64_t cas_uid,
                                     bool track_log,
                                     uint64_t* atomic_old_out,
                                     uint64_t* faa_claimed_base_out,
                                     bool* faa_has_claimed_base_out) {
    if (!route || route->qp == nullptr || route->fenced.load()) {
        return Status::NotConnected("RC route is not active");
    }

    // Wait briefly if this is a Responder QP whose Initiator is finishing INIT->RTR->RTS (~100us).
    {
        std::unique_lock<std::mutex> rlk(route->ready_mu);
        if (!route->peer_rtr_ready && !route->fenced.load()) {
            route->ready_cv.wait_for(rlk, std::chrono::milliseconds(15), [&]() {
                return route->peer_rtr_ready || route->fenced.load();
            });
            route->peer_rtr_ready = true;
        }
    }
    if (route->fenced.load()) {
        return Status::NotConnected("RC route fenced while awaiting RTR readiness");
    }

    const NicId local_nic = static_cast<NicId>(route->path.local_nic);
    const NicId remote_nic = static_cast<NicId>(route->path.remote_nic);

    MrDesc remote_mr{};
    {
        std::lock_guard<std::mutex> lock(peer_->mu);
        if (!peer_->LookupRemoteMrLocked(op.region_id, &remote_mr)) {
            return Status::NotFound("Remote MR not found for region_id=" +
                                    std::to_string(op.region_id));
        }
    }
    if (remote_nic >= remote_mr.rkeys.size()) {
        return Status::InvalidArgument("Remote MR lacks rkey for remote_nic=" +
                                       std::to_string(remote_nic));
    }
    if (op.remote_offset > remote_mr.size || op.length > remote_mr.size - op.remote_offset) {
        return Status::OutOfBounds("RDMA op exceeds remote MR bounds");
    }

    // Orthogonal 2D key translation: lkey from local_nic, rkey from remote_nic!
    const uint64_t remote_addr = remote_mr.addr + op.remote_offset;
    const uint32_t remote_rkey = remote_mr.rkeys[remote_nic];
    const size_t max_payload_bounce = bounce_size_ - kBounceMetaReserve;

    auto post_and_poll = [&](ibv_send_wr* wr) -> Status {
        struct SqInflightGuard {
            RcRouteInstance* inst;
            explicit SqInflightGuard(RcRouteInstance* r) : inst(r) {
                inst->sq_inflight.fetch_add(1, std::memory_order_seq_cst);
            }
            ~SqInflightGuard() {
                inst->sq_inflight.fetch_sub(1, std::memory_order_seq_cst);
            }
        } sq_guard(route.get());

        std::lock_guard<FastSpinLock> sq_lock(route->sq_mu);
        if (route->fenced.load(std::memory_order_seq_cst)) {
            return Status::TransportError("QP fenced before post_send");
        }
        ibv_send_wr* bad = nullptr;
        const int rc = ibv_post_send(route->qp, wr, &bad);
        if (rc != 0) {
            return Status::TransportError("ibv_post_send failed: " + std::string(std::strerror(rc)));
        }

        uint64_t deadline = 0;
        uint32_t spin = 0;
        RcRouteInstance::MinimalWc wc{};
        while (true) {
            int n = route->PollSendMinimal(1, &wc);
            if (n > 0) {
                if (wc.status == IBV_WC_SUCCESS) {
                    return Status::Ok();
                }
                if (WcIsPathError(wc.status)) {
                    return Status::TransportError("RDMA WC error status=" +
                                                  std::to_string(wc.status));
                }
                return Status::Internal("Non-recoverable WC error status=" +
                                        std::to_string(wc.status));
            }
            if (n < 0) {
                return Status::TransportError("ibv_poll_cq failed");
            }
            if ((++spin & 63u) == 0) {
                if (deadline == 0) {
                    deadline = SteadyUs() +
                               static_cast<uint64_t>(node_->config_.health.op_timeout_ms) * 1000ull;
                } else if (SteadyUs() >= deadline) {
                    break;
                }
            }
        }
        return Status::Timeout("RDMA send CQ poll timed out");
    };

    if (op.op == OpType::kRead) {
        uint32_t lkey = 0;
        const bool direct = node_->FindLocalMrForBuf(op.local_buf, op.length, local_nic, &lkey);
        if (!direct && op.length > max_payload_bounce) {
            return Status::InvalidArgument("Unregistered RDMA Read exceeds bounce buffer size");
        }
        std::unique_lock<std::mutex> blk(bounce_mu_, std::defer_lock);
        if (!direct) {
            blk.lock();
            lkey = bounce_mrs_[local_nic]->lkey;
        }
        void* dst = direct ? op.local_buf : bounce_buf_;

        ibv_sge sge{reinterpret_cast<uintptr_t>(dst), op.length, lkey};
        ibv_send_wr wr{};
        wr.wr_id = 1;
        wr.sg_list = &sge;
        wr.num_sge = 1;
        wr.opcode = IBV_WR_RDMA_READ;
        wr.send_flags = IBV_SEND_SIGNALED;
        wr.wr.rdma.remote_addr = remote_addr;
        wr.wr.rdma.rkey = remote_rkey;

        Status st = post_and_poll(&wr);
        if (st.ok() && !direct && op.length > 0) {
            std::memcpy(op.local_buf, bounce_buf_, op.length);
        }
        return st;
    }

    if (op.op == OpType::kWrite) {
        uint32_t lkey = 0;
        const bool direct = node_->FindLocalMrForBuf(op.local_buf, op.length, local_nic, &lkey);
        if (!direct && op.length > max_payload_bounce) {
            return Status::InvalidArgument("Unregistered RDMA Write exceeds bounce buffer size");
        }
        std::unique_lock<std::mutex> blk(bounce_mu_, std::defer_lock);
        if (!direct) {
            blk.lock();
            if (op.length > 0) {
                std::memcpy(bounce_buf_, op.local_buf, op.length);
            }
            lkey = bounce_mrs_[local_nic]->lkey;
        }
        void* src = direct ? op.local_buf : bounce_buf_;

        ibv_sge sge{reinterpret_cast<uintptr_t>(src), op.length, lkey};
        ibv_send_wr wr{};
        wr.wr_id = 2;
        wr.sg_list = &sge;
        wr.num_sge = 1;
        wr.wr.rdma.remote_addr = remote_addr;
        wr.wr.rdma.rkey = remote_rkey;
        if (op.length <= 64) {
            wr.send_flags |= IBV_SEND_INLINE;
        }

        if (track_log && !blind_retransmit_.load()) {
            uint64_t log_base = 0;
            uint32_t log_rkey = 0;
            if (onesided_witness_.load(std::memory_order_relaxed) &&
                GetRemoteLogAccess(remote_nic, &log_base, &log_rkey)) {
                wr.opcode = IBV_WR_RDMA_WRITE;
                CompletionLogSlot log_slot{ts, 1, 0, 0};
                ibv_sge log_sge{reinterpret_cast<uintptr_t>(&log_slot),
                                static_cast<uint32_t>(sizeof(CompletionLogSlot)), 0};
                ibv_send_wr log_wr{};
                log_wr.wr_id = 2;
                log_wr.sg_list = &log_sge;
                log_wr.num_sge = 1;
                log_wr.opcode = IBV_WR_RDMA_WRITE;
                log_wr.send_flags = IBV_SEND_INLINE | IBV_SEND_SIGNALED;
                log_wr.wr.rdma.remote_addr =
                    log_base + static_cast<uint64_t>(slot) * sizeof(CompletionLogSlot);
                log_wr.wr.rdma.rkey = log_rkey;
                wr.next = &log_wr;
                return post_and_poll(&wr);
            }
            wr.opcode = IBV_WR_RDMA_WRITE_WITH_IMM;
            wr.imm_data = htonl(PackImmTag(ts, slot));
        } else {
            wr.opcode = IBV_WR_RDMA_WRITE;
        }
        wr.send_flags |= IBV_SEND_SIGNALED;

        return post_and_poll(&wr);
    }

    if (op.op == OpType::kCas) {
        if ((remote_addr & (alignof(uint64_t) - 1u)) != 0) {
            return Status::InvalidArgument("RDMA CAS target must be 8-byte aligned");
        }
        const bool use_two_phase = track_log && (cas_uid != 0) && !blind_retransmit_.load();
        const uint32_t blkey = bounce_mrs_[local_nic]->lkey;
        uint8_t* meta_base = bounce_buf_ + max_payload_bounce;
        auto* atom_res = reinterpret_cast<uint64_t*>(meta_base);

        PeerSession::ScopedRdmaAtomicGuard tier_guard(peer_);
        std::unique_lock<std::mutex> blk(bounce_mu_);
        *atom_res = 0;

        ibv_sge sge{reinterpret_cast<uintptr_t>(atom_res), sizeof(uint64_t), blkey};
        ibv_send_wr wr{};
        wr.wr_id = 3;
        wr.sg_list = &sge;
        wr.num_sge = 1;
        wr.opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
        wr.send_flags = IBV_SEND_SIGNALED;
        wr.wr.atomic.remote_addr = remote_addr;
        wr.wr.atomic.rkey = remote_rkey;
        wr.wr.atomic.compare_add = op.compare_val;
        wr.wr.atomic.swap = use_two_phase ? cas_uid : op.swap_or_add;

        Status st = post_and_poll(&wr);
        if (!st.ok()) {
            return st;
        }

        const uint64_t observed_old = *atom_res;
        if (!IsCasUid(op.compare_val) && IsCasUid(observed_old)) {
            // Target word is momentarily locked by another worker's 2-phase `cas_uid`.
            // Return `kAgain` immediately so caller releases `inflight_ops_` (never starving
            // background `InstallActiveRoute` quiesce barriers or `peer->switch_mu`)!
            return Status::Again("RDMA CAS target temporarily claimed by peer cas_uid");
        }

        if (use_two_phase && observed_old == op.compare_val) {
            // Phase 2: swap cas_uid -> desired, pipelined in ONE doorbell behind the 16B
            // inline completion-log witness write (`lwr -> p2_wr`) so RC FIFO ordering
            // guarantees witness visibility before `cas_uid` is released in just 2 RTTs!
            auto* p2_res = reinterpret_cast<uint64_t*>(meta_base + 128);
            ibv_sge p2_sge{reinterpret_cast<uintptr_t>(p2_res), sizeof(uint64_t), blkey};
            ibv_send_wr p2_wr{};
            p2_wr.wr_id = 5;
            p2_wr.sg_list = &p2_sge;
            p2_wr.num_sge = 1;
            p2_wr.opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
            p2_wr.send_flags = IBV_SEND_SIGNALED;
            p2_wr.wr.atomic.remote_addr = remote_addr;
            p2_wr.wr.atomic.rkey = remote_rkey;
            p2_wr.wr.atomic.compare_add = cas_uid;
            p2_wr.wr.atomic.swap = op.swap_or_add;

            uint64_t log_base_addr = 0;
            uint32_t log_rkey = 0;
            if (GetRemoteLogAccess(remote_nic, &log_base_addr, &log_rkey)) {
                auto* log_staging = reinterpret_cast<CompletionLogSlot*>(meta_base + 64);
                log_staging->time_stamp = ts;
                log_staging->finished = 1;
                log_staging->reserved = 0;
                log_staging->cas_old_value = observed_old;

                ibv_sge lsge{reinterpret_cast<uintptr_t>(log_staging),
                             sizeof(CompletionLogSlot), blkey};
                ibv_send_wr lwr{};
                lwr.wr_id = 4;
                lwr.sg_list = &lsge;
                lwr.num_sge = 1;
                lwr.next = &p2_wr;
                lwr.opcode = IBV_WR_RDMA_WRITE;
                lwr.send_flags = IBV_SEND_INLINE;
                lwr.wr.rdma.remote_addr =
                    log_base_addr + static_cast<uint64_t>(slot) * sizeof(CompletionLogSlot);
                lwr.wr.rdma.rkey = log_rkey;

                st = post_and_poll(&lwr);
            } else {
                st = post_and_poll(&p2_wr);
            }
            if (!st.ok()) {
                return st;
            }
        }

        if (atomic_old_out != nullptr) {
            *atomic_old_out = observed_old;
        }
        if (op.local_buf != nullptr) {
            std::memcpy(op.local_buf, &observed_old, sizeof(uint64_t));
        }
        return Status::Ok();
    }

    if (op.op == OpType::kFaa) {
        if ((remote_addr & (alignof(uint64_t) - 1u)) != 0) {
            return Status::InvalidArgument("RDMA FAA target must be 8-byte aligned");
        }
        auto consume_test_fault = [&](FaaFaultPointForTest want) -> bool {
            if (__builtin_expect(test_faa_fault_.load(std::memory_order_relaxed) == 0, 1)) {
                return false;
            }
            uint8_t exp_pt = static_cast<uint8_t>(want);
            return test_faa_fault_.compare_exchange_strong(exp_pt, 0, std::memory_order_acq_rel);
        };

        const bool use_cas_faa = track_log && (cas_uid != 0) && !blind_retransmit_.load();
        const uint32_t blkey = bounce_mrs_[local_nic]->lkey;
        uint8_t* meta_base = bounce_buf_ + max_payload_bounce;

        // Mode 1: One-sided native hardware FETCH_AND_ADD (user accepts blind retransmit).
        if (!use_cas_faa) {
            if (__builtin_expect(consume_test_fault(FaaFaultPointForTest::kBeforePhase1), 0)) {
                route->EnsureHwFenced();
                return Status::TransportError("injected pre-exec fault on blind FAA");
            }
            PeerSession::ScopedRdmaAtomicGuard tier_guard(peer_);
            std::lock_guard<std::mutex> blk(bounce_mu_);
            auto* atom_res = reinterpret_cast<uint64_t*>(meta_base);
            *atom_res = 0;
            ibv_sge sge{reinterpret_cast<uintptr_t>(atom_res), sizeof(uint64_t), blkey};
            ibv_send_wr wr{};
            wr.wr_id = 6;
            wr.sg_list = &sge;
            wr.num_sge = 1;
            wr.opcode = IBV_WR_ATOMIC_FETCH_AND_ADD;
            wr.send_flags = IBV_SEND_SIGNALED;
            wr.wr.atomic.remote_addr = remote_addr;
            wr.wr.atomic.rkey = remote_rkey;
            wr.wr.atomic.compare_add = op.swap_or_add;
            Status st = post_and_poll(&wr);
            if (!st.ok()) {
                return st;
            }
            if (__builtin_expect(consume_test_fault(FaaFaultPointForTest::kBlindAfterExecLostAck),
                                 0)) {
                route->EnsureHwFenced();
                return Status::Timeout("injected post-exec lost ACK on blind FAA");
            }
            const uint64_t old_v = *atom_res;
            if (atomic_old_out != nullptr) *atomic_old_out = old_v;
            if (op.local_buf != nullptr) std::memcpy(op.local_buf, &old_v, sizeof(uint64_t));
            return Status::Ok();
        }

        // Mode 2: One-sided 2-phase UID-CAS + inline CompletionLogSlot witness FAA
        //         (strictly Exactly-Once; never double-applied on failover/retransmission).
        uint64_t log_base_addr = 0;
        uint32_t log_rkey = 0;
        if (!GetRemoteLogAccess(remote_nic, &log_base_addr, &log_rkey)) {
            return Status::NotConnected("Remote completion log MR unavailable for CAS-FAA");
        }

        if (__builtin_expect(consume_test_fault(FaaFaultPointForTest::kBeforePhase1), 0)) {
            route->EnsureHwFenced();
            return Status::TransportError("injected pre-Phase-1 fault on CAS-FAA");
        }

        uint64_t expected = LookupFaaHint(op.region_id, op.remote_offset);
        // Bound in-call retries to a small fast burst (`kMaxFastRetries = 8`) and return `kAgain`
        // immediately whenever `IsCasUid(observed_old)` is encountered, so `LogicalQueue::Execute`
        // releases `inflight_ops_` between waits and NEVER blocks background `InstallActiveRoute`
        // quiesce barriers (`peer->switch_mu`) while a recovering peer releases its `cas_uid`!
        constexpr int kMaxFastRetries = 8;
        for (int fast_try = 0; fast_try < kMaxFastRetries; ++fast_try) {
            if (IsCasUid(expected)) {
                std::lock_guard<std::mutex> blk(bounce_mu_);
                auto* atom_res = reinterpret_cast<uint64_t*>(meta_base);
                *atom_res = 0;
                ibv_sge rsge{reinterpret_cast<uintptr_t>(atom_res), sizeof(uint64_t), blkey};
                ibv_send_wr rwr{};
                rwr.wr_id = 7;
                rwr.sg_list = &rsge;
                rwr.num_sge = 1;
                rwr.opcode = IBV_WR_RDMA_READ;
                rwr.send_flags = IBV_SEND_SIGNALED;
                rwr.wr.rdma.remote_addr = remote_addr;
                rwr.wr.rdma.rkey = remote_rkey;
                Status rst = post_and_poll(&rwr);
                if (!rst.ok()) {
                    return rst;
                }
                expected = *atom_res;
                if (IsCasUid(expected)) {
                    return Status::Again("RDMA CAS-FAA target temporarily claimed by peer cas_uid");
                }
            }

            PeerSession::ScopedRdmaAtomicGuard tier_guard(peer_);
            std::unique_lock<std::mutex> blk(bounce_mu_);
            auto* atom_res = reinterpret_cast<uint64_t*>(meta_base);

            if (faa_claimed_base_out != nullptr) {
                *faa_claimed_base_out = expected;
            }
            if (faa_has_claimed_base_out != nullptr) {
                *faa_has_claimed_base_out = true;
            }

            *atom_res = 0;
            ibv_sge sge{reinterpret_cast<uintptr_t>(atom_res), sizeof(uint64_t), blkey};
            ibv_send_wr wr{};
            wr.wr_id = 8;
            wr.sg_list = &sge;
            wr.num_sge = 1;
            wr.opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
            wr.send_flags = IBV_SEND_SIGNALED;
            wr.wr.atomic.remote_addr = remote_addr;
            wr.wr.atomic.rkey = remote_rkey;
            wr.wr.atomic.compare_add = expected;
            wr.wr.atomic.swap = cas_uid;

            Status st = post_and_poll(&wr);
            if (!st.ok()) {
                return st;
            }

            const uint64_t observed_old = *atom_res;
            if (observed_old == expected) {
                if (__builtin_expect(
                        consume_test_fault(FaaFaultPointForTest::kAfterPhase1BeforePhase2), 0)) {
                    route->EnsureHwFenced();
                    return Status::Timeout("injected fault after Phase 1 before Phase 2");
                }

                const uint64_t desired = observed_old + op.swap_or_add;
                auto* log_staging = reinterpret_cast<CompletionLogSlot*>(meta_base + 64);
                log_staging->time_stamp = ts;
                log_staging->finished = 1;
                log_staging->reserved = 0;
                log_staging->cas_old_value = observed_old;

                ibv_sge lsge{reinterpret_cast<uintptr_t>(log_staging), sizeof(CompletionLogSlot),
                             blkey};
                ibv_send_wr lwr{};
                lwr.wr_id = 9;
                lwr.sg_list = &lsge;
                lwr.num_sge = 1;
                lwr.opcode = IBV_WR_RDMA_WRITE;
                lwr.send_flags = IBV_SEND_INLINE;
                lwr.wr.rdma.remote_addr =
                    log_base_addr + static_cast<uint64_t>(slot) * sizeof(CompletionLogSlot);
                lwr.wr.rdma.rkey = log_rkey;

                if (__builtin_expect(
                        consume_test_fault(FaaFaultPointForTest::kAfterWitnessBeforePhase2), 0)) {
                    lwr.next = nullptr;
                    lwr.send_flags |= IBV_SEND_SIGNALED;
                    Status wst = post_and_poll(&lwr);
                    if (!wst.ok()) {
                        return wst;
                    }
                    route->EnsureHwFenced();
                    return Status::Timeout("injected fault after witness write before Phase 2");
                }

                auto* p2_res = reinterpret_cast<uint64_t*>(meta_base + 128);
                *p2_res = 0;
                ibv_sge p2_sge{reinterpret_cast<uintptr_t>(p2_res), sizeof(uint64_t), blkey};
                ibv_send_wr p2_wr{};
                p2_wr.wr_id = 10;
                p2_wr.sg_list = &p2_sge;
                p2_wr.num_sge = 1;
                p2_wr.opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
                p2_wr.send_flags = IBV_SEND_SIGNALED;
                p2_wr.wr.atomic.remote_addr = remote_addr;
                p2_wr.wr.atomic.rkey = remote_rkey;
                p2_wr.wr.atomic.compare_add = cas_uid;
                p2_wr.wr.atomic.swap = desired;

                lwr.next = &p2_wr;
                st = post_and_poll(&lwr);
                if (!st.ok()) {
                    return st;
                }

                if (__builtin_expect(consume_test_fault(FaaFaultPointForTest::kAfterPhase2LostAck),
                                     0)) {
                    route->EnsureHwFenced();
                    return Status::Timeout("injected lost ACK after Phase 2 commit");
                }

                UpdateFaaHint(op.region_id, op.remote_offset, desired);
                if (atomic_old_out != nullptr) {
                    *atomic_old_out = observed_old;
                }
                if (op.local_buf != nullptr) {
                    std::memcpy(op.local_buf, &observed_old, sizeof(uint64_t));
                }
                return Status::Ok();
            }

            if (faa_has_claimed_base_out != nullptr) {
                *faa_has_claimed_base_out = false;
            }
            if (IsCasUid(observed_old)) {
                return Status::Again("RDMA CAS-FAA target temporarily claimed by peer cas_uid");
            }
            UpdateFaaHint(op.region_id, op.remote_offset, observed_old);
            expected = observed_old;
        }
        return Status::Again("RDMA CAS-FAA fast retry burst yielded for fairness");
    }

    return Status::NotSupported("Unsupported OpType");
}

Status LogicalQueue::ExecuteDcOnce(PathId path,
                                   const OpDesc& op,
                                   uint16_t slot,
                                   uint16_t ts,
                                   uint64_t cas_uid,
                                   bool track_log,
                                   uint64_t* atomic_old_out,
                                   uint64_t* faa_claimed_base_out,
                                   bool* faa_has_claimed_base_out) {
    if (!node_->dc_plugin_ || !path.valid()) {
        return Status::NotConnected("DCQP bridge route is not active");
    }

    const NicId local_nic = static_cast<NicId>(path.local_nic);
    const NicId remote_nic = static_cast<NicId>(path.remote_nic);
    if (local_nic >= bounce_mrs_.size()) {
        return Status::InvalidArgument("Invalid local_nic in ExecuteDcOnce");
    }

    MrDesc remote_mr{};
    {
        std::lock_guard<std::mutex> lock(peer_->mu);
        if (!peer_->LookupRemoteMrLocked(op.region_id, &remote_mr)) {
            return Status::NotFound("Remote MR not found for region_id=" +
                                    std::to_string(op.region_id));
        }
    }
    if (remote_nic >= remote_mr.rkeys.size()) {
        return Status::InvalidArgument("Remote MR lacks rkey for remote_nic=" +
                                       std::to_string(remote_nic));
    }
    if (op.remote_offset > remote_mr.size || op.length > remote_mr.size - op.remote_offset) {
        return Status::OutOfBounds("DCQP op exceeds remote MR bounds");
    }

    const uint64_t remote_addr = remote_mr.addr + op.remote_offset;
    const uint32_t remote_rkey = remote_mr.rkeys[remote_nic];
    const uint32_t timeout_ms = node_->config_.health.op_timeout_ms;
    const size_t max_payload_bounce = bounce_size_ - kBounceMetaReserve;
    uint8_t* meta_base = bounce_buf_ + max_payload_bounce;

    if (op.op == OpType::kRead) {
        uint32_t lkey = 0;
        const bool direct = node_->FindLocalMrForBuf(op.local_buf, op.length, local_nic, &lkey);
        if (!direct && op.length > max_payload_bounce) {
            return Status::InvalidArgument("Unregistered DCQP Read exceeds bounce buffer size");
        }
        std::unique_lock<std::mutex> blk(bounce_mu_, std::defer_lock);
        if (!direct) {
            blk.lock();
            lkey = bounce_mrs_[local_nic]->lkey;
        }
        void* dst = direct ? op.local_buf : bounce_buf_;

        Status st = node_->dc_plugin_->Read(peer_->peer_node_id, path, queue_id_, dst, lkey,
                                            remote_addr, remote_rkey, op.length, timeout_ms);
        if (st.ok() && !direct && op.length > 0) {
            std::memcpy(op.local_buf, bounce_buf_, op.length);
        }
        return st;
    }

    if (op.op == OpType::kWrite) {
        uint32_t lkey = 0;
        const bool direct = node_->FindLocalMrForBuf(op.local_buf, op.length, local_nic, &lkey);
        if (!direct && op.length > max_payload_bounce) {
            return Status::InvalidArgument("Unregistered DCQP Write exceeds bounce buffer size");
        }
        uint64_t log_base_addr = 0;
        uint32_t log_remote_rkey = 0;
        const bool log_write = track_log && !blind_retransmit_.load() &&
                               GetRemoteLogAccess(remote_nic, &log_base_addr, &log_remote_rkey);

        std::unique_lock<std::mutex> blk(bounce_mu_, std::defer_lock);
        if (!direct || log_write) {
            blk.lock();
        }
        if (!direct) {
            if (op.length > 0) {
                std::memcpy(bounce_buf_, op.local_buf, op.length);
            }
            lkey = bounce_mrs_[local_nic]->lkey;
        }
        const void* src = direct ? op.local_buf : bounce_buf_;

        const void* log_local = nullptr;
        uint32_t log_lkey = 0;
        uint64_t log_remote_addr = 0;
        if (log_write) {
            auto* log_staging = reinterpret_cast<CompletionLogSlot*>(meta_base + 64);
            log_staging->time_stamp = ts;
            log_staging->finished = 1;
            log_staging->reserved = 0;
            log_staging->cas_old_value = 0;
            log_local = log_staging;
            log_lkey = bounce_mrs_[local_nic]->lkey;
            log_remote_addr =
                log_base_addr + static_cast<uint64_t>(slot) * sizeof(CompletionLogSlot);
        }

        return node_->dc_plugin_->Write(peer_->peer_node_id, path, queue_id_, src, lkey,
                                        remote_addr, remote_rkey, op.length, log_local, log_lkey,
                                        log_remote_addr, log_remote_rkey, timeout_ms);
    }

    if (op.op == OpType::kCas) {
        if ((remote_addr & (alignof(uint64_t) - 1u)) != 0) {
            return Status::InvalidArgument("DCQP CAS target must be 8-byte aligned");
        }
        const bool use_two_phase = track_log && (cas_uid != 0) && !blind_retransmit_.load();
        uint64_t log_base_addr = 0;
        uint32_t log_rkey = 0;
        const bool has_remote_log =
            use_two_phase && GetRemoteLogAccess(remote_nic, &log_base_addr, &log_rkey);
        const uint32_t blkey = bounce_mrs_[local_nic]->lkey;

        PeerSession::ScopedRdmaAtomicGuard tier_guard(peer_);
        std::unique_lock<std::mutex> blk(bounce_mu_);
        auto* atom_res = reinterpret_cast<uint64_t*>(meta_base);

        uint64_t observed_old = 0;
        Status st = node_->dc_plugin_->CompareAndSwap(
            peer_->peer_node_id, path, queue_id_, atom_res, blkey, remote_addr, remote_rkey,
            op.compare_val, use_two_phase ? cas_uid : op.swap_or_add, &observed_old,
            timeout_ms);
        if (!st.ok()) {
            return st;
        }

        if (!IsCasUid(op.compare_val) && IsCasUid(observed_old)) {
            return Status::Again("DCQP CAS target temporarily claimed by peer cas_uid");
        }

        if (use_two_phase && observed_old == op.compare_val) {
            if (has_remote_log) {
                auto* log_staging = reinterpret_cast<CompletionLogSlot*>(meta_base + 64);
                log_staging->time_stamp = ts;
                log_staging->finished = 1;
                log_staging->reserved = 0;
                log_staging->cas_old_value = observed_old;

                const uint64_t log_remote_addr =
                    log_base_addr + static_cast<uint64_t>(slot) * sizeof(CompletionLogSlot);
                st = node_->dc_plugin_->Write(
                    peer_->peer_node_id, path, queue_id_, log_staging, blkey, log_remote_addr,
                    log_rkey, sizeof(CompletionLogSlot), nullptr, 0, 0, 0, timeout_ms);
                if (!st.ok()) {
                    return st;
                }
            }

            auto* p2_res = reinterpret_cast<uint64_t*>(meta_base + 128);
            uint64_t dummy = 0;
            st = node_->dc_plugin_->CompareAndSwap(
                peer_->peer_node_id, path, queue_id_, p2_res, blkey, remote_addr, remote_rkey,
                cas_uid, op.swap_or_add, &dummy, timeout_ms);
            if (!st.ok()) {
                return st;
            }
        }

        if (atomic_old_out != nullptr) {
            *atomic_old_out = observed_old;
        }
        if (op.local_buf != nullptr) {
            std::memcpy(op.local_buf, &observed_old, sizeof(uint64_t));
        }
        return Status::Ok();
    }

    if (op.op == OpType::kFaa) {
        if ((remote_addr & (alignof(uint64_t) - 1u)) != 0) {
            return Status::InvalidArgument("DCQP FAA target must be 8-byte aligned");
        }
        auto consume_test_fault = [&](FaaFaultPointForTest want) -> bool {
            if (__builtin_expect(test_faa_fault_.load(std::memory_order_relaxed) == 0, 1)) {
                return false;
            }
            uint8_t exp_pt = static_cast<uint8_t>(want);
            return test_faa_fault_.compare_exchange_strong(exp_pt, 0, std::memory_order_acq_rel);
        };

        const bool use_cas_faa = track_log && (cas_uid != 0) && !blind_retransmit_.load();
        const uint32_t blkey = bounce_mrs_[local_nic]->lkey;

        // Mode 1: One-sided native hardware FETCH_AND_ADD over DCQP (blind retransmit).
        if (!use_cas_faa) {
            if (__builtin_expect(consume_test_fault(FaaFaultPointForTest::kBeforePhase1), 0)) {
                return Status::TransportError("injected pre-exec fault on DCQP blind FAA");
            }
            PeerSession::ScopedRdmaAtomicGuard tier_guard(peer_);
            std::unique_lock<std::mutex> blk(bounce_mu_);
            auto* atom_res = reinterpret_cast<uint64_t*>(meta_base);
            uint64_t observed_old = 0;
            Status st = node_->dc_plugin_->FetchAndAdd(
                peer_->peer_node_id, path, queue_id_, atom_res, blkey, remote_addr, remote_rkey,
                op.swap_or_add, &observed_old, timeout_ms);
            if (st.code() == StatusCode::kNotSupported &&
                policy_.load() != TransportPolicy::kForceRdma &&
                node_->config_.enable_tcp_fallback) {
                if (blk.owns_lock()) blk.unlock();
                tier_guard.Release();
                return ExecuteTcpRmaOnce(op, /*imm_tag=*/0, atomic_old_out);
            }
            if (st.ok() &&
                __builtin_expect(consume_test_fault(FaaFaultPointForTest::kBlindAfterExecLostAck),
                                 0)) {
                return Status::Timeout("injected post-exec lost ACK on DCQP blind FAA");
            }
            if (st.ok()) {
                if (atomic_old_out != nullptr) *atomic_old_out = observed_old;
                if (op.local_buf != nullptr) {
                    std::memcpy(op.local_buf, &observed_old, sizeof(uint64_t));
                }
            }
            return st;
        }

        // Mode 2: One-sided 2-phase UID-CAS + CompletionLogSlot witness FAA over DCQP.
        uint64_t log_base_addr = 0;
        uint32_t log_rkey = 0;
        if (!GetRemoteLogAccess(remote_nic, &log_base_addr, &log_rkey)) {
            return Status::NotConnected("Remote completion log MR unavailable for DCQP CAS-FAA");
        }
        if (__builtin_expect(consume_test_fault(FaaFaultPointForTest::kBeforePhase1), 0)) {
            return Status::TransportError("injected pre-Phase-1 fault on DCQP CAS-FAA");
        }

        uint64_t expected = LookupFaaHint(op.region_id, op.remote_offset);
        constexpr int kMaxFastRetries = 8;
        for (int fast_try = 0; fast_try < kMaxFastRetries; ++fast_try) {
            if (IsCasUid(expected)) {
                std::lock_guard<std::mutex> blk(bounce_mu_);
                auto* atom_res = reinterpret_cast<uint64_t*>(meta_base);
                *atom_res = 0;
                Status rst = node_->dc_plugin_->Read(peer_->peer_node_id, path, queue_id_, atom_res,
                                                     blkey, remote_addr, remote_rkey,
                                                     sizeof(uint64_t), timeout_ms);
                if (!rst.ok()) {
                    return rst;
                }
                expected = *atom_res;
                if (IsCasUid(expected)) {
                    return Status::Again("DCQP CAS-FAA target temporarily claimed by peer cas_uid");
                }
            }

            PeerSession::ScopedRdmaAtomicGuard tier_guard(peer_);
            std::unique_lock<std::mutex> blk(bounce_mu_);
            auto* atom_res = reinterpret_cast<uint64_t*>(meta_base);

            if (faa_claimed_base_out != nullptr) {
                *faa_claimed_base_out = expected;
            }
            if (faa_has_claimed_base_out != nullptr) {
                *faa_has_claimed_base_out = true;
            }

            uint64_t observed_old = 0;
            Status st = node_->dc_plugin_->CompareAndSwap(
                peer_->peer_node_id, path, queue_id_, atom_res, blkey, remote_addr, remote_rkey,
                expected, cas_uid, &observed_old, timeout_ms);
            if (!st.ok()) {
                return st;
            }

            if (observed_old == expected) {
                if (__builtin_expect(
                        consume_test_fault(FaaFaultPointForTest::kAfterPhase1BeforePhase2), 0)) {
                    return Status::TransportError(
                        "injected DCQP fault after Phase 1 CAS(expected->cas_uid)");
                }

                const uint64_t desired = observed_old + op.swap_or_add;
                auto* log_staging = reinterpret_cast<CompletionLogSlot*>(meta_base + 64);
                log_staging->time_stamp = ts;
                log_staging->finished = 1;
                log_staging->reserved = 0;
                log_staging->cas_old_value = observed_old;

                const uint64_t log_remote_addr =
                    log_base_addr + static_cast<uint64_t>(slot) * sizeof(CompletionLogSlot);
                st = node_->dc_plugin_->Write(
                    peer_->peer_node_id, path, queue_id_, log_staging, blkey, log_remote_addr,
                    log_rkey, sizeof(CompletionLogSlot), nullptr, 0, 0, 0, timeout_ms);
                if (!st.ok()) {
                    return st;
                }

                if (__builtin_expect(
                        consume_test_fault(FaaFaultPointForTest::kAfterWitnessBeforePhase2), 0)) {
                    return Status::TransportError(
                        "injected DCQP fault after witness write before Phase 2 CAS");
                }

                auto* p2_res = reinterpret_cast<uint64_t*>(meta_base + 128);
                uint64_t dummy = 0;
                st = node_->dc_plugin_->CompareAndSwap(
                    peer_->peer_node_id, path, queue_id_, p2_res, blkey, remote_addr, remote_rkey,
                    cas_uid, desired, &dummy, timeout_ms);
                if (!st.ok()) {
                    return st;
                }

                if (__builtin_expect(consume_test_fault(FaaFaultPointForTest::kAfterPhase2LostAck),
                                     0)) {
                    return Status::Timeout("injected DCQP lost ACK after Phase 2 commit");
                }

                UpdateFaaHint(op.region_id, op.remote_offset, desired);
                if (atomic_old_out != nullptr) {
                    *atomic_old_out = observed_old;
                }
                if (op.local_buf != nullptr) {
                    std::memcpy(op.local_buf, &observed_old, sizeof(uint64_t));
                }
                return Status::Ok();
            }

            if (faa_has_claimed_base_out != nullptr) {
                *faa_has_claimed_base_out = false;
            }
            if (IsCasUid(observed_old)) {
                return Status::Again("DCQP CAS-FAA target temporarily claimed by peer cas_uid");
            }
            UpdateFaaHint(op.region_id, op.remote_offset, observed_old);
            expected = observed_old;
        }
        return Status::Again("DCQP CAS-FAA fast retry burst yielded for fairness");
    }

    return Status::NotSupported("Unsupported OpType");
}

Status LogicalQueue::ExecuteTcpRmaOnce(const OpDesc& op,
                                       uint32_t imm_tag,
                                       uint64_t* atomic_old_out) {
    if (!node_->config_.enable_tcp_fallback) {
        return Status::NotSupported("TCP fallback is disabled");
    }

    CtrlOpcode opcode = CtrlOpcode::kTcpRmaRead;
    TcpRmaWireReq req{};
    req.region_id = op.region_id;
    req.imm_tag = imm_tag;
    req.queue_id = queue_id_;
    req.remote_offset = op.remote_offset;
    req.length = op.length;

    switch (op.op) {
        case OpType::kRead:
            opcode = CtrlOpcode::kTcpRmaRead;
            break;
        case OpType::kWrite:
            opcode = CtrlOpcode::kTcpRmaWrite;
            if (op.length > 0 && op.local_buf != nullptr) {
                const auto* p = static_cast<const uint8_t*>(op.local_buf);
                req.data.assign(p, p + op.length);
            }
            break;
        case OpType::kCas:
            opcode = CtrlOpcode::kTcpRmaCas;
            req.compare_or_arg = op.compare_val;
            req.swap_or_add = op.swap_or_add;
            break;
        case OpType::kFaa:
            opcode = CtrlOpcode::kTcpRmaFaa;
            req.swap_or_add = op.swap_or_add;
            break;
    }

    const std::vector<uint8_t> encoded_req = EncodeTcpRmaReq(req);
    const uint64_t retry_deadline =
        SteadyUs() +
        static_cast<uint64_t>(std::max<uint32_t>(node_->config_.health.op_timeout_ms, 500u)) *
            2000ull;
    TcpRmaWireResp resp{};

    while (true) {
        // Cross-tier atomic isolation (`IBV_ATOMIC_HCA` vs CPU `LOCK CMPXCHG`/`XADD`):
        // Exclusively serialize TCP CAS/FAA against any sibling RDMA CAS/FAA on this PeerSession,
        // releasing `tier_lk` if responder reports `kAgain` (in-flight crashed RDMA `cas_uid`).
        std::unique_lock<std::shared_mutex> tier_lk;
        if ((op.op == OpType::kCas || op.op == OpType::kFaa) && peer_) {
            peer_->tcp_mode_active.store(true, std::memory_order_seq_cst);
            tier_lk = std::unique_lock<std::shared_mutex>(peer_->tier_atomic_mu);
            peer_->WaitSiblingRcQuiescent(queue_id_);
        }

        CtrlOpcode resp_op{};
        std::vector<uint8_t> resp_buf;
        Status st = node_->ctrl_mux_->SendRequest(
            peer_->peer_node_id, opcode, encoded_req, &resp_op, &resp_buf,
            node_->config_.health.op_timeout_ms);
        if (!st.ok()) {
            return st;
        }
        if (resp_op != CtrlOpcode::kTcpRmaResp) {
            return Status::TransportError("Unexpected TCP RMA response opcode");
        }

        resp = TcpRmaWireResp{};
        st = DecodeTcpRmaResp(resp_buf.data(), resp_buf.size(), &resp);
        if (!st.ok()) {
            return st;
        }
        if (resp.status_code == static_cast<uint32_t>(StatusCode::kAgain) &&
            SteadyUs() < retry_deadline) {
            if (tier_lk.owns_lock()) tier_lk.unlock();
            std::this_thread::sleep_for(std::chrono::microseconds(50));
            continue;
        }
        if (resp.status_code != static_cast<uint32_t>(StatusCode::kOk)) {
            return Status(static_cast<StatusCode>(resp.status_code),
                          "Remote TCP RMA returned error");
        }
        break;
    }

    if (op.op == OpType::kRead && op.length > 0 && op.local_buf != nullptr) {
        if (resp.data.size() < op.length) {
            return Status::TransportError("Short TCP RMA read response");
        }
        std::memcpy(op.local_buf, resp.data.data(), op.length);
    } else if (op.op == OpType::kCas || op.op == OpType::kFaa) {
        if (atomic_old_out != nullptr) {
            *atomic_old_out = resp.atomic_old_value;
        }
        if (op.local_buf != nullptr) {
            std::memcpy(op.local_buf, &resp.atomic_old_value, sizeof(uint64_t));
        }
    }
    return Status::Ok();
}

Status LogicalQueue::Execute(const OpDesc& op,
                             uint64_t* atomic_old_out,
                             TransportTier* executed_tier_out) {
    if (closed_.load()) {
        return Status::NotConnected("LogicalQueue is closed");
    }

    const bool track_log = (op.semantics == OpSemantics::kExactlyOnce) &&
                           (op.op == OpType::kWrite || op.op == OpType::kCas ||
                            op.op == OpType::kFaa);
    uint16_t slot = 0;
    uint16_t ts = 0;
    uint64_t cas_uid = 0;
    if (track_log) {
        if (!outbound_tracker_.Begin(op, &slot, &ts)) {
            return Status::Again("Outbound InflightTracker is full");
        }
        if (op.op == OpType::kCas || op.op == OpType::kFaa) {
            cas_uid = MakeCasUid(node_->node_id(), uid_qslot_, slot, ts);
        }
    }

    const uint64_t again_deadline =
        SteadyUs() +
        static_cast<uint64_t>(std::max<uint32_t>(node_->config_.health.op_timeout_ms, 500u)) *
            3000ull;
    uint32_t again_iters = 0;

    TransportTier cur_tier = TransportTier::kNone;
    PathId cur_path{};
    uint64_t cur_epoch = 0;
    std::shared_ptr<RcRouteInstance> rc_inst;
    TransportPolicy pol = policy_.load(std::memory_order_acquire);
    Status st;
    TransportTier used_tier = TransportTier::kNone;
    uint64_t faa_claimed_base = 0;
    bool faa_has_claimed_base = false;

    while (true) {
        pol = policy_.load(std::memory_order_acquire);
        {
            std::unique_lock<std::mutex> glock(gate_mu_);
            gate_cv_.wait(glock, [this]() { return !switching_; });
            ++inflight_ops_;
            {
                std::lock_guard<std::mutex> rlock(route_mu_);
                cur_tier = (pol == TransportPolicy::kForceTcp) ? TransportTier::kTcp
                                                               : active_tier_.load();
                cur_path = active_path_;
                cur_epoch = path_epoch_.load();
                rc_inst = active_rc_;
            }
        }

        used_tier = cur_tier;
        faa_claimed_base = 0;
        faa_has_claimed_base = false;

        if (pol == TransportPolicy::kForceRdma && cur_tier == TransportTier::kTcp) {
            st = Status::AllPathsFailed("kForceRdma active while queue is on TCP tier");
        } else if (cur_tier == TransportTier::kRdmaRc) {
            st = ExecuteRdmaOnce(rc_inst, op, slot, ts, cas_uid, track_log, atomic_old_out,
                                 &faa_claimed_base, &faa_has_claimed_base);
            if (st.ok()) {
                stat_ops_rdma_rc_.fetch_add(1);
            }
        } else if (cur_tier == TransportTier::kRdmaDc) {
            st = ExecuteDcOnce(cur_path, op, slot, ts, cas_uid, track_log, atomic_old_out,
                               &faa_claimed_base, &faa_has_claimed_base);
            if (st.ok()) {
                stat_ops_rdma_dc_.fetch_add(1);
            }
        } else if (cur_tier == TransportTier::kTcp) {
            const uint32_t imm_tag =
                (track_log && !blind_retransmit_.load()) ? PackImmTag(ts, slot) : 0;
            st = ExecuteTcpRmaOnce(op, imm_tag, atomic_old_out);
            if (st.ok()) {
                stat_ops_tcp_.fetch_add(1);
            }
        } else {
            st = Status::NotConnected("LogicalQueue has no active route");
        }

        {
            std::lock_guard<std::mutex> glock(gate_mu_);
            if (inflight_ops_ > 0) {
                --inflight_ops_;
            }
            if (switching_ && inflight_ops_ == 0) {
                gate_cv_.notify_all();
            }
        }

        if (st.code() == StatusCode::kAgain &&
            (op.op == OpType::kCas || op.op == OpType::kFaa) &&
            SteadyUs() < again_deadline) {
            ++again_iters;
            if (again_iters <= 16) {
                // Short user-space pause for normal ~2-3us RDMA CAS contention (avoids
                // Linux ~55us nanosleep penalty while still releasing `inflight_ops_` above).
                const uint32_t spins =
                    (1u << std::min<uint32_t>(again_iters, 6u)) +
                    static_cast<uint32_t>((queue_id_ * 17u + again_iters * 13u) & 31u);
                for (uint32_t s = 0; s < spins; ++s) {
#if defined(__x86_64__) || defined(_M_X64)
                    __builtin_ia32_pause();
#endif
                }
                if ((again_iters & 3u) == 0u) {
                    std::this_thread::yield();
                }
            } else {
                // Longer sleep when waiting on a crashed peer's failover recovery.
                const uint32_t us = std::min<uint32_t>((again_iters - 16u) * 5u, 50u);
                std::this_thread::sleep_for(std::chrono::microseconds(us));
            }
            continue;
        }
        break;
    }

    if (st.ok()) {
        if (track_log) {
            outbound_tracker_.Complete(slot);
        }
        if (executed_tier_out != nullptr) {
            *executed_tier_out = used_tier;
        }
        return Status::Ok();
    }

    if (st.IsRecoverableTransportError() && pol != TransportPolicy::kForceTcp) {
        Status rec_st =
            RecoverAndReplay(op, slot, ts, cas_uid, track_log, cur_epoch, cur_path, cur_tier, st,
                             atomic_old_out, executed_tier_out, faa_claimed_base,
                             faa_has_claimed_base);
        if (track_log) {
            outbound_tracker_.Complete(slot);
        }
        return rec_st;
    }

    if (track_log) {
        outbound_tracker_.Complete(slot);
    }
    return st;
}

Status LogicalQueue::ReadRemoteCompletionLog(std::vector<CompletionLogSlot>* out_slots) {
    out_slots->assign(kDefaultLogSlots, CompletionLogSlot{});

    TransportTier tier = TransportTier::kNone;
    PathId path{};
    std::shared_ptr<RcRouteInstance> rc_inst;
    uint64_t log_base_addr = 0;
    uint32_t log_rkey = 0;
    {
        std::lock_guard<std::mutex> lock(route_mu_);
        tier = active_tier_.load();
        path = active_path_;
        rc_inst = active_rc_;
        const int16_t rnic = (tier == TransportTier::kRdmaRc && rc_inst)
                                 ? rc_inst->path.remote_nic
                                 : path.remote_nic;
        if (remote_log_addr_ != 0 && rnic >= 0 &&
            static_cast<size_t>(rnic) < remote_log_rkeys_.size()) {
            log_base_addr = remote_log_addr_;
            log_rkey = remote_log_rkeys_[static_cast<size_t>(rnic)];
        }
    }

    const size_t bytes = kDefaultLogSlots * sizeof(CompletionLogSlot);

    // 1) Fast RDMA READ over active RC QP.
    if (tier == TransportTier::kRdmaRc && rc_inst && !rc_inst->fenced.load() &&
        log_base_addr != 0 && log_rkey != 0) {
        const NicId lnic = static_cast<NicId>(rc_inst->path.local_nic);
        if (lnic < bounce_mrs_.size()) {
            std::lock_guard<std::mutex> blk(bounce_mu_);
            ibv_sge sge{reinterpret_cast<uintptr_t>(bounce_buf_), static_cast<uint32_t>(bytes),
                        bounce_mrs_[lnic]->lkey};
            ibv_send_wr wr{};
            wr.wr_id = 9001;
            wr.sg_list = &sge;
            wr.num_sge = 1;
            wr.opcode = IBV_WR_RDMA_READ;
            wr.send_flags = IBV_SEND_SIGNALED;
            wr.wr.rdma.remote_addr = log_base_addr;
            wr.wr.rdma.rkey = log_rkey;

            bool rdma_ok = false;
            {
                std::lock_guard<FastSpinLock> sq_lock(rc_inst->sq_mu);
                ibv_send_wr* bad = nullptr;
                if (!rc_inst->fenced.load() && ibv_post_send(rc_inst->qp, &wr, &bad) == 0) {
                    const uint64_t deadline = SteadyUs() + 2000000ull;
                    RcRouteInstance::MinimalWc wc{};
                    while (SteadyUs() < deadline) {
                        int n = rc_inst->PollSendMinimal(1, &wc);
                        if (n > 0) {
                            rdma_ok = (wc.status == IBV_WC_SUCCESS);
                            break;
                        }
                        if (n < 0) break;
                    }
                }
            }
            if (rdma_ok) {
                std::memcpy(out_slots->data(), bounce_buf_, bytes);
                return Status::Ok();
            }
        }
    }

    // 2) Fast RDMA READ over DCQP Bridge if active on `kRdmaDc`.
    if (tier == TransportTier::kRdmaDc && node_->dc_plugin_ && path.valid() &&
        log_base_addr != 0 && log_rkey != 0) {
        const NicId lnic = static_cast<NicId>(path.local_nic);
        if (lnic < bounce_mrs_.size()) {
            std::lock_guard<std::mutex> blk(bounce_mu_);
            Status dc_st = node_->dc_plugin_->Read(
                peer_->peer_node_id, path, queue_id_, bounce_buf_, bounce_mrs_[lnic]->lkey,
                log_base_addr, log_rkey, static_cast<uint32_t>(bytes),
                node_->config_.health.op_timeout_ms);
            if (dc_st.ok()) {
                std::memcpy(out_slots->data(), bounce_buf_, bytes);
                return Status::Ok();
            }
        }
    }

    // 3) Fallback: read peer's inbound_log over TcpBond!
    if (!node_->config_.enable_tcp_fallback) {
        return Status::AllPathsFailed("Cannot read remote completion log (RDMA down, TCP disabled)");
    }
    TcpRmaWireReq req{};
    req.queue_id = queue_id_;
    req.length = static_cast<uint32_t>(bytes);
    CtrlOpcode resp_op{};
    std::vector<uint8_t> resp_buf;
    Status st = node_->ctrl_mux_->SendRequest(peer_->peer_node_id, CtrlOpcode::kTcpRmaReadLog,
                                              EncodeTcpRmaReq(req), &resp_op, &resp_buf,
                                              node_->config_.health.op_timeout_ms);
    if (!st.ok()) {
        return st;
    }
    TcpRmaWireResp resp{};
    st = DecodeTcpRmaResp(resp_buf.data(), resp_buf.size(), &resp);
    if (!st.ok()) {
        return st;
    }
    if (resp.data.size() >= out_slots->size() * sizeof(CompletionLogSlot)) {
        std::memcpy(out_slots->data(), resp.data.data(),
                    out_slots->size() * sizeof(CompletionLogSlot));
    }
    return Status::Ok();
}

Status LogicalQueue::WriteRemoteCompletionSlot(uint16_t slot, uint16_t ts, uint64_t cas_old_val) {
    TransportTier tier = TransportTier::kNone;
    PathId path{};
    std::shared_ptr<RcRouteInstance> rc_inst;
    uint64_t log_base_addr = 0;
    uint32_t log_rkey = 0;
    {
        std::lock_guard<std::mutex> lock(route_mu_);
        tier = active_tier_.load();
        path = active_path_;
        rc_inst = active_rc_;
        const int16_t rnic = (tier == TransportTier::kRdmaRc && rc_inst)
                                 ? rc_inst->path.remote_nic
                                 : path.remote_nic;
        if (remote_log_addr_ != 0 && rnic >= 0 &&
            static_cast<size_t>(rnic) < remote_log_rkeys_.size()) {
            log_base_addr = remote_log_addr_;
            log_rkey = remote_log_rkeys_[static_cast<size_t>(rnic)];
        }
    }

    if (log_base_addr == 0 || log_rkey == 0) {
        return Status::NotConnected("Remote completion log MR not available");
    }

    const uint64_t slot_addr =
        log_base_addr + static_cast<uint64_t>(slot) * sizeof(CompletionLogSlot);
    const size_t max_payload_bounce = bounce_size_ - kBounceMetaReserve;

    if (tier == TransportTier::kRdmaRc && rc_inst && !rc_inst->fenced.load()) {
        const NicId lnic = static_cast<NicId>(rc_inst->path.local_nic);
        if (lnic < bounce_mrs_.size()) {
            std::lock_guard<std::mutex> blk(bounce_mu_);
            auto* log_staging =
                reinterpret_cast<CompletionLogSlot*>(bounce_buf_ + max_payload_bounce + 64);
            log_staging->time_stamp = ts;
            log_staging->finished = 1;
            log_staging->reserved = 0;
            log_staging->cas_old_value = cas_old_val;

            ibv_sge sge{reinterpret_cast<uintptr_t>(log_staging), sizeof(CompletionLogSlot),
                        bounce_mrs_[lnic]->lkey};
            ibv_send_wr wr{};
            wr.wr_id = 9002;
            wr.sg_list = &sge;
            wr.num_sge = 1;
            wr.opcode = IBV_WR_RDMA_WRITE;
            wr.send_flags = IBV_SEND_SIGNALED | IBV_SEND_INLINE;
            wr.wr.rdma.remote_addr = slot_addr;
            wr.wr.rdma.rkey = log_rkey;

            std::lock_guard<FastSpinLock> sq_lock(rc_inst->sq_mu);
            ibv_send_wr* bad = nullptr;
            if (!rc_inst->fenced.load() && ibv_post_send(rc_inst->qp, &wr, &bad) == 0) {
                const uint64_t deadline =
                    SteadyUs() +
                    static_cast<uint64_t>(node_->config_.health.op_timeout_ms) * 1000ull;
                RcRouteInstance::MinimalWc wc{};
                while (SteadyUs() < deadline) {
                    int n = rc_inst->PollSendMinimal(1, &wc);
                    if (n > 0) {
                        return (wc.status == IBV_WC_SUCCESS)
                                   ? Status::Ok()
                                   : Status::TransportError("RC log slot write WC failed");
                    }
                    if (n < 0) break;
                }
            }
        }
    } else if (tier == TransportTier::kRdmaDc && node_->dc_plugin_ && path.valid()) {
        const NicId lnic = static_cast<NicId>(path.local_nic);
        if (lnic < bounce_mrs_.size()) {
            std::lock_guard<std::mutex> blk(bounce_mu_);
            auto* log_staging =
                reinterpret_cast<CompletionLogSlot*>(bounce_buf_ + max_payload_bounce + 64);
            log_staging->time_stamp = ts;
            log_staging->finished = 1;
            log_staging->reserved = 0;
            log_staging->cas_old_value = cas_old_val;
            return node_->dc_plugin_->Write(peer_->peer_node_id, path, queue_id_, log_staging,
                                            bounce_mrs_[lnic]->lkey, slot_addr, log_rkey,
                                            sizeof(CompletionLogSlot), nullptr, 0, 0, 0,
                                            node_->config_.health.op_timeout_ms);
        }
    }
    return Status::NotConnected("No active RDMA route for WriteRemoteCompletionSlot");
}

Status LogicalQueue::ReadRemoteU64(RegId region_id, uint64_t offset, uint64_t* val_out) {
    OpDesc rd{};
    rd.op = OpType::kRead;
    rd.semantics = OpSemantics::kIdempotent;
    rd.region_id = region_id;
    rd.local_buf = val_out;
    rd.remote_offset = offset;
    rd.length = sizeof(uint64_t);

    TransportTier tier = TransportTier::kNone;
    PathId path{};
    std::shared_ptr<RcRouteInstance> rc_inst;
    {
        std::lock_guard<std::mutex> lock(route_mu_);
        tier = active_tier_.load();
        path = active_path_;
        rc_inst = active_rc_;
    }
    if (tier == TransportTier::kRdmaRc && rc_inst) {
        Status st = ExecuteRdmaOnce(rc_inst, rd, 0, 0, 0, false, nullptr);
        if (st.ok()) return Status::Ok();
    } else if (tier == TransportTier::kRdmaDc && path.valid()) {
        Status st = ExecuteDcOnce(path, rd, 0, 0, 0, false, nullptr);
        if (st.ok()) return Status::Ok();
    }
    return ExecuteTcpRmaOnce(rd, 0, nullptr);
}

Status LogicalQueue::RecoverAndReplay(const OpDesc& failed_op,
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
                                      uint64_t faa_claimed_base,
                                      bool faa_has_claimed_base) {
    std::lock_guard<std::mutex> rec_lock(recovery_mu_);

    // Step 1: If the queue is still on `failed_epoch` (i.e. Fast Path kNicEvent hasn't already
    // switched it), perform Fault Attribution + Bilateral Fencing + Route Switch now!
    if (path_epoch_.load() == failed_epoch) {
        if ((failed_tier == TransportTier::kRdmaRc || failed_tier == TransportTier::kRdmaDc) &&
            failed_path.valid() && peer_->batch_switch_inflight.load() == 0) {
            bool already_tripped = false;
            {
                std::lock_guard<std::mutex> plock(peer_->mu);
                peer_->EnsureMatricesLocked();
                if (static_cast<size_t>(failed_path.local_nic) < peer_->path_health.size() &&
                    static_cast<size_t>(failed_path.remote_nic) <
                        peer_->path_health[failed_path.local_nic].size()) {
                    already_tripped = !peer_->path_health[failed_path.local_nic]
                                           [failed_path.remote_nic]
                                               ->IsHealthy();
                }
            }
            if (!already_tripped) {
                // Silent blackhole slow-path: check local NIC first; if local NIC is UP,
                // trip 2D path_health[i][j] immediately when alternative RDMA NICs exist, or
                // record a soft error on single-NIC topologies so RC/DC rebuilds on `{0,0}` first!
                node_->nic_monitor_->RefreshNow("slow_path_check");
                const auto local_descs = node_->nic_monitor_->SnapshotDescs();
                const bool local_is_up =
                    (static_cast<size_t>(failed_path.local_nic) < local_descs.size() &&
                     local_descs[failed_path.local_nic].state == NicState::kUp);
                if (local_is_up) {
                    std::lock_guard<std::mutex> plock(peer_->mu);
                    peer_->EnsureMatricesLocked();
                    const bool has_alt_rdma_nics =
                        (local_descs.size() > 1 || peer_->remote_nics.size() > 1);
                    if (static_cast<size_t>(failed_path.local_nic) < peer_->path_health.size() &&
                        static_cast<size_t>(failed_path.remote_nic) <
                            peer_->path_health[failed_path.local_nic].size()) {
                        auto& ph = peer_->path_health[failed_path.local_nic][failed_path.remote_nic];
                        if (has_alt_rdma_nics) {
                            ph->TripImmediately();
                        } else {
                            (void)ph->RecordFailure();
                        }
                    }
                }
            }
        }

        const bool need_remote_fence = (failed_tier == TransportTier::kRdmaRc);
        Status sw_st = node_->SwitchSingleQueue(
            shared_from_this(), failed_epoch, "data_path_err:" + err.ToString(),
            need_remote_fence);
        if (!sw_st.ok()) {
            const TransportPolicy cur_pol = policy_.load(std::memory_order_acquire);
            if (!node_->config_.enable_tcp_fallback ||
                cur_pol == TransportPolicy::kForceRdma) {
                return sw_st;
            }
        }
    } else if (failed_tier == TransportTier::kRdmaRc && failed_epoch != 0 && node_ != nullptr &&
               peer_ && !IsRemoteEpochFenced(failed_epoch)) {
        // Ensure responder's old RC QP is fenced even if `OnLocalNicEvent` already bumped
        // `path_epoch_` locally before this worker thread observed its WQE error!
        node_->FenceRemoteQueueEpoch(peer_->peer_node_id, queue_id_, failed_epoch);
    }

    const TransportPolicy pol = policy_.load();
    if (pol == TransportPolicy::kForceRdma && active_tier_.load() == TransportTier::kTcp) {
        return Status::AllPathsFailed("All RDMA paths failed under kForceRdma policy");
    }

    const bool blind_mode = blind_retransmit_.load();

    // Helper: 3-state R-AID Failure-Type-Aware Reconciliation for `kWrite`, `kCas`, and
    // CAS-based `kFaa` (`cas_uid != 0`). Sets `*completed_out = true` if the operation was
    // either finalized from a mid-2-phase `cas_uid` state or skipped as Post-Failure.
    auto reconcile_logged_op = [&](bool* completed_out) -> Status {
        *completed_out = false;
        std::vector<CompletionLogSlot> remote_log;
        Status log_st = ReadRemoteCompletionLog(&remote_log);
        if (!log_st.ok()) {
            return Status::AllPathsFailed("Failed to read peer completion log during recovery: " +
                                          log_st.ToString());
        }

        if ((failed_op.op == OpType::kCas || failed_op.op == OpType::kFaa) && cas_uid != 0) {
            uint64_t observed = 0;
            Status rd_st = ReadRemoteU64(failed_op.region_id, failed_op.remote_offset, &observed);
            if (!rd_st.ok()) {
                return Status::AllPathsFailed("Failed to inspect atomic target during recovery: " +
                                              rd_st.ToString());
            }

            if (observed == cas_uid) {
                // Mid-2-Phase CAS / CAS-FAA: Phase 1 claimed target with `cas_uid` before fault!
                const bool log_already_written =
                    (slot < remote_log.size() && remote_log[slot].finished != 0 &&
                     remote_log[slot].time_stamp == ts);

                uint64_t orig_old = failed_op.compare_val;
                uint64_t desired_val = failed_op.swap_or_add;
                if (failed_op.op == OpType::kFaa) {
                    if (log_already_written) {
                        orig_old = remote_log[slot].cas_old_value;
                    } else if (faa_has_claimed_base) {
                        orig_old = faa_claimed_base;
                    } else {
                        return Status::Internal(
                            "CAS-FAA recovery observed cas_uid without claimed_base");
                    }
                    desired_val = orig_old + failed_op.swap_or_add;
                }

                // Persist completion witness (`cas_old_value = orig_old`) BEFORE Phase 2
                // so a secondary fault during Phase 2 never loses the original old value!
                if (!log_already_written) {
                    (void)WriteRemoteCompletionSlot(slot, ts, orig_old);
                }

                OpDesc p2 = failed_op;
                p2.op = OpType::kCas;
                p2.semantics = OpSemantics::kIdempotent;
                p2.compare_val = cas_uid;
                p2.swap_or_add = desired_val;
                p2.local_buf = nullptr;
                uint64_t dummy_old = 0;

                TransportTier tier = TransportTier::kNone;
                PathId path{};
                std::shared_ptr<RcRouteInstance> rc_inst;
                {
                    std::lock_guard<std::mutex> rlock(route_mu_);
                    tier = active_tier_.load();
                    path = active_path_;
                    rc_inst = active_rc_;
                }

                Status p2_st;
                if (tier == TransportTier::kRdmaRc && rc_inst) {
                    p2_st = ExecuteRdmaOnce(rc_inst, p2, 0, 0, 0, false, &dummy_old);
                } else if (tier == TransportTier::kRdmaDc && path.valid()) {
                    p2_st = ExecuteDcOnce(path, p2, 0, 0, 0, false, &dummy_old);
                } else {
                    p2_st = ExecuteTcpRmaOnce(p2, /*imm_tag=*/0, &dummy_old);
                }
                if (!p2_st.ok() && tier != TransportTier::kTcp &&
                    node_->config_.enable_tcp_fallback && pol != TransportPolicy::kForceRdma) {
                    // `CAS(cas_uid -> desired_val)` is strictly idempotent because `cas_uid` is
                    // unique to `(node_id, queue_id, slot, ts)`.
                    p2_st = ExecuteTcpRmaOnce(p2, /*imm_tag=*/0, &dummy_old);
                    if (p2_st.ok()) {
                        tier = TransportTier::kTcp;
                    }
                }
                if (!p2_st.ok()) {
                    return p2_st;
                }
                if (failed_op.op == OpType::kFaa) {
                    UpdateFaaHint(failed_op.region_id, failed_op.remote_offset, desired_val);
                }
                stat_post_failure_skipped_.fetch_add(1);
                if (tier == TransportTier::kRdmaRc) {
                    stat_ops_rdma_rc_.fetch_add(1);
                } else if (tier == TransportTier::kRdmaDc) {
                    stat_ops_rdma_dc_.fetch_add(1);
                } else {
                    stat_ops_tcp_.fetch_add(1);
                }
                if (atomic_old_out != nullptr) *atomic_old_out = orig_old;
                if (failed_op.local_buf != nullptr) {
                    std::memcpy(failed_op.local_buf, &orig_old, sizeof(uint64_t));
                }
                if (executed_tier_out != nullptr) *executed_tier_out = tier;
                *completed_out = true;
                return Status::Ok();
            }

            if (slot < remote_log.size() && remote_log[slot].finished != 0 &&
                remote_log[slot].time_stamp == ts) {
                // Post-Failure: Both Phase 1 and Phase 2 committed before fault!
                stat_post_failure_skipped_.fetch_add(1);
                const uint64_t saved_old = remote_log[slot].cas_old_value;
                if (failed_op.op == OpType::kFaa) {
                    UpdateFaaHint(failed_op.region_id, failed_op.remote_offset,
                                  saved_old + failed_op.swap_or_add);
                }
                if (atomic_old_out != nullptr) *atomic_old_out = saved_old;
                if (failed_op.local_buf != nullptr) {
                    std::memcpy(failed_op.local_buf, &saved_old, sizeof(uint64_t));
                }
                if (executed_tier_out != nullptr) *executed_tier_out = active_tier_.load();
                *completed_out = true;
                return Status::Ok();
            }

            return Status::Ok();
        }

        InflightRecord rec{};
        rec.active = true;
        rec.slot = slot;
        rec.time_stamp = ts;
        rec.op = failed_op;
        uint64_t saved_old = 0;
        if (InflightTracker::Classify(rec, remote_log.data(), remote_log.size(), &saved_old) ==
            FailureClass::kPostFailure) {
            stat_post_failure_skipped_.fetch_add(1);
            if (failed_op.op == OpType::kCas || failed_op.op == OpType::kFaa) {
                if (atomic_old_out != nullptr) *atomic_old_out = saved_old;
                if (failed_op.local_buf != nullptr) {
                    std::memcpy(failed_op.local_buf, &saved_old, sizeof(uint64_t));
                }
            }
            if (executed_tier_out != nullptr) *executed_tier_out = active_tier_.load();
            *completed_out = true;
            return Status::Ok();
        }
        return Status::Ok();
    };

    // Step 2: R-AID Failure-Type-Aware Exactly-Once Recovery over the new active route!
    if (track_log && !blind_mode) {
        bool already_done = false;
        Status rec_check = reconcile_logged_op(&already_done);
        if (!rec_check.ok()) {
            return rec_check;
        }
        if (already_done) {
            return Status::Ok();
        }
        stat_pre_failure_retransmits_.fetch_add(1);
    } else if (track_log && blind_mode) {
        stat_pre_failure_retransmits_.fetch_add(1);
    }

    // Step 3: Safe Pre-Failure Replay on the new route (with secondary-fault reconciliation)!
    const uint64_t replay_again_deadline =
        SteadyUs() +
        static_cast<uint64_t>(std::max<uint32_t>(node_->config_.health.op_timeout_ms, 500u)) *
            3000ull;

    TransportTier new_tier = TransportTier::kNone;
    PathId new_path{};
    uint64_t new_ep = 0;
    std::shared_ptr<RcRouteInstance> new_rc;
    {
        std::lock_guard<std::mutex> rlock(route_mu_);
        new_tier = active_tier_.load();
        new_path = active_path_;
        new_ep = path_epoch_.load();
        new_rc = active_rc_;
    }

    if (new_tier == TransportTier::kRdmaRc && new_rc) {
        Status rep_st;
        while (true) {
            rep_st = ExecuteRdmaOnce(new_rc, failed_op, slot, ts, cas_uid, track_log,
                                     atomic_old_out, &faa_claimed_base, &faa_has_claimed_base);
            if (rep_st.code() == StatusCode::kAgain && SteadyUs() < replay_again_deadline) {
                std::this_thread::sleep_for(std::chrono::microseconds(15));
                std::lock_guard<std::mutex> rlock(route_mu_);
                new_tier = active_tier_.load();
                new_path = active_path_;
                new_ep = path_epoch_.load();
                new_rc = active_rc_;
                if (new_tier != TransportTier::kRdmaRc || !new_rc) break;
                continue;
            }
            break;
        }
        if (rep_st.ok()) {
            stat_ops_rdma_rc_.fetch_add(1);
            if (executed_tier_out != nullptr) *executed_tier_out = TransportTier::kRdmaRc;
            return Status::Ok();
        }
        if (rep_st.code() != StatusCode::kAgain) {
            // Secondary fault while replaying on `new_rc`: fence & reconcile before falling back!
            (void)node_->SwitchSingleQueue(shared_from_this(), new_ep,
                                           "rc_replay_err:" + rep_st.ToString(),
                                           /*fence_remote_explicitly=*/true);
            if (node_ != nullptr && peer_) {
                node_->FenceRemoteQueueEpoch(peer_->peer_node_id, queue_id_, new_ep);
            }
            if (track_log && !blind_mode) {
                bool done2 = false;
                Status r2 = reconcile_logged_op(&done2);
                if (!r2.ok()) return r2;
                if (done2) return Status::Ok();
            }
        }
    } else if (new_tier == TransportTier::kRdmaDc && new_path.valid()) {
        Status rep_st;
        while (true) {
            rep_st = ExecuteDcOnce(new_path, failed_op, slot, ts, cas_uid, track_log,
                                   atomic_old_out, &faa_claimed_base, &faa_has_claimed_base);
            if (rep_st.code() == StatusCode::kAgain && SteadyUs() < replay_again_deadline) {
                std::this_thread::sleep_for(std::chrono::microseconds(15));
                std::lock_guard<std::mutex> rlock(route_mu_);
                new_tier = active_tier_.load();
                new_path = active_path_;
                if (new_tier != TransportTier::kRdmaDc || !new_path.valid()) break;
                continue;
            }
            break;
        }
        if (rep_st.ok()) {
            stat_ops_rdma_dc_.fetch_add(1);
            if (executed_tier_out != nullptr) *executed_tier_out = TransportTier::kRdmaDc;
            return Status::Ok();
        }
        // Secondary fault while replaying on DCQP: switch and reconcile before replaying!
        Status sw2 = node_->SwitchSingleQueue(shared_from_this(), path_epoch_.load(),
                                              "dc_replay_err:" + rep_st.ToString(),
                                              /*fence_remote_explicitly=*/false);
        if (track_log && !blind_mode) {
            bool done2 = false;
            Status r2 = reconcile_logged_op(&done2);
            if (!r2.ok()) return r2;
            if (done2) return Status::Ok();
        }
        if (sw2.ok() && active_tier_.load() == TransportTier::kRdmaDc) {
            PathId p2 = CurrentPath();
            Status rep2;
            while (true) {
                rep2 = ExecuteDcOnce(p2, failed_op, slot, ts, cas_uid, track_log, atomic_old_out,
                                     &faa_claimed_base, &faa_has_claimed_base);
                if (rep2.code() == StatusCode::kAgain && SteadyUs() < replay_again_deadline) {
                    std::this_thread::sleep_for(std::chrono::microseconds(15));
                    p2 = CurrentPath();
                    if (active_tier_.load() != TransportTier::kRdmaDc || !p2.valid()) break;
                    continue;
                }
                break;
            }
            if (rep2.ok()) {
                stat_ops_rdma_dc_.fetch_add(1);
                if (executed_tier_out != nullptr) *executed_tier_out = TransportTier::kRdmaDc;
                return Status::Ok();
            }
            if (track_log && !blind_mode) {
                bool done3 = false;
                Status r3 = reconcile_logged_op(&done3);
                if (!r3.ok()) return r3;
                if (done3) return Status::Ok();
            }
        }
    }

    if (node_->config_.enable_tcp_fallback && pol != TransportPolicy::kForceRdma) {
        const uint32_t imm_tag = (track_log && !blind_mode) ? PackImmTag(ts, slot) : 0;
        Status tcp_st = ExecuteTcpRmaOnce(failed_op, imm_tag, atomic_old_out);
        if (tcp_st.ok()) {
            stat_ops_tcp_.fetch_add(1);
            if (executed_tier_out != nullptr) *executed_tier_out = TransportTier::kTcp;
        }
        return tcp_st;
    }

    return Status::AllPathsFailed("Replay failed across all available RDMA/TCP paths");
}

// ==================== Async Doorbell Chain Engine ====================

LogicalQueue::AsyncChainState* LogicalQueue::EnsureAsyncChainState() {
    if (!chain_state_) {
        std::lock_guard<std::mutex> lock(route_mu_);
        if (!chain_state_) {
            auto st = std::make_unique<AsyncChainState>();
            st->small_bufs = std::make_unique<uint8_t[]>(
                AsyncChainState::kSlotCap * AsyncChainState::kSmallPayloadCap);
            st->inline_bufs = std::make_unique<uint8_t[]>(
                AsyncChainState::kSlotCap * AsyncChainState::kInlinePayloadCap);
            st->witness_aux =
                std::make_unique<AsyncChainState::WitnessWrAux[]>(AsyncChainState::kSlotCap);
            for (size_t i = 0; i < AsyncChainState::kSlotCap; ++i) {
                st->slots[i].small_ptr =
                    &st->small_bufs[i * AsyncChainState::kSmallPayloadCap];
                st->slots[i].inline_ptr =
                    &st->inline_bufs[i * AsyncChainState::kInlinePayloadCap];
                auto& waux = st->witness_aux[i];
                waux.log_slot = {0, 1, 0, 0};
                waux.log_sge.addr = reinterpret_cast<uintptr_t>(&waux.log_slot);
                waux.log_sge.length = sizeof(CompletionLogSlot);
                waux.log_sge.lkey = 0;
                waux.log_wr.sg_list = &waux.log_sge;
                waux.log_wr.num_sge = 1;
                waux.log_wr.opcode = IBV_WR_RDMA_WRITE;
                waux.log_wr.send_flags = IBV_SEND_INLINE;
                st->slots[i].witness_ptr = &waux;
            }
            st->last_failover_count = stat_failovers_.load(std::memory_order_relaxed);
            chain_state_ = std::move(st);
        }
    }
    return chain_state_.get();
}

bool LogicalQueue::ResolveLocalLkeyFast(AsyncChainState* st,
                                        const void* buf,
                                        size_t len,
                                        NicId nic_id,
                                        uint32_t* lkey_out) {
    if (buf == nullptr) {
        return false;
    }
    const auto p = reinterpret_cast<uintptr_t>(buf);
    if (st->has_local_cache && p >= st->local_base && (p - st->local_base) <= st->local_size &&
        len <= st->local_size - (p - st->local_base) && nic_id < st->local_lkeys.size()) {
        *lkey_out = st->local_lkeys[nic_id];
        return true;
    }
    Node::LocalMrRecord rec{};
    if (!node_->LookupLocalMrRecord(buf, len, &rec) || nic_id >= rec.lkeys.size()) {
        return false;
    }
    st->local_base = reinterpret_cast<uintptr_t>(rec.addr);
    st->local_size = rec.size;
    st->local_lkeys = rec.lkeys;
    st->has_local_cache = true;
    *lkey_out = st->local_lkeys[nic_id];
    return true;
}

bool LogicalQueue::ResolveRemoteAddrFast(AsyncChainState* st,
                                         uintptr_t remote_addr,
                                         size_t len,
                                         NicId remote_nic,
                                         RegId* reg_out,
                                         uint64_t* off_out,
                                         uint32_t* rkey_out) {
    if (st->has_remote_cache && remote_addr >= st->remote_base &&
        (remote_addr - st->remote_base) <= st->remote_size &&
        len <= st->remote_size - (remote_addr - st->remote_base) &&
        remote_nic < st->remote_rkeys.size()) {
        *reg_out = st->remote_reg_id;
        *off_out = static_cast<uint64_t>(remote_addr - st->remote_base);
        if (rkey_out != nullptr) {
            *rkey_out = st->remote_rkeys[remote_nic];
        }
        return true;
    }

    std::lock_guard<std::mutex> lock(peer_->mu);
    for (const auto& kv : peer_->remote_mrs) {
        const MrDesc& mr = kv.second;
        if (remote_addr >= mr.addr && (remote_addr - mr.addr) <= mr.size &&
            len <= mr.size - (remote_addr - mr.addr)) {
            st->remote_reg_id = mr.region_id;
            st->remote_base = mr.addr;
            st->remote_size = mr.size;
            st->remote_rkeys = mr.rkeys;
            st->has_remote_cache = true;
            *reg_out = mr.region_id;
            *off_out = static_cast<uint64_t>(remote_addr - mr.addr);
            if (rkey_out != nullptr) {
                if (remote_nic >= mr.rkeys.size()) {
                    return false;
                }
                *rkey_out = mr.rkeys[remote_nic];
            }
            return true;
        }
    }
    return false;
}

Status LogicalQueue::ExecuteAsyncSlotOnCurrentRoute(const void* slot_ptr) {
    const auto& ws = *static_cast<const AsyncChainState::WrSlot*>(slot_ptr);
    OpDesc op{};
    op.region_id = ws.region_id;
    op.remote_offset = ws.remote_offset;
    op.length = ws.length;
    op.semantics = OpSemantics::kExactlyOnce;

    uint64_t atomic_old = 0;
    if (ws.orig_opcode == IBV_WR_RDMA_READ) {
        op.op = OpType::kRead;
        op.local_buf = ws.local_addr;
    } else if (ws.orig_opcode == IBV_WR_RDMA_WRITE ||
               ws.orig_opcode == IBV_WR_RDMA_WRITE_WITH_IMM) {
        op.op = OpType::kWrite;
        op.local_buf = const_cast<void*>(ws.SavedWritePayload());
    } else if (ws.orig_opcode == IBV_WR_ATOMIC_CMP_AND_SWP) {
        op.op = OpType::kCas;
        op.local_buf = ws.local_addr;
        op.compare_val = ws.compare_val;
        op.swap_or_add = ws.swap_val;
        if (RequiresTwoPhaseCas(cas_fast_path_.load(std::memory_order_acquire),
                                ws.compare_val, ws.swap_val)) {
            uint64_t old_val = 0;
            Status est = Execute(op, &old_val, nullptr);
            return est;
        }
    } else if (ws.orig_opcode == IBV_WR_ATOMIC_FETCH_AND_ADD) {
        op.op = OpType::kFaa;
        op.local_buf = ws.local_addr;
        op.swap_or_add = ws.compare_val;
        if (chain_faa_mode_.load(std::memory_order_acquire) == FaaMode::kCasExactlyOnce ||
            CasFaaForced() || SlowTwoPhaseCasForced()) {
            op.semantics = OpSemantics::kExactlyOnce;
            uint64_t old_val = 0;
            return Execute(op, &old_val, nullptr);
        }
        op.semantics = OpSemantics::kIdempotent;
    } else {
        return Status::NotSupported("Unsupported opcode in ExecuteAsyncSlotOnCurrentRoute");
    }

    const bool track_log = (op.op == OpType::kWrite);
    for (int attempt = 0; attempt < 3; ++attempt) {
        const TransportPolicy pol = policy_.load(std::memory_order_acquire);
        TransportTier tier = TransportTier::kNone;
        PathId path{};
        std::shared_ptr<RcRouteInstance> rc;
        uint64_t ep = 0;
        {
            std::lock_guard<std::mutex> rlk(route_mu_);
            tier = (pol == TransportPolicy::kForceTcp) ? TransportTier::kTcp : active_tier_.load();
            path = active_path_;
            rc = active_rc_;
            ep = path_epoch_.load();
        }

        Status st = Status::NotConnected("No active transport route");
        if (tier == TransportTier::kRdmaRc && rc) {
            st = ExecuteRdmaOnce(rc, op, ws.slot, ws.ts, /*cas_uid=*/0, track_log, &atomic_old);
            if (st.ok()) {
                stat_ops_rdma_rc_.fetch_add(1, std::memory_order_relaxed);
                return Status::Ok();
            }
        } else if (tier == TransportTier::kRdmaDc && path.valid()) {
            st = ExecuteDcOnce(path, op, ws.slot, ws.ts, /*cas_uid=*/0, track_log, &atomic_old);
            if (st.ok()) {
                stat_ops_rdma_dc_.fetch_add(1, std::memory_order_relaxed);
                return Status::Ok();
            }
        } else if (node_->config_.enable_tcp_fallback && pol != TransportPolicy::kForceRdma) {
            const uint32_t imm_tag = track_log ? PackImmTag(ws.ts, ws.slot) : 0;
            st = ExecuteTcpRmaOnce(op, imm_tag, &atomic_old);
            if (st.ok()) {
                stat_ops_tcp_.fetch_add(1, std::memory_order_relaxed);
                return Status::Ok();
            }
        }

        (void)node_->SwitchSingleQueue(shared_from_this(), ep,
                                       "async_slot_exec_err:" + st.ToString(),
                                       /*fence_remote_explicitly=*/(tier == TransportTier::kRdmaRc));
    }

    if (node_->config_.enable_tcp_fallback &&
        policy_.load(std::memory_order_acquire) != TransportPolicy::kForceRdma) {
        const uint32_t imm_tag = track_log ? PackImmTag(ws.ts, ws.slot) : 0;
        Status tst = ExecuteTcpRmaOnce(op, imm_tag, &atomic_old);
        if (tst.ok()) {
            stat_ops_tcp_.fetch_add(1, std::memory_order_relaxed);
            return Status::Ok();
        }
    }
    return Status::AllPathsFailed("ExecuteAsyncSlotOnCurrentRoute exhausted all surviving paths");
}

Status LogicalQueue::RecoverAsyncChainsLocked(AsyncChainState* st,
                                              uint64_t failed_epoch,
                                              const std::string& reason) {
    std::lock_guard<std::mutex> rec_lk(recovery_mu_);

    PathId failed_path{};
    if (st->posted_rc) {
        failed_path = st->posted_rc->path;
    } else {
        std::lock_guard<std::mutex> rlk(route_mu_);
        failed_path = active_path_;
    }

    // 1. Drain any remaining IBV_WC_SUCCESS completions sitting in `st->posted_rc->scq` BEFORE
    //    releasing `posted_rc` so completed doorbells are never replayed or double-counted!
    int n_drained = 0;
    if (st->posted_rc) {
        auto old_rc = std::move(st->posted_rc);
        if (st->holding_sq_inflight) {
            old_rc->sq_inflight.fetch_sub(1, std::memory_order_seq_cst);
            st->holding_sq_inflight = false;
        }
        old_rc->EnsureHwFenced();
        if (old_rc->scq != nullptr) {
            std::lock_guard<FastSpinLock> sq_lk(old_rc->sq_mu);
            RcRouteInstance::MinimalWc drain_wcs[32];
            while (true) {
                const int n = old_rc->PollSendMinimal(32, drain_wcs);
                if (n <= 0) {
                    break;
                }
                for (int i = 0; i < n; ++i) {
                    if (drain_wcs[i].status == IBV_WC_SUCCESS) {
                        const uint64_t cseq = drain_wcs[i].wr_id;
                        const auto& sp = st->spans[cseq & (AsyncChainState::kSpanCap - 1)];
                        const bool was_pending = (sp.span_seq == cseq && !sp.completed);
                        st->MarkSpanCompleted(cseq, /*queue_for_user=*/true);
                        if (was_pending) {
                            ++n_drained;
                        }
                    }
                }
            }
        }
        if (node_ != nullptr) {
            node_->RetireRcRouteAsync(std::move(old_rc));
        }
    }
    st->rc_inflight_spans = 0;
    st->rc_inflight_wrs = 0;
    st->posted_rc_rtr_verified = false;

    // 2. Ensure this queue has switched off `failed_epoch` onto a surviving route!
    if (failed_epoch != 0 && path_epoch_.load(std::memory_order_acquire) <= failed_epoch) {
        if (failed_path.valid() && peer_ &&
            peer_->batch_switch_inflight.load(std::memory_order_acquire) == 0) {
            bool already_tripped = false;
            {
                std::lock_guard<std::mutex> plk(peer_->mu);
                peer_->EnsureMatricesLocked();
                if (static_cast<size_t>(failed_path.local_nic) < peer_->path_health.size() &&
                    static_cast<size_t>(failed_path.remote_nic) <
                        peer_->path_health[failed_path.local_nic].size()) {
                    already_tripped = !peer_->path_health[failed_path.local_nic]
                                           [failed_path.remote_nic]
                                               ->IsHealthy();
                }
            }
            if (!already_tripped && node_->nic_monitor_) {
                node_->nic_monitor_->RefreshNow("async_chain_recovery");
                const auto local_descs = node_->nic_monitor_->SnapshotDescs();
                const bool local_is_up =
                    (static_cast<size_t>(failed_path.local_nic) < local_descs.size() &&
                     local_descs[failed_path.local_nic].state == NicState::kUp);
                if (local_is_up) {
                    std::lock_guard<std::mutex> plk(peer_->mu);
                    peer_->EnsureMatricesLocked();
                    // Only immediately trip 2D path_health on an initial RC QP error when at least
                    // one alternative RDMA path exists; on single-NIC topologies where the NIC is
                    // physically UP, allow DcBridge / RC rebuild on `{0,0}` first!
                    const bool has_alt_rdma_nics =
                        (local_descs.size() > 1 || peer_->remote_nics.size() > 1);
                    if (has_alt_rdma_nics &&
                        static_cast<size_t>(failed_path.local_nic) < peer_->path_health.size() &&
                        static_cast<size_t>(failed_path.remote_nic) <
                            peer_->path_health[failed_path.local_nic].size()) {
                        peer_->path_health[failed_path.local_nic][failed_path.remote_nic]
                            ->TripImmediately();
                    }
                }
            }
        }
        Status sw = node_->SwitchSingleQueue(shared_from_this(), failed_epoch, reason,
                                             /*fence_remote_explicitly=*/false);
        if (!sw.ok() && !node_->config_.enable_tcp_fallback) {
            if (recovery_telemetry_.load(std::memory_order_relaxed)) {
                std::printf(
                    "RECOVERY_STAT mode=%s correct=0 incorrect=0 reads=0 drained=%d wall_ns=%lu "
                    "fail=1\n",
                    blind_retransmit_.load() ? "FULL" : "SELECTIVE", n_drained,
                    static_cast<unsigned long>(RealtimeWallNs()));
                std::fflush(stdout);
            }
            return sw;
        }
    }

    const uint64_t cur_failovers = stat_failovers_.load(std::memory_order_acquire);
    const bool blind_mode = blind_retransmit_.load(std::memory_order_relaxed);

    if (st->head_seq >= st->tail_seq) {
        if (recovery_telemetry_.load(std::memory_order_relaxed) &&
            (n_drained > 0 || cur_failovers > st->last_failover_count)) {
            st->last_failover_count = std::max(st->last_failover_count + 1, cur_failovers);
            std::printf(
                "RECOVERY_STAT mode=%s correct=%d incorrect=0 reads=0 drained=%d wall_ns=%lu "
                "fail=0\n",
                blind_mode ? "FULL" : "SELECTIVE", n_drained, n_drained,
                static_cast<unsigned long>(RealtimeWallNs()));
            std::fflush(stdout);
        }
        return Status::Ok();
    }

    // Enforce Fence-and-Drain-Before-Replay on the responder BEFORE inspecting `inbound_log_`
    // or replaying any uncertain WR, even when `OnLocalNicEvent` already bridged `path_epoch_`
    // to `kRdmaDc` locally!
    if (failed_epoch != 0 && node_ != nullptr && peer_ && !IsRemoteEpochFenced(failed_epoch)) {
        node_->FenceRemoteQueueEpoch(peer_->peer_node_id, queue_id_, failed_epoch);
    }

    // 3. Fetch remote inbound completion log (stabilizing briefly if any WRITEs are in flight so
    //    responder ImmCqWorker finishes draining pre-fault WRITE_WITH_IMM CQEs).
    bool has_uncompleted_writes = false;
    for (uint64_t s = st->head_seq; s < st->tail_seq; ++s) {
        const auto& ws = st->slots[s & (AsyncChainState::kSlotCap - 1)];
        if (ws.seq == s && ws.active &&
            (ws.orig_opcode == IBV_WR_RDMA_WRITE ||
             ws.orig_opcode == IBV_WR_RDMA_WRITE_WITH_IMM)) {
            has_uncompleted_writes = true;
            break;
        }
    }

    std::vector<CompletionLogSlot> remote_log;
    if (has_uncompleted_writes && (!blind_mode || recovery_telemetry_.load(std::memory_order_relaxed))) {
        Status log_st = ReadRemoteCompletionLog(&remote_log);
        if (!log_st.ok()) {
            if (recovery_telemetry_.load(std::memory_order_relaxed)) {
                std::printf(
                    "RECOVERY_STAT mode=%s correct=0 incorrect=0 reads=0 drained=%d wall_ns=%lu "
                    "fail=1\n",
                    blind_mode ? "FULL" : "SELECTIVE", n_drained,
                    static_cast<unsigned long>(RealtimeWallNs()));
                std::fflush(stdout);
            }
            return log_st;
        }
    }

    // 4. Selectively classify and replay every uncompleted slot in program order!
    int n_correct = n_drained;
    int n_incorrect = 0;
    int n_reads = 0;
    Status final_st = Status::Ok();

    for (uint64_t s = st->head_seq; s < st->tail_seq; ++s) {
        auto& ws = st->slots[s & (AsyncChainState::kSlotCap - 1)];
        if (ws.seq != s || !ws.active) {
            continue;
        }

        if (ws.orig_opcode == IBV_WR_RDMA_READ) {
            ++n_reads;
            Status rst = ExecuteAsyncSlotOnCurrentRoute(&ws);
            if (!rst.ok()) {
                final_st = rst;
                break;
            }
            ++n_correct;
        } else if (ws.orig_opcode == IBV_WR_RDMA_WRITE ||
                   ws.orig_opcode == IBV_WR_RDMA_WRITE_WITH_IMM) {
            const bool logged = (ws.slot < remote_log.size() &&
                                 remote_log[ws.slot].finished != 0 &&
                                 remote_log[ws.slot].time_stamp == ws.ts);
            if (logged && !blind_mode) {
                stat_post_failure_skipped_.fetch_add(1, std::memory_order_relaxed);
                ++n_correct;
            } else {
                if (logged && blind_mode) {
                    ++n_incorrect;
                } else {
                    ++n_correct;
                }
                stat_pre_failure_retransmits_.fetch_add(1, std::memory_order_relaxed);
                Status wst = ExecuteAsyncSlotOnCurrentRoute(&ws);
                if (!wst.ok()) {
                    final_st = wst;
                    break;
                }
            }
        } else if (ws.orig_opcode == IBV_WR_ATOMIC_FETCH_AND_ADD) {
            // Raw hardware FETCH_AND_ADD WRs in `FaaMode::kBlindRetransmit` replay blindly
            // (`FaaMode::kCasExactlyOnce` executes synchronously via `sync_prefix_len` ->
            // 2-phase UID-CAS `Execute` and never enters `st->slots` uncompleted).
            stat_pre_failure_retransmits_.fetch_add(1, std::memory_order_relaxed);
            Status fst = ExecuteAsyncSlotOnCurrentRoute(&ws);
            if (!fst.ok()) {
                final_st = fst;
                break;
            }
            ++n_correct;
        } else if (ws.orig_opcode == IBV_WR_ATOMIC_CMP_AND_SWP) {
            uint64_t observed = 0;
            Status obs_st = ReadRemoteU64(ws.region_id, ws.remote_offset, &observed);
            if (!obs_st.ok()) {
                final_st = obs_st;
                break;
            }
            const bool already_applied =
                (ws.swap_val != ws.compare_val && observed == ws.swap_val);

            if (blind_mode) {
                stat_pre_failure_retransmits_.fetch_add(1, std::memory_order_relaxed);
                Status cst = ExecuteAsyncSlotOnCurrentRoute(&ws);
                if (!cst.ok()) {
                    final_st = cst;
                    break;
                }
                if (already_applied) {
                    ++n_incorrect;
                } else {
                    ++n_correct;
                }
            } else if (already_applied) {
                stat_post_failure_skipped_.fetch_add(1, std::memory_order_relaxed);
                if (ws.local_addr != nullptr) {
                    const uint64_t exp = ws.compare_val;
                    std::memcpy(ws.local_addr, &exp, sizeof(uint64_t));
                }
                ++n_correct;
            } else if (observed == ws.compare_val) {
                stat_pre_failure_retransmits_.fetch_add(1, std::memory_order_relaxed);
                Status cst = ExecuteAsyncSlotOnCurrentRoute(&ws);
                if (!cst.ok()) {
                    final_st = cst;
                    break;
                }
                ++n_correct;
            } else {
                // Lock / word currently held by another concurrent worker: report observed!
                stat_post_failure_skipped_.fetch_add(1, std::memory_order_relaxed);
                if (ws.local_addr != nullptr) {
                    std::memcpy(ws.local_addr, &observed, sizeof(uint64_t));
                }
                ++n_correct;
            }
        }

        ws.active = false;
    }

    if (!final_st.ok()) {
        if (recovery_telemetry_.load(std::memory_order_relaxed)) {
            std::printf(
                "RECOVERY_STAT mode=%s correct=0 incorrect=0 reads=%d drained=%d wall_ns=%lu "
                "fail=1\n",
                blind_mode ? "FULL" : "SELECTIVE", n_reads, n_drained,
                static_cast<unsigned long>(RealtimeWallNs()));
            std::fflush(stdout);
        }
        return final_st;
    }

    // 5. Synthesize exactly ONE completion per uncompleted signaled doorbell span!
    for (uint64_t sp_id = st->head_span; sp_id < st->next_span; ++sp_id) {
        auto& sp = st->spans[sp_id & (AsyncChainState::kSpanCap - 1)];
        if (sp.span_seq == sp_id && !sp.completed) {
            sp.completed = true;
            if (sp.deliver_to_user) {
                st->PushReady(sp.user_wr_id);
            }
        }
    }
    st->head_seq = st->tail_seq;
    st->head_span = st->next_span;

    if (recovery_telemetry_.load(std::memory_order_relaxed)) {
        st->last_failover_count =
            std::max(st->last_failover_count + 1, stat_failovers_.load(std::memory_order_acquire));
        std::printf(
            "RECOVERY_STAT mode=%s correct=%d incorrect=%d reads=%d drained=%d wall_ns=%lu "
            "fail=0\n",
            blind_mode ? "FULL" : "SELECTIVE", n_correct, n_incorrect, n_reads, n_drained,
            static_cast<unsigned long>(RealtimeWallNs()));
        std::fflush(stdout);
    }
    return Status::Ok();
}

Status LogicalQueue::PostSendChain(ibv_send_wr* wr_chain,
                                   ibv_send_wr** bad_wr_out,
                                   int64_t tail_wr_id_override) {
    if (wr_chain == nullptr) {
        return Status::InvalidArgument("PostSendChain requires non-null wr_chain");
    }
    if (closed_.load(std::memory_order_acquire)) {
        return Status::NotConnected("LogicalQueue is closed");
    }

    AsyncChainState* st = EnsureAsyncChainState();
    std::lock_guard<FastSpinLock> clk(st->mu);

    // Count chain depth first; detect any 2-phase CAS (`RAID_SLOW_PATH=1` or non-unique `cmp == swap`),
    // CAS-based Exactly-Once FAA (`chain_faa_mode_ == kCasExactlyOnce`), or cross-tier atomic
    // serialization (`peer_->tcp_mode_active`).
    const bool tcp_atomic_guard =
        peer_ && (peer_->tcp_mode_active.load(std::memory_order_acquire) ||
                  peer_->multi_remote_hca_active.load(std::memory_order_acquire));
    const bool force_cas_faa =
        (chain_faa_mode_.load(std::memory_order_acquire) == FaaMode::kCasExactlyOnce) ||
        CasFaaForced() || SlowTwoPhaseCasForced();
    const bool cas_fast_enabled = cas_fast_path_.load(std::memory_order_acquire);
    size_t chain_len = 0;
    size_t sync_prefix_len = 0;
    for (ibv_send_wr* p = wr_chain; p != nullptr; p = p->next) {
        if (p->num_sge < 1 || p->sg_list == nullptr) {
            if (bad_wr_out != nullptr) *bad_wr_out = p;
            return Status::InvalidArgument("PostSendChain requires num_sge >= 1");
        }
        ++chain_len;
        if (p->opcode == IBV_WR_ATOMIC_CMP_AND_SWP &&
            (RequiresTwoPhaseCas(cas_fast_enabled, p->wr.atomic.compare_add, p->wr.atomic.swap) ||
             tcp_atomic_guard)) {
            sync_prefix_len = chain_len;
        } else if (p->opcode == IBV_WR_ATOMIC_FETCH_AND_ADD &&
                   (force_cas_faa || tcp_atomic_guard)) {
            sync_prefix_len = chain_len;
        }
        if (chain_len > 128) {
            if (bad_wr_out != nullptr) *bad_wr_out = p;
            return Status::InvalidArgument("PostSendChain exceeds max doorbell length (128)");
        }
    }
    const bool force_sync_chain = (sync_prefix_len > 0);

    // 1. Check if a prior posted RC route was fenced (failover) or retired (rebalance), or if we
    //    need to harvest completed CQEs to free ring / SQ space!
    if (st->posted_rc) {
        if (st->posted_rc->fenced.load(std::memory_order_acquire)) {
            Status rst = RecoverAsyncChainsLocked(st, st->posted_epoch, "pre_post_rc_fenced");
            if (!rst.ok()) {
                if (bad_wr_out != nullptr) *bad_wr_out = wr_chain;
                return rst;
            }
        } else {
            const uint64_t cur_ep = path_epoch_.load(std::memory_order_acquire);
            const bool route_changed = (cur_ep != st->posted_epoch);
            const bool need_space =
                force_sync_chain ||
                (st->tail_seq - st->head_seq + chain_len > AsyncChainState::kSlotCap - 8) ||
                (st->next_span - st->head_span >= AsyncChainState::kSpanCap - 8) ||
                (st->rc_inflight_spans >= 128) ||
                (st->rc_inflight_wrs + chain_len * 2 >= 256);

            if (route_changed || need_space) {
                const uint64_t wait_deadline = SteadyUs() +
                                               static_cast<uint64_t>(node_->config_.health.op_timeout_ms) * 1000ull;
                bool faulted = false;
                while (((route_changed || force_sync_chain) && st->rc_inflight_spans > 0) ||
                       (!route_changed && !force_sync_chain &&
                        ((st->tail_seq - st->head_seq + chain_len > AsyncChainState::kSlotCap - 8) ||
                         (st->next_span - st->head_span >= AsyncChainState::kSpanCap - 8) ||
                         (st->rc_inflight_spans >= 128) ||
                         (st->rc_inflight_wrs + chain_len * 2 >= 256)))) {
                    if (st->posted_rc->fenced.load(std::memory_order_acquire) ||
                        SteadyUs() >= wait_deadline) {
                        faulted = true;
                        break;
                    }
                    RcRouteInstance::MinimalWc wcs[16];
                    int n = 0;
                    {
                        std::lock_guard<FastSpinLock> sq_lk(st->posted_rc->sq_mu);
                        n = st->posted_rc->PollSendMinimal(16, wcs);
                    }
                    if (n < 0) {
                        faulted = true;
                        break;
                    }
                    for (int i = 0; i < n; ++i) {
                        if (wcs[i].status != IBV_WC_SUCCESS) {
                            faulted = true;
                            break;
                        }
                        st->MarkSpanCompleted(wcs[i].wr_id, /*queue_for_user=*/true);
                    }
                    if (faulted) {
                        break;
                    }
                }

                if (faulted) {
                    Status rst = RecoverAsyncChainsLocked(st, st->posted_epoch,
                                                          "pre_post_drain_fault");
                    if (!rst.ok()) {
                        if (bad_wr_out != nullptr) *bad_wr_out = wr_chain;
                        return rst;
                    }
                } else if (route_changed && st->rc_inflight_spans == 0 && st->posted_rc) {
                    if (st->holding_sq_inflight) {
                        st->posted_rc->sq_inflight.fetch_sub(1, std::memory_order_seq_cst);
                        st->holding_sq_inflight = false;
                    }
                    node_->RetireRcRouteAsync(std::move(st->posted_rc));
                    st->posted_rc_rtr_verified = false;
                }
            }
        }
    }

    // 2. Snapshot current active route (lock-free fast reuse when `st->posted_rc` is unchanged!).
    const TransportPolicy pol = policy_.load(std::memory_order_acquire);
    TransportTier tier = TransportTier::kNone;
    PathId path{};
    RcRouteInstance* rc = nullptr;
    std::shared_ptr<RcRouteInstance> rc_hold;
    uint64_t ep = path_epoch_.load(std::memory_order_acquire);
    bool rc_un_fenced = false;

    if (pol != TransportPolicy::kForceTcp && st->posted_rc &&
        ep == st->posted_epoch &&
        active_tier_.load(std::memory_order_acquire) == TransportTier::kRdmaRc &&
        !st->posted_rc->fenced.load(std::memory_order_acquire)) {
        tier = TransportTier::kRdmaRc;
        path = st->posted_rc->path;
        rc = st->posted_rc.get();
        rc_un_fenced = true;
    } else {
        std::lock_guard<std::mutex> rlk(route_mu_);
        tier = (pol == TransportPolicy::kForceTcp) ? TransportTier::kTcp : active_tier_.load();
        path = active_path_;
        rc_hold = active_rc_;
        rc = rc_hold.get();
        ep = path_epoch_.load(std::memory_order_relaxed);
        rc_un_fenced = (rc != nullptr && !rc->fenced.load(std::memory_order_acquire));
    }

    // Emit RECOVERY_STAT once if a bilateral failover happened while this queue happened to be idle!
    if (recovery_telemetry_.load(std::memory_order_relaxed)) {
        const uint64_t cur_failovers = stat_failovers_.load(std::memory_order_acquire);
        if (cur_failovers > st->last_failover_count) {
            st->last_failover_count = cur_failovers;
            std::printf(
                "RECOVERY_STAT mode=%s correct=0 incorrect=0 reads=0 drained=0 wall_ns=%lu fail=0\n",
                blind_retransmit_.load() ? "FULL" : "SELECTIVE",
                static_cast<unsigned long>(RealtimeWallNs()));
            std::fflush(stdout);
        }
    }

    // 2.5. If the chain begins with 1+ two-phase CAS WRs followed by pure fast-path WRs
    //      (e.g. transaction pattern: 2-phase CAS + batched READs), execute the prefix up to the
    //      last 2-phase CAS synchronously in program order, then hand any remaining tail straight
    //      to Step 3's hardware-chained `RDMA_RC` doorbell!
    if (sync_prefix_len > 0 && sync_prefix_len < chain_len) {
        for (size_t k = 0; k < sync_prefix_len && wr_chain != nullptr; ++k) {
            ibv_send_wr* p = wr_chain;
            AsyncChainState::WrSlot tmp{};
            const uint64_t dummy_seq = st->tail_seq++;
            tmp.seq = dummy_seq;
            tmp.slot = static_cast<uint16_t>(dummy_seq & (AsyncChainState::kSlotCap - 1));
            tmp.ts = static_cast<uint16_t>(((dummy_seq >> 10) % 0x3FFFu) + 1u);
            tmp.orig_opcode = p->opcode;
            tmp.local_addr = reinterpret_cast<void*>(p->sg_list[0].addr);
            tmp.length = p->sg_list[0].length;
            tmp.orig_flags = p->send_flags;
            tmp.compare_val = p->wr.atomic.compare_add;
            tmp.swap_val = p->wr.atomic.swap;
            st->head_seq = st->tail_seq;

            const bool is_atomic = (p->opcode == IBV_WR_ATOMIC_CMP_AND_SWP ||
                                    p->opcode == IBV_WR_ATOMIC_FETCH_AND_ADD);
            const uintptr_t raw_raddr = is_atomic
                                            ? static_cast<uintptr_t>(p->wr.atomic.remote_addr)
                                            : static_cast<uintptr_t>(p->wr.rdma.remote_addr);
            if (!ResolveRemoteAddrFast(st, raw_raddr, tmp.length, /*remote_nic=*/0, &tmp.region_id,
                                       &tmp.remote_offset, nullptr) &&
                !node_->ResolveRemoteAddress(peer_->peer_node_id, raw_raddr, tmp.length,
                                             &tmp.region_id, &tmp.remote_offset)) {
                if (bad_wr_out != nullptr) *bad_wr_out = p;
                return Status::OutOfBounds("PostSendChain sync prefix: invalid remote address");
            }
            Status est = ExecuteAsyncSlotOnCurrentRoute(&tmp);
            if (!est.ok()) {
                if (bad_wr_out != nullptr) *bad_wr_out = p;
                return est;
            }
            wr_chain = p->next;
        }
        chain_len -= sync_prefix_len;
        sync_prefix_len = 0;
        {
            std::lock_guard<std::mutex> rlk(route_mu_);
            tier = (pol == TransportPolicy::kForceTcp) ? TransportTier::kTcp : active_tier_.load();
            path = active_path_;
            rc_hold = active_rc_;
            rc = rc_hold.get();
            ep = path_epoch_.load(std::memory_order_relaxed);
            rc_un_fenced = (rc != nullptr && !rc->fenced.load(std::memory_order_acquire));
        }
    }

    // 3. FAST PATH: Steady-State Zero-Allocation Chained Doorbell on `RDMA_RC`!
    if (sync_prefix_len == 0 && tier == TransportTier::kRdmaRc && rc != nullptr && rc_un_fenced) {
        if (st->posted_rc.get() != rc) {
            if (st->posted_rc) {
                if (st->holding_sq_inflight) {
                    st->posted_rc->sq_inflight.fetch_sub(1, std::memory_order_seq_cst);
                    st->holding_sq_inflight = false;
                }
                node_->RetireRcRouteAsync(std::move(st->posted_rc));
            }
            st->posted_rc = rc_hold;
            st->posted_epoch = ep;
            st->posted_rc_rtr_verified = false;
        }

        if (!st->posted_rc_rtr_verified) {
            std::unique_lock<std::mutex> rlk(rc->ready_mu);
            if (!rc->peer_rtr_ready && !rc->fenced.load()) {
                rc->ready_cv.wait_for(rlk, std::chrono::milliseconds(15), [&]() {
                    return rc->peer_rtr_ready || rc->fenced.load();
                });
                rc->peer_rtr_ready = true;
            }
            st->posted_rc_rtr_verified = true;
        }

        const NicId local_nic = static_cast<NicId>(rc->path.local_nic);
        const NicId remote_nic = static_cast<NicId>(rc->path.remote_nic);
        uint64_t remote_log_base = 0;
        uint32_t remote_log_rkey = 0;
        bool has_remote_log = false;
        bool remote_log_queried = false;

        const uint64_t begin_seq = st->tail_seq;
        uint64_t cur_seq = begin_seq;
        const bool blind_mode = blind_retransmit_.load(std::memory_order_relaxed);
        const bool want_onesided_witness =
            !blind_mode &&
            (onesided_witness_.load(std::memory_order_relaxed) ||
             (AdaptiveWitnessEnabled() && (st->rc_inflight_spans >= 4 || chain_len >= 4)));

        // Keep stack descriptor arrays well under 4 KiB (`16 * 128B + 16 * 16B = 2,304 B`) so GCC's
        // `-fstack-clash-protection` never emits stack-page probe instructions on the hot path!
        static constexpr size_t kStackWrCap = 16;
        ibv_send_wr stack_wrs[kStackWrCap];
        ibv_sge stack_sges[kStackWrCap];
        std::unique_ptr<ibv_send_wr[]> heap_wrs;
        std::unique_ptr<ibv_sge[]> heap_sges;
        ibv_send_wr* wr_arr = stack_wrs;
        ibv_sge* sge_arr = stack_sges;
        if (chain_len > kStackWrCap) {
            heap_wrs = std::make_unique<ibv_send_wr[]>(chain_len);
            heap_sges = std::make_unique<ibv_sge[]>(chain_len);
            wr_arr = heap_wrs.get();
            sge_arr = heap_sges.get();
        }

        ibv_send_wr* hw_head = nullptr;
        ibv_send_wr* hw_tail = nullptr;
        uint64_t raw_tail_wr_id = 0;
        uint32_t hw_wr_count = 0;
        size_t wr_idx = 0;

        for (ibv_send_wr* p = wr_chain; p != nullptr; p = p->next, ++wr_idx) {
            auto& ws = st->slots[cur_seq & (AsyncChainState::kSlotCap - 1)];
            ws.seq = cur_seq;
            ws.slot = static_cast<uint16_t>(cur_seq & (AsyncChainState::kSlotCap - 1));
            ws.ts = static_cast<uint16_t>(((cur_seq >> 10) % 0x3FFFu) + 1u);
            ws.orig_opcode = p->opcode;
            ws.local_addr = reinterpret_cast<void*>(p->sg_list[0].addr);
            ws.length = p->sg_list[0].length;
            ws.orig_flags = p->send_flags;
            ws.active = true;
            ws.saved_ptr = nullptr;

            uint32_t lkey = 0;
            if (!ResolveLocalLkeyFast(st, ws.local_addr, ws.length, local_nic, &lkey)) {
                if (bad_wr_out != nullptr) *bad_wr_out = p;
                return Status::InvalidArgument("PostSendChain: unregistered local SGE buffer");
            }

            const bool is_atomic = (p->opcode == IBV_WR_ATOMIC_CMP_AND_SWP ||
                                    p->opcode == IBV_WR_ATOMIC_FETCH_AND_ADD);
            const uintptr_t raw_raddr = is_atomic
                                            ? static_cast<uintptr_t>(p->wr.atomic.remote_addr)
                                            : static_cast<uintptr_t>(p->wr.rdma.remote_addr);
            uint32_t rkey = 0;
            if (!ResolveRemoteAddrFast(st, raw_raddr, ws.length, remote_nic, &ws.region_id,
                                       &ws.remote_offset, &rkey)) {
                if (bad_wr_out != nullptr) *bad_wr_out = p;
                return Status::OutOfBounds("PostSendChain: remote address outside registered MR");
            }

            ibv_sge& hw_sge = sge_arr[wr_idx];
            hw_sge.addr = p->sg_list[0].addr;
            hw_sge.length = ws.length;
            hw_sge.lkey = lkey;

            ibv_send_wr& hw_wr = wr_arr[wr_idx];
            hw_wr.wr_id = 0;
            hw_wr.next = nullptr;
            hw_wr.sg_list = &hw_sge;
            hw_wr.num_sge = 1;
            hw_wr.send_flags = 0;
            hw_wr.imm_data = 0;

            ibv_send_wr* slot_tail = &hw_wr;

            if (p->opcode == IBV_WR_RDMA_READ) {
                hw_wr.opcode = IBV_WR_RDMA_READ;
                hw_wr.wr.rdma.remote_addr = raw_raddr;
                hw_wr.wr.rdma.rkey = rkey;
            } else if (p->opcode == IBV_WR_RDMA_WRITE ||
                       p->opcode == IBV_WR_RDMA_WRITE_WITH_IMM) {
                // Unconditionally backup all small writes (<=1 KiB) into L2-hot `small_bufs`
                // (<=64B, 64 KiB total) or `inline_bufs` (65..1024B) so coroutine buffer reuse
                // can never corrupt selective replay; >1 KiB bulk KV blocks stay 100% zero-copy!
                if (ws.length > 0 && ws.local_addr != nullptr) {
                    if (ws.length <= AsyncChainState::kSmallPayloadCap) {
                        std::memcpy(ws.small_ptr, ws.local_addr, ws.length);
                        ws.saved_ptr = ws.small_ptr;
                    } else if (ws.length <= AsyncChainState::kInlinePayloadCap) {
                        std::memcpy(ws.inline_ptr, ws.local_addr, ws.length);
                        ws.saved_ptr = ws.inline_ptr;
                    }
                }
                hw_wr.wr.rdma.remote_addr = raw_raddr;
                hw_wr.wr.rdma.rkey = rkey;
                if ((p->send_flags & IBV_SEND_INLINE) != 0 && ws.length > 0 && ws.length <= 64) {
                    hw_wr.send_flags |= IBV_SEND_INLINE;
                }
                if (blind_mode) {
                    hw_wr.opcode = IBV_WR_RDMA_WRITE;
                } else if (want_onesided_witness) {
                    if (!remote_log_queried) {
                        has_remote_log =
                            GetRemoteLogAccess(remote_nic, &remote_log_base, &remote_log_rkey);
                        remote_log_queried = true;
                    }
                    if (has_remote_log) {
                        hw_wr.opcode = IBV_WR_RDMA_WRITE;
                        auto& waux = *ws.witness_ptr;
                        waux.log_slot.time_stamp = ws.ts;
                        waux.log_wr.wr_id = 0;
                        waux.log_wr.next = nullptr;
                        waux.log_wr.send_flags = IBV_SEND_INLINE;
                        waux.log_wr.wr.rdma.remote_addr =
                            remote_log_base +
                            static_cast<uint64_t>(ws.slot) * sizeof(CompletionLogSlot);
                        waux.log_wr.wr.rdma.rkey = remote_log_rkey;
                        hw_wr.next = &waux.log_wr;
                        slot_tail = &waux.log_wr;
                        ++hw_wr_count;
                    } else {
                        hw_wr.opcode = IBV_WR_RDMA_WRITE_WITH_IMM;
                        hw_wr.imm_data = htonl(PackImmTag(ws.ts, ws.slot));
                    }
                } else {
                    hw_wr.opcode = IBV_WR_RDMA_WRITE_WITH_IMM;
                    hw_wr.imm_data = htonl(PackImmTag(ws.ts, ws.slot));
                }
            } else if (p->opcode == IBV_WR_ATOMIC_CMP_AND_SWP) {
                ws.compare_val = p->wr.atomic.compare_add;
                ws.swap_val = p->wr.atomic.swap;
                hw_wr.opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
                hw_wr.wr.atomic.remote_addr = raw_raddr;
                hw_wr.wr.atomic.rkey = rkey;
                hw_wr.wr.atomic.compare_add = ws.compare_val;
                hw_wr.wr.atomic.swap = ws.swap_val;
            } else if (p->opcode == IBV_WR_ATOMIC_FETCH_AND_ADD) {
                ws.compare_val = p->wr.atomic.compare_add;
                hw_wr.opcode = IBV_WR_ATOMIC_FETCH_AND_ADD;
                hw_wr.wr.atomic.remote_addr = raw_raddr;
                hw_wr.wr.atomic.rkey = rkey;
                hw_wr.wr.atomic.compare_add = ws.compare_val;
            } else {
                if (bad_wr_out != nullptr) *bad_wr_out = p;
                return Status::NotSupported("Unsupported opcode in PostSendChain");
            }

            if (hw_tail != nullptr) {
                hw_tail->next = &hw_wr;
            } else {
                hw_head = &hw_wr;
            }
            hw_tail = slot_tail;
            raw_tail_wr_id = p->wr_id;
            ++hw_wr_count;
            ++cur_seq;
        }

        const uint64_t user_wr_id = (tail_wr_id_override >= 0)
                                        ? static_cast<uint64_t>(tail_wr_id_override)
                                        : raw_tail_wr_id;
        const uint64_t span_seq = st->next_span;
        hw_tail->wr_id = span_seq;
        hw_tail->send_flags |= IBV_SEND_SIGNALED;

        if (!st->holding_sq_inflight) {
            rc->sq_inflight.fetch_add(1, std::memory_order_seq_cst);
            st->holding_sq_inflight = true;
        }

        int post_rc = -1;
        ibv_send_wr* hw_bad = nullptr;
        {
            std::lock_guard<FastSpinLock> sq_lk(rc->sq_mu);
            if (!rc->fenced.load(std::memory_order_seq_cst)) {
                post_rc = ibv_post_send(rc->qp, hw_head, &hw_bad);
            }
        }

        // Local SQ backpressure (`ENOMEM`) is NOT a wire/NIC failure: harvest CQEs and retry!
        if (post_rc == ENOMEM && !rc->fenced.load(std::memory_order_acquire) &&
            st->rc_inflight_spans > 0) {
            const uint64_t bp_deadline =
                SteadyUs() + static_cast<uint64_t>(node_->config_.health.op_timeout_ms) * 1000ull;
            bool cqe_err = false;
            while (post_rc == ENOMEM && !cqe_err && !rc->fenced.load(std::memory_order_acquire) &&
                   SteadyUs() < bp_deadline) {
                RcRouteInstance::MinimalWc wcs[16];
                int n = 0;
                {
                    std::lock_guard<FastSpinLock> sq_lk(rc->sq_mu);
                    n = rc->PollSendMinimal(16, wcs);
                }
                if (n < 0) {
                    cqe_err = true;
                    break;
                }
                for (int i = 0; i < n; ++i) {
                    if (wcs[i].status != IBV_WC_SUCCESS) {
                        cqe_err = true;
                        break;
                    }
                    st->MarkSpanCompleted(wcs[i].wr_id, /*queue_for_user=*/true);
                }
                if (!cqe_err && n > 0) {
                    std::lock_guard<FastSpinLock> sq_lk(rc->sq_mu);
                    if (!rc->fenced.load(std::memory_order_seq_cst)) {
                        hw_bad = nullptr;
                        post_rc = ibv_post_send(rc->qp, hw_head, &hw_bad);
                    } else {
                        post_rc = -1;
                    }
                }
            }
        }

        if (post_rc == 0) {
            auto& sp = st->spans[span_seq & (AsyncChainState::kSpanCap - 1)];
            sp.span_seq = span_seq;
            sp.begin_seq = begin_seq;
            sp.end_seq = cur_seq;
            sp.user_wr_id = user_wr_id;
            sp.hw_wr_count = hw_wr_count;
            sp.deliver_to_user =
                (user_wr_id != 0 && user_wr_id != AsyncChainState::kAppMagicWrId);
            sp.completed = false;

            st->tail_seq = cur_seq;
            st->next_span = span_seq + 1;
            st->last_posted_span = span_seq;
            ++st->rc_inflight_spans;
            st->rc_inflight_wrs += hw_wr_count;
            stat_ops_rdma_rc_.store(
                stat_ops_rdma_rc_.load(std::memory_order_relaxed) + chain_len,
                std::memory_order_relaxed);
            return Status::Ok();
        }

        // `ibv_post_send` failed (e.g. RC route fenced mid-call!): rollback tentative slots,
        // recover any prior in-flight spans, and fall through to execute this chain on the
        // surviving DCQP / RC / TCP path!
        for (uint64_t s = begin_seq; s < cur_seq; ++s) {
            st->slots[s & (AsyncChainState::kSlotCap - 1)].active = false;
        }
        Status rec_st = RecoverAsyncChainsLocked(st, ep, "post_send_chain_err");
        if (!rec_st.ok()) {
            if (bad_wr_out != nullptr) *bad_wr_out = wr_chain;
            return rec_st;
        }
    }

    // 4. DEGRADED / FAILOVER PATH (`RDMA_DC` or `TCP`, or immediate fallback from fenced `RC`,
    //    or `RAID_SLOW_PATH=1` 2-phase CAS / FAA):
    //    Execute each WR in program order across the surviving route and synthesize completion!
    const uint64_t failovers_before_sync = stat_failovers_.load(std::memory_order_acquire);
    uint64_t raw_tail_wr_id = 0;
    for (ibv_send_wr* p = wr_chain; p != nullptr; p = p->next) {
        AsyncChainState::WrSlot tmp{};
        const uint64_t dummy_seq = st->tail_seq++;
        tmp.seq = dummy_seq;
        tmp.slot = static_cast<uint16_t>(dummy_seq & (AsyncChainState::kSlotCap - 1));
        tmp.ts = static_cast<uint16_t>(((dummy_seq >> 10) % 0x3FFFu) + 1u);
        tmp.orig_opcode = p->opcode;
        tmp.local_addr = reinterpret_cast<void*>(p->sg_list[0].addr);
        tmp.length = p->sg_list[0].length;
        tmp.orig_flags = p->send_flags;
        tmp.compare_val = p->wr.atomic.compare_add;
        tmp.swap_val = p->wr.atomic.swap;
        st->head_seq = st->tail_seq;

        const bool is_atomic = (p->opcode == IBV_WR_ATOMIC_CMP_AND_SWP ||
                                p->opcode == IBV_WR_ATOMIC_FETCH_AND_ADD);
        const uintptr_t raw_raddr = is_atomic
                                        ? static_cast<uintptr_t>(p->wr.atomic.remote_addr)
                                        : static_cast<uintptr_t>(p->wr.rdma.remote_addr);
        if (!ResolveRemoteAddrFast(st, raw_raddr, tmp.length, /*remote_nic=*/0, &tmp.region_id,
                                   &tmp.remote_offset, nullptr)) {
            if (!node_->ResolveRemoteAddress(peer_->peer_node_id, raw_raddr, tmp.length,
                                             &tmp.region_id, &tmp.remote_offset)) {
                if (bad_wr_out != nullptr) *bad_wr_out = p;
                return Status::OutOfBounds("PostSendChain fallback: invalid remote address");
            }
        }

        Status est = ExecuteAsyncSlotOnCurrentRoute(&tmp);
        if (!est.ok()) {
            if (bad_wr_out != nullptr) *bad_wr_out = p;
            return est;
        }
        raw_tail_wr_id = p->wr_id;
    }

    const uint64_t failovers_after_sync = stat_failovers_.load(std::memory_order_acquire);
    if (recovery_telemetry_.load(std::memory_order_relaxed) &&
        failovers_after_sync > std::max(failovers_before_sync, st->last_failover_count)) {
        st->last_failover_count = failovers_after_sync;
        std::printf(
            "RECOVERY_STAT mode=%s correct=%zu incorrect=0 reads=0 drained=0 wall_ns=%lu fail=0\n",
            blind_retransmit_.load() ? "FULL" : "SELECTIVE", chain_len,
            static_cast<unsigned long>(RealtimeWallNs()));
        std::fflush(stdout);
    }

    const uint64_t user_wr_id = (tail_wr_id_override >= 0)
                                    ? static_cast<uint64_t>(tail_wr_id_override)
                                    : raw_tail_wr_id;
    const uint64_t span_seq = st->next_span++;
    st->head_span = st->next_span;
    st->last_posted_span = span_seq;

    auto& sp = st->spans[span_seq & (AsyncChainState::kSpanCap - 1)];
    sp.span_seq = span_seq;
    sp.user_wr_id = user_wr_id;
    sp.deliver_to_user = (user_wr_id != 0 && user_wr_id != AsyncChainState::kAppMagicWrId);
    sp.completed = true;
    if (sp.deliver_to_user) {
        st->PushReady(user_wr_id);
    }
    return Status::Ok();
}

int LogicalQueue::PollSendCompletion(ibv_wc* wc_out) {
    return PollSendCompletions(1, wc_out);
}

int LogicalQueue::PollSendCompletions(int max_entries, ibv_wc* wc_out) {
    if (wc_out == nullptr || max_entries <= 0 || !chain_state_) {
        return 0;
    }
    AsyncChainState* st = chain_state_.get();
    std::lock_guard<FastSpinLock> clk(st->mu);

    auto pop_batch = [&]() -> int {
        int out_n = 0;
        while (out_n < max_entries && !st->ReadyEmpty()) {
            const uint64_t uid = st->PopReadyFront();
            wc_out[out_n].wr_id = uid;
            wc_out[out_n].status = IBV_WC_SUCCESS;
            wc_out[out_n].opcode = IBV_WC_RDMA_WRITE;
            wc_out[out_n].wc_flags = 0;
            ++out_n;
        }
        return out_n;
    };

    if (!st->ReadyEmpty()) {
        return pop_batch();
    }

    if (!st->posted_rc) {
        return 0;
    }

    if (st->posted_rc->fenced.load(std::memory_order_acquire)) {
        Status rst = RecoverAsyncChainsLocked(st, st->posted_epoch, "poll_rc_fenced");
        if (!rst.ok()) {
            return -1;
        }
        return pop_batch();
    }

    while (st->posted_rc && st->rc_inflight_spans > 0) {
        RcRouteInstance::MinimalWc raw_wcs[32];
        const int poll_cap = std::min<int>(32, std::max<int>(16, max_entries));
        int n = 0;
        {
            std::lock_guard<FastSpinLock> sq_lk(st->posted_rc->sq_mu);
            n = st->posted_rc->PollSendMinimal(poll_cap, raw_wcs);
        }
        if (n == 0) {
            return 0;
        }
        if (n < 0) {
            Status rst = RecoverAsyncChainsLocked(st, st->posted_epoch, "poll_wc_err:-1");
            if (!rst.ok()) {
                return -1;
            }
            return pop_batch();
        }

        int err_status = 0;
        for (int i = 0; i < n; ++i) {
            if (raw_wcs[i].status != IBV_WC_SUCCESS) {
                err_status = static_cast<int>(raw_wcs[i].status);
                break;
            }
            st->MarkSpanCompleted(raw_wcs[i].wr_id, /*queue_for_user=*/true);
        }

        if (err_status != 0) {
            Status rst = RecoverAsyncChainsLocked(
                st, st->posted_epoch, "poll_wc_err:" + std::to_string(err_status));
            if (!rst.ok()) {
                return -1;
            }
            return pop_batch();
        }

        if (st->rc_inflight_spans == 0 && st->posted_rc && st->holding_sq_inflight) {
            st->posted_rc->sq_inflight.fetch_sub(1, std::memory_order_seq_cst);
            st->holding_sq_inflight = false;
            if (path_epoch_.load(std::memory_order_acquire) != st->posted_epoch) {
                node_->RetireRcRouteAsync(std::move(st->posted_rc));
                st->posted_rc_rtr_verified = false;
            }
        }

        const int ready_n = pop_batch();
        if (ready_n > 0) {
            return ready_n;
        }
        // Internal / unsignaled piggyback spans completed; continue polling in case a user span is
        // right behind them!
    }

    if (st->rc_inflight_spans == 0 && st->posted_rc && st->holding_sq_inflight) {
        st->posted_rc->sq_inflight.fetch_sub(1, std::memory_order_seq_cst);
        st->holding_sq_inflight = false;
    }
    return 0;
}

Status LogicalQueue::PollTillCompletion(ibv_wc* wc_out) {
    if (!chain_state_) {
        return Status::Ok();
    }
    AsyncChainState* st = chain_state_.get();
    std::lock_guard<FastSpinLock> clk(st->mu);

    const uint64_t target_span = st->last_posted_span;
    if (target_span == 0) {
        return Status::Ok();
    }
    const auto& tsp = st->spans[target_span & (AsyncChainState::kSpanCap - 1)];
    if (tsp.span_seq != target_span || tsp.completed) {
        // Already completed synchronously (e.g. on RDMA_DC / TCP fallback)! Remove its trailing
        // entry from `ready_ring` because synchronous callers don't call PollSendCompletion.
        if (tsp.span_seq == target_span && tsp.deliver_to_user) {
            st->PopReadyBackIf(tsp.user_wr_id);
        }
        if (wc_out != nullptr) {
            wc_out->wr_id = tsp.user_wr_id;
            wc_out->status = IBV_WC_SUCCESS;
            wc_out->wc_flags = 0;
        }
        return Status::Ok();
    }

    uint64_t deadline = 0;
    uint32_t spin = 0;

    while (!st->spans[target_span & (AsyncChainState::kSpanCap - 1)].completed) {
        bool timed_out = false;
        if ((++spin & 63u) == 0) {
            if (deadline == 0) {
                deadline = SteadyUs() +
                           static_cast<uint64_t>(node_->config_.health.op_timeout_ms) * 1000ull;
            } else if (SteadyUs() >= deadline) {
                timed_out = true;
            }
        }
        if (!st->posted_rc || st->posted_rc->fenced.load(std::memory_order_acquire) || timed_out) {
            Status rst = RecoverAsyncChainsLocked(st, st->posted_epoch, "poll_till_comp_fault");
            if (!rst.ok()) {
                return rst;
            }
            if (tsp.deliver_to_user) {
                st->PopReadyBackIf(tsp.user_wr_id);
            }
            break;
        }

        RcRouteInstance::MinimalWc raw_wc{};
        int n = 0;
        {
            std::lock_guard<FastSpinLock> sq_lk(st->posted_rc->sq_mu);
            n = st->posted_rc->PollSendMinimal(1, &raw_wc);
        }
        if (n == 0) {
            continue;
        }
        if (n < 0 || raw_wc.status != IBV_WC_SUCCESS) {
            Status rst = RecoverAsyncChainsLocked(st, st->posted_epoch, "poll_till_comp_wc_err");
            if (!rst.ok()) {
                return rst;
            }
            if (tsp.deliver_to_user) {
                st->PopReadyBackIf(tsp.user_wr_id);
            }
            break;
        }

        const uint64_t cseq = raw_wc.wr_id;
        const bool is_target = (cseq == target_span);
        st->MarkSpanCompleted(cseq, /*queue_for_user=*/!is_target);
    }

    if (st->rc_inflight_spans == 0 && st->posted_rc && st->holding_sq_inflight) {
        st->posted_rc->sq_inflight.fetch_sub(1, std::memory_order_seq_cst);
        st->holding_sq_inflight = false;
    }

    if (wc_out != nullptr) {
        wc_out->wr_id = tsp.user_wr_id;
        wc_out->status = IBV_WC_SUCCESS;
        wc_out->wc_flags = 0;
    }
    return Status::Ok();
}

void LogicalQueue::DiscardRecoveredCompletion(uint64_t wr_id) {
    if (!chain_state_ || wr_id == 0 || wr_id == AsyncChainState::kAppMagicWrId) {
        return;
    }
    AsyncChainState* st = chain_state_.get();
    std::lock_guard<FastSpinLock> clk(st->mu);
    st->EraseReady(wr_id);
}

void LogicalQueue::InjectRcErrorForTest() {
    std::shared_ptr<RcRouteInstance> cur;
    {
        std::lock_guard<std::mutex> lock(route_mu_);
        cur = active_rc_;
    }
    if (cur && cur->qp != nullptr) {
        std::lock_guard<FastSpinLock> sq_lk(cur->sq_mu);
        cur->hw_fenced.store(true, std::memory_order_release);
        (void)FenceQpToError(cur->qp);
        if (cur->scq != nullptr) {
            RcRouteInstance::MinimalWc discard[32];
            while (cur->PollSendMinimal(32, discard) > 0) {
            }
        }
        // Enqueue a 0-SGE signaled WR onto the now-`IBV_QPS_ERR` QP so hardware immediately
        // generates an `IBV_WC_WR_FLUSH_ERR` CQE without touching the wire (modeling lost ACKs).
        ibv_send_wr flush_sentinel{};
        flush_sentinel.wr_id = ~0ull;
        flush_sentinel.opcode = IBV_WR_RDMA_WRITE;
        flush_sentinel.send_flags = IBV_SEND_SIGNALED;
        ibv_send_wr* bad = nullptr;
        (void)ibv_post_send(cur->qp, &flush_sentinel, &bad);
    }
}

}  // namespace core
}  // namespace raid
