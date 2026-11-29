#include "raid/channel.h"

#include <chrono>
#include <cstring>

#include "raid/core/node.h"

namespace raid {

namespace {

TransportKind ToTransportKind(core::TransportTier tier) {
    switch (tier) {
        case core::TransportTier::kNone:
            return TransportKind::kNone;
        case core::TransportTier::kRdmaRc:
            return TransportKind::kRdmaRc;
        case core::TransportTier::kRdmaDc:
            return TransportKind::kRdmaDc;
        case core::TransportTier::kTcp:
            return TransportKind::kTcp;
    }
    return TransportKind::kNone;
}

}  // namespace

// ==================== Channel::InflightGate ====================

Channel::InflightGate::InflightGate(Channel* ch) : ch_(ch) {
    std::unique_lock<std::mutex> lock(ch_->gate_mu_);
    ch_->gate_cv_.wait(lock, [this]() { return !ch_->switching_; });
    ++ch_->inflight_ops_;
}

Channel::InflightGate::~InflightGate() {
    std::lock_guard<std::mutex> lock(ch_->gate_mu_);
    if (ch_->inflight_ops_ > 0) {
        --ch_->inflight_ops_;
    }
    if (ch_->switching_ && ch_->inflight_ops_ == 0) {
        ch_->gate_cv_.notify_all();
    }
}

// ==================== Channel ====================

Channel::Channel(uint64_t channel_id,
                 std::unique_ptr<TransportBackend> rdma_backend,
                 std::unique_ptr<TransportBackend> tcp_backend,
                 TransportPolicy policy,
                 HealthConfig health_cfg,
                 SwitchCallback switch_cb,
                 PathHealthMonitor::ClockFn clock_fn)
    : channel_id_(channel_id),
      rdma_backend_(std::move(rdma_backend)),
      tcp_backend_(std::move(tcp_backend)),
      health_cfg_(health_cfg),
      rdma_health_(health_cfg, std::move(clock_fn)),
      policy_(policy),
      blind_retransmit_(health_cfg.blind_retransmit),
      switch_sink_(std::make_shared<SwitchSink>()) {
    switch_sink_->switch_cb = std::move(switch_cb);
}

Channel::Channel(uint64_t channel_id,
                 core::Node* core_node,
                 std::shared_ptr<core::LogicalQueue> core_queue,
                 TransportPolicy policy,
                 HealthConfig health_cfg,
                 SwitchCallback switch_cb,
                 std::function<void(uint64_t)> on_close)
    : channel_id_(channel_id),
      core_node_(core_node),
      core_queue_(std::move(core_queue)),
      on_close_(std::move(on_close)),
      health_cfg_(health_cfg),
      rdma_health_(health_cfg),
      policy_(policy),
      blind_retransmit_(health_cfg.blind_retransmit),
      switch_sink_(std::make_shared<SwitchSink>()) {
    switch_sink_->switch_cb = std::move(switch_cb);
    if (core_queue_) {
        core_queue_->SetTransportPolicy(policy);
        core_queue_->SetBlindRetransmit(health_cfg.blind_retransmit);
        const TransportKind initial =
            (policy == TransportPolicy::kForceTcp)
                ? TransportKind::kTcp
                : ToTransportKind(core_queue_->CurrentTier());
        switch_sink_->active_transport.store(initial, std::memory_order_release);
    }
}

Channel::~Channel() { Close(); }

Status Channel::Connect() {
    const TransportPolicy pol = policy_.load();

    // Native Bilateral Core Mode (`core::LogicalQueue`).
    if (core_queue_ != nullptr) {
        core_queue_->SetTransportPolicy(pol);
        core_queue_->SetBlindRetransmit(blind_retransmit_.load());
        const TransportKind cur = ToTransportKind(core_queue_->CurrentTier());
        if (pol == TransportPolicy::kForceRdma &&
            cur != TransportKind::kRdmaRc && cur != TransportKind::kRdmaDc) {
            return Status::NotConnected("RDMA path unavailable under kForceRdma");
        }
        const TransportKind effective =
            (pol == TransportPolicy::kForceTcp) ? TransportKind::kTcp : cur;
        switch_sink_->active_transport.store(effective, std::memory_order_release);
        return Status::Ok();
    }

    // Standalone TransportBackend Mode.
    Status tcp_st = Status::NotConnected("TCP backend not configured");
    if (tcp_backend_ != nullptr && pol != TransportPolicy::kForceRdma) {
        tcp_st = tcp_backend_->Connect();
    }

    Status rdma_st = Status::NotConnected("RDMA backend not configured");
    if (rdma_backend_ != nullptr && pol != TransportPolicy::kForceTcp) {
        rdma_st = rdma_backend_->Connect();
    }

    if (pol == TransportPolicy::kForceTcp) {
        if (!tcp_st.ok()) {
            return tcp_st;
        }
        switch_sink_->active_transport.store(TransportKind::kTcp);
    } else if (pol == TransportPolicy::kForceRdma) {
        if (!rdma_st.ok()) {
            return rdma_st;
        }
        switch_sink_->active_transport.store(rdma_backend_->Kind());
    } else {
        if (rdma_st.ok()) {
            switch_sink_->active_transport.store(rdma_backend_->Kind());
        } else if (tcp_st.ok()) {
            switch_sink_->active_transport.store(TransportKind::kTcp);
            if (rdma_backend_ != nullptr) {
                rdma_health_.TripImmediately();
                stat_downgrades_.fetch_add(1);
                EmitSwitchEvent(TransportKind::kRdmaRc, TransportKind::kTcp, epoch_.load(),
                                "initial_rdma_connect_failed");
            }
        } else {
            return Status::AllPathsFailed("Both RDMA (" + rdma_st.ToString() + ") and TCP (" +
                                          tcp_st.ToString() + ") failed to connect");
        }
    }

    if (health_cfg_.enable_auto_upgrade && rdma_backend_ != nullptr && tcp_backend_ != nullptr) {
        probe_thread_ = std::thread(&Channel::ProbeLoop, this);
    }

    return Status::Ok();
}

void Channel::Close() {
    if (closed_.exchange(true)) {
        return;
    }
    if (on_close_ && core_queue_) {
        on_close_(core_queue_->queue_id());
    }
    {
        std::lock_guard<std::mutex> lock(probe_sleep_mu_);
        probe_sleep_cv_.notify_all();
    }
    if (probe_thread_.joinable()) {
        probe_thread_.join();
    }
    if (rdma_backend_ != nullptr) {
        rdma_backend_->Disconnect();
    }
    if (tcp_backend_ != nullptr) {
        tcp_backend_->Disconnect();
    }
    switch_sink_->active_transport.store(TransportKind::kNone);
    cq_cv_.notify_all();
}

Status Channel::GetRemoteRegion(uint32_t region_id, RemoteRegion* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("GetRemoteRegion requires non-null output");
    }
    if (core_queue_ != nullptr && core_node_ != nullptr) {
        if (core_node_->LookupPeerRegion(core_queue_->peer_node_id(), region_id, out)) {
            return Status::Ok();
        }
        return Status::NotFound("Remote region not found for region_id=" +
                                std::to_string(region_id));
    }
    if (tcp_backend_ != nullptr && tcp_backend_->IsConnected()) {
        Status st = tcp_backend_->GetRemoteRegion(region_id, out);
        if (st.ok()) {
            return st;
        }
    }
    if (rdma_backend_ != nullptr && rdma_backend_->IsConnected()) {
        return rdma_backend_->GetRemoteRegion(region_id, out);
    }
    return Status::NotConnected("No connected transport available for GetRemoteRegion");
}

Status Channel::Read(void* local_buf, uint64_t remote_offset, uint32_t length,
                     uint32_t region_id) {
    OpDesc op{};
    op.op = OpType::kRead;
    op.semantics = OpSemantics::kIdempotent;
    op.region_id = region_id;
    op.local_buf = local_buf;
    op.remote_offset = remote_offset;
    op.length = length;
    TransportKind used = TransportKind::kNone;
    return ExecuteOpInternal(op, &used, nullptr);
}

Status Channel::Write(const void* local_buf, uint64_t remote_offset, uint32_t length,
                      OpSemantics semantics, uint32_t region_id) {
    OpDesc op{};
    op.op = OpType::kWrite;
    op.semantics = semantics;
    op.region_id = region_id;
    op.local_buf = const_cast<void*>(local_buf);
    op.remote_offset = remote_offset;
    op.length = length;
    TransportKind used = TransportKind::kNone;
    return ExecuteOpInternal(op, &used, nullptr);
}

Status Channel::CompareAndSwap(uint64_t* old_val, uint64_t remote_offset,
                               uint64_t expected, uint64_t desired,
                               uint32_t region_id) {
    OpDesc op{};
    op.op = OpType::kCas;
    op.semantics = OpSemantics::kExactlyOnce;
    op.region_id = region_id;
    op.local_buf = old_val;
    op.remote_offset = remote_offset;
    op.length = sizeof(uint64_t);
    op.compare_val = expected;
    op.swap_or_add = desired;
    TransportKind used = TransportKind::kNone;
    return ExecuteOpInternal(op, &used, old_val);
}

Status Channel::FetchAndAdd(uint64_t* old_val, uint64_t remote_offset,
                            uint64_t add_val, uint32_t region_id) {
    return FetchAndAdd(old_val, remote_offset, add_val, region_id,
                       ToOpSemantics(faa_mode_.load(std::memory_order_acquire)));
}

Status Channel::FetchAndAdd(uint64_t* old_val, uint64_t remote_offset,
                            uint64_t add_val, uint32_t region_id,
                            OpSemantics semantics) {
    OpDesc op{};
    op.op = OpType::kFaa;
    op.semantics = semantics;
    op.region_id = region_id;
    op.local_buf = old_val;
    op.remote_offset = remote_offset;
    op.length = sizeof(uint64_t);
    op.swap_or_add = add_val;
    TransportKind used = TransportKind::kNone;
    return ExecuteOpInternal(op, &used, old_val);
}

Status Channel::FetchAndAdd(uint64_t* old_val, uint64_t remote_offset,
                            uint64_t add_val, OpSemantics semantics,
                            uint32_t region_id) {
    return FetchAndAdd(old_val, remote_offset, add_val, region_id, semantics);
}

Status Channel::FetchAndAdd(uint64_t* old_val, uint64_t remote_offset,
                            uint64_t add_val, FaaMode mode,
                            uint32_t region_id) {
    return FetchAndAdd(old_val, remote_offset, add_val, region_id, ToOpSemantics(mode));
}

Status Channel::Submit(const OpDesc& op) {
    TransportKind used = TransportKind::kNone;
    uint64_t old_val = 0;
    Status st = ExecuteOpInternal(op, &used, &old_val);

    if (op.flags & kOpFlagSignaled) {
        Completion c{};
        c.user_tag = op.user_tag;
        c.status = st.code();
        c.executed_on = used;
        c.cas_old_value = old_val;
        {
            std::lock_guard<std::mutex> lock(cq_mu_);
            completions_.push_back(c);
        }
        cq_cv_.notify_all();
    }
    return st;
}

Status Channel::SubmitBatch(const OpDesc* ops, size_t count) {
    if (ops == nullptr && count > 0) {
        return Status::InvalidArgument("SubmitBatch requires non-null ops array");
    }
    Status first_err = Status::Ok();
    for (size_t i = 0; i < count; ++i) {
        Status st = Submit(ops[i]);
        if (!st.ok() && first_err.ok()) {
            first_err = st;
        }
    }
    return first_err;
}

int Channel::Poll(Completion* out, int max_entries) {
    if (out == nullptr || max_entries <= 0) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(cq_mu_);
    int n = 0;
    while (n < max_entries && !completions_.empty()) {
        out[n++] = completions_.front();
        completions_.pop_front();
    }
    return n;
}

Status Channel::Wait(uint64_t user_tag, Completion* out, int timeout_ms) {
    std::unique_lock<std::mutex> lock(cq_mu_);
    auto pred = [&]() {
        for (const auto& c : completions_) {
            if (c.user_tag == user_tag) {
                return true;
            }
        }
        return closed_.load();
    };

    if (timeout_ms < 0) {
        cq_cv_.wait(lock, pred);
    } else {
        if (!cq_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), pred)) {
            return Status::Timeout("Wait timed out for user_tag");
        }
    }

    for (auto it = completions_.begin(); it != completions_.end(); ++it) {
        if (it->user_tag == user_tag) {
            Completion found = *it;
            completions_.erase(it);
            if (out != nullptr) {
                *out = found;
            }
            return found.status == StatusCode::kOk
                       ? Status::Ok()
                       : Status(found.status, "async operation failed");
        }
    }
    return Status::NotConnected("Channel closed while waiting for completion");
}

TransportKind Channel::CurrentTransport() const {
    if (closed_.load()) {
        return TransportKind::kNone;
    }
    if (core_queue_ != nullptr) {
        if (policy_.load(std::memory_order_acquire) == TransportPolicy::kForceTcp) {
            return TransportKind::kTcp;
        }
        return ToTransportKind(core_queue_->CurrentTier());
    }
    return switch_sink_->active_transport.load(std::memory_order_acquire);
}

bool Channel::CurrentRdmaPath(int16_t* local_nic_out, int16_t* remote_nic_out) const {
    if (core_queue_ == nullptr) {
        return false;
    }
    const auto p = core_queue_->CurrentPath();
    if (!p.valid()) {
        return false;
    }
    if (local_nic_out != nullptr) *local_nic_out = p.local_nic;
    if (remote_nic_out != nullptr) *remote_nic_out = p.remote_nic;
    return true;
}

TransportPolicy Channel::Policy() const { return policy_.load(); }

void Channel::SetBlindRetransmit(bool enabled) {
    blind_retransmit_.store(enabled);
    if (core_queue_ != nullptr) {
        core_queue_->SetBlindRetransmit(enabled);
    }
}

void Channel::SetFaaMode(FaaMode mode) {
    faa_mode_.store(mode, std::memory_order_release);
    if (core_queue_ != nullptr) {
        core_queue_->SetFaaMode(mode);
    }
}

Status Channel::SetPolicy(TransportPolicy policy) {
    if (core_queue_ != nullptr) {
        const TransportKind prev = CurrentTransport();
        policy_.store(policy, std::memory_order_release);
        core_queue_->SetTransportPolicy(policy);

        if (policy == TransportPolicy::kForceRdma) {
            TransportKind cur = ToTransportKind(core_queue_->CurrentTier());
            if (cur != TransportKind::kRdmaRc && cur != TransportKind::kRdmaDc &&
                core_node_ != nullptr) {
                (void)core_node_->RunProbeCycleForPeer(core_queue_->peer_node_id());
                cur = ToTransportKind(core_queue_->CurrentTier());
            }
            if (cur != TransportKind::kRdmaRc && cur != TransportKind::kRdmaDc) {
                return Status::NotConnected("No healthy RDMA path available for kForceRdma");
            }
        }

        const TransportKind now_kind = CurrentTransport();
        switch_sink_->active_transport.store(now_kind, std::memory_order_release);
        if (prev != now_kind) {
            EmitSwitchEvent(prev, now_kind, core_queue_->CurrentEpoch(), "policy_override");
        }
        return Status::Ok();
    }

    policy_.store(policy);

    if (policy == TransportPolicy::kForceTcp) {
        if (tcp_backend_ == nullptr) {
            return Status::NotSupported("TCP backend is not configured");
        }
        Status st = tcp_backend_->Connect();
        if (!st.ok()) {
            return st;
        }
        SwitchTransportWithQuiesce(TransportKind::kTcp, "policy_force_tcp");
        return Status::Ok();
    }

    if (policy == TransportPolicy::kForceRdma) {
        if (rdma_backend_ == nullptr) {
            return Status::NotSupported("RDMA backend is not configured");
        }
        Status st = rdma_backend_->Connect();
        if (!st.ok()) {
            return st;
        }
        SwitchTransportWithQuiesce(rdma_backend_->Kind(), "policy_force_rdma");
        return Status::Ok();
    }

    return Status::Ok();
}

void Channel::SetSwitchCallback(SwitchCallback cb) {
    std::lock_guard<std::mutex> lock(switch_sink_->cb_mu);
    switch_sink_->switch_cb = std::move(cb);
}

ChannelStats Channel::GetStats() const {
    if (core_queue_ != nullptr) {
        const core::QueueStats qs = core_queue_->GetStats();
        ChannelStats s{};
        s.active_transport = CurrentTransport();
        s.epoch = qs.path_epoch;
        s.ops_rdma_rc = qs.ops_rdma_rc;
        s.ops_rdma_dc = qs.ops_rdma_dc;
        s.ops_tcp = qs.ops_tcp;
        s.downgrades = qs.failovers;
        s.upgrades = qs.rebalances;
        s.recoveries = qs.pre_failure_retransmits + qs.post_failure_skipped;
        s.pre_failure_retransmits = qs.pre_failure_retransmits;
        s.post_failure_skipped = qs.post_failure_skipped;
        s.probes_sent = qs.probes_sent;
        s.probes_succeeded = qs.probes_succeeded;
        s.probes_failed = qs.probes_failed;
        return s;
    }

    ChannelStats s{};
    s.active_transport = switch_sink_->active_transport.load();
    s.epoch = epoch_.load();
    s.ops_rdma_rc = stat_ops_rdma_rc_.load();
    s.ops_rdma_dc = stat_ops_rdma_dc_.load();
    s.ops_tcp = stat_ops_tcp_.load();
    s.downgrades = stat_downgrades_.load();
    s.upgrades = stat_upgrades_.load();
    s.recoveries = stat_recoveries_.load();
    s.pre_failure_retransmits = stat_pre_failure_retransmits_.load();
    s.post_failure_skipped = stat_post_failure_skipped_.load();
    s.probes_sent = stat_probes_sent_.load();
    s.probes_succeeded = stat_probes_succeeded_.load();
    s.probes_failed = stat_probes_failed_.load();
    return s;
}

TransportBackend* Channel::SelectBackend(TransportKind kind) const {
    if (kind == TransportKind::kTcp) {
        return tcp_backend_.get();
    }
    if (kind == TransportKind::kRdmaRc || kind == TransportKind::kRdmaDc) {
        return rdma_backend_.get();
    }
    return nullptr;
}

Status Channel::ExecuteOpInternal(const OpDesc& op,
                                  TransportKind* executed_on_out,
                                  uint64_t* atomic_old_out) {
    if (closed_.load()) {
        return Status::NotConnected("Channel is closed");
    }

    // Fast path: Native Bilateral Core Mode (`core::LogicalQueue`).
    if (core_queue_ != nullptr) {
        core::TransportTier tier_used = core::TransportTier::kNone;
        Status st = core_queue_->Execute(op, atomic_old_out, &tier_used);
        const TransportKind kind_used = ToTransportKind(tier_used);
        if (st.ok() && kind_used != TransportKind::kNone) {
            switch_sink_->active_transport.store(kind_used, std::memory_order_relaxed);
            if (executed_on_out != nullptr) {
                *executed_on_out = kind_used;
            }
        }
        return st;
    }

    // Standalone TransportBackend Mode.
    const bool track_log = (op.semantics == OpSemantics::kExactlyOnce) &&
                           (op.op == OpType::kWrite || op.op == OpType::kCas ||
                            op.op == OpType::kFaa);
    uint16_t slot = 0;
    uint16_t timestamp = 0;
    uint32_t imm_tag = 0;
    if (track_log) {
        if (!inflight_tracker_.Begin(op, &slot, &timestamp)) {
            return Status::Again("Inflight completion log is full");
        }
        imm_tag = PackImmTag(timestamp, slot);
    }

    Status st;
    TransportKind current = TransportKind::kNone;
    bool soft_downgrade_triggered = false;

    {
        InflightGate gate(this);
        current = switch_sink_->active_transport.load();
        TransportBackend* backend = SelectBackend(current);
        if (backend == nullptr) {
            if (track_log) {
                inflight_tracker_.Complete(slot);
            }
            return Status::NotConnected("No active transport backend");
        }

        const auto t0 = std::chrono::steady_clock::now();
        st = backend->Execute(op, channel_id_, imm_tag, atomic_old_out);
        if (st.ok()) {
            const auto t1 = std::chrono::steady_clock::now();
            const uint64_t rtt_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
            const TransportKind actual = backend->Kind();
            if (actual != current) {
                TransportKind prev = switch_sink_->active_transport.exchange(actual);
                if (prev != actual) {
                    const uint64_t new_epoch = epoch_.fetch_add(1) + 1;
                    if (actual == TransportKind::kRdmaDc && prev == TransportKind::kRdmaRc) {
                        stat_downgrades_.fetch_add(1);
                        EmitSwitchEvent(prev, actual, new_epoch, "l1_dcqp_failover");
                    } else if (actual == TransportKind::kRdmaRc && prev == TransportKind::kRdmaDc) {
                        stat_upgrades_.fetch_add(1);
                        EmitSwitchEvent(prev, actual, new_epoch, "l1_rc_rebuilt");
                    } else {
                        EmitSwitchEvent(prev, actual, new_epoch, "transport_change");
                    }
                }
            }
            RecordOpStat(actual);
            if (executed_on_out != nullptr) {
                *executed_on_out = actual;
            }
            if (actual != TransportKind::kTcp &&
                rdma_health_.RecordDataSuccess(rtt_us) &&
                policy_.load() != TransportPolicy::kForceRdma &&
                tcp_backend_ != nullptr) {
                soft_downgrade_triggered = true;
            }
        }
    }

    if (st.ok()) {
        if (track_log) {
            inflight_tracker_.Complete(slot);
        }
        if (soft_downgrade_triggered) {
            if (tcp_backend_->Connect().ok()) {
                SwitchTransportWithQuiesce(TransportKind::kTcp, "rdma_rtt_degraded");
            }
        }
        return Status::Ok();
    }

    if (st.IsRecoverableTransportError() || st.code() == StatusCode::kNotSupported) {
        Status rec_st = HandleTransportFailure(op, slot, timestamp, current, st,
                                               executed_on_out, atomic_old_out);
        if (track_log) {
            inflight_tracker_.Complete(slot);
        }
        return rec_st;
    }

    if (track_log) {
        inflight_tracker_.Complete(slot);
    }
    return st;
}

Status Channel::HandleTransportFailure(const OpDesc& failed_op,
                                       uint16_t slot,
                                       uint16_t timestamp,
                                       TransportKind failed_kind,
                                       const Status& err,
                                       TransportKind* recovered_on_out,
                                       uint64_t* atomic_old_out) {
    std::lock_guard<std::mutex> rec_lock(recovery_mu_);

    const bool is_unsupported_only = (err.code() == StatusCode::kNotSupported);

    if (failed_kind == TransportKind::kTcp || policy_.load() == TransportPolicy::kForceRdma ||
        tcp_backend_ == nullptr) {
        return Status::AllPathsFailed("No fallback transport available after " +
                                      std::string(TransportKindName(failed_kind)) +
                                      " error: " + err.ToString());
    }

    Status tcp_conn = tcp_backend_->Connect();
    if (!tcp_conn.ok()) {
        return Status::AllPathsFailed("RDMA failed (" + err.ToString() +
                                      ") and TCP fallback failed (" + tcp_conn.ToString() + ")");
    }

    const uint64_t recovery_log_id =
        (rdma_backend_ != nullptr) ? rdma_backend_->RemoteLogId(channel_id_) : channel_id_;
    uint16_t hw_slot = slot;
    uint16_t hw_ts = timestamp;
    uint64_t hw_cas_uid = 0;
    const bool has_hw_log_info =
        (rdma_backend_ != nullptr) &&
        rdma_backend_->GetLastOpLogInfo(&hw_slot, &hw_ts, &hw_cas_uid);

    if (!is_unsupported_only) {
        rdma_health_.TripImmediately();
        if (rdma_backend_ != nullptr) {
            rdma_backend_->Disconnect();
        }
        TransportKind prev = switch_sink_->active_transport.exchange(TransportKind::kTcp);
        if (prev != TransportKind::kTcp) {
            const uint64_t new_epoch = epoch_.fetch_add(1) + 1;
            stat_downgrades_.fetch_add(1);
            EmitSwitchEvent(prev, TransportKind::kTcp, new_epoch,
                            "rdma_error:" + err.ToString());
        }
        stat_recoveries_.fetch_add(1);
    }

    const bool protected_op = (failed_op.semantics == OpSemantics::kExactlyOnce) &&
                              (failed_op.op == OpType::kWrite || failed_op.op == OpType::kCas ||
                               failed_op.op == OpType::kFaa) &&
                              !is_unsupported_only;

    const bool blind_mode = blind_retransmit_.load();
    if (protected_op && !blind_mode) {
        std::vector<CompletionLogSlot> remote_log(kDefaultLogSlots);
        Status log_st = tcp_backend_->ReadCompletionLog(recovery_log_id, remote_log.data(),
                                                        remote_log.size());
        if (!log_st.ok()) {
            return Status::AllPathsFailed("Failed to read responder completion log over TCP: " +
                                          log_st.ToString());
        }

        if (failed_op.op == OpType::kCas && has_hw_log_info && hw_cas_uid != 0) {
            uint64_t observed = 0;
            OpDesc read_op{};
            read_op.op = OpType::kRead;
            read_op.semantics = OpSemantics::kIdempotent;
            read_op.region_id = failed_op.region_id;
            read_op.local_buf = &observed;
            read_op.remote_offset = failed_op.remote_offset;
            read_op.length = sizeof(uint64_t);
            Status rd_st = tcp_backend_->Execute(read_op, channel_id_, 0, nullptr);
            if (!rd_st.ok()) {
                return Status::AllPathsFailed("TCP CAS state read failed: " + rd_st.ToString());
            }

            if (observed == hw_cas_uid) {
                OpDesc flush_op = failed_op;
                flush_op.compare_val = hw_cas_uid;
                uint64_t flush_old = 0;
                Status fl_st = tcp_backend_->Execute(flush_op, channel_id_, 0, &flush_old);
                if (!fl_st.ok()) {
                    return Status::AllPathsFailed("TCP CAS phase-2 flush failed: " +
                                                  fl_st.ToString());
                }
                stat_post_failure_skipped_.fetch_add(1);
                if (atomic_old_out != nullptr) {
                    *atomic_old_out = failed_op.compare_val;
                }
                if (failed_op.local_buf != nullptr) {
                    std::memcpy(failed_op.local_buf, &failed_op.compare_val, sizeof(uint64_t));
                }
                RecordOpStat(TransportKind::kTcp);
                if (recovered_on_out != nullptr) {
                    *recovered_on_out = TransportKind::kTcp;
                }
                return Status::Ok();
            }

            const bool cas_logged =
                (hw_slot < remote_log.size() && remote_log[hw_slot].finished != 0 &&
                 remote_log[hw_slot].time_stamp == hw_ts);
            if (cas_logged && observed != failed_op.compare_val) {
                stat_post_failure_skipped_.fetch_add(1);
                if (atomic_old_out != nullptr) {
                    *atomic_old_out = failed_op.compare_val;
                }
                if (failed_op.local_buf != nullptr) {
                    std::memcpy(failed_op.local_buf, &failed_op.compare_val, sizeof(uint64_t));
                }
                if (recovered_on_out != nullptr) {
                    *recovered_on_out = TransportKind::kTcp;
                }
                return Status::Ok();
            }
            stat_pre_failure_retransmits_.fetch_add(1);
        } else {
            InflightRecord rec{};
            rec.active = true;
            rec.slot = has_hw_log_info ? hw_slot : slot;
            rec.time_stamp = has_hw_log_info ? hw_ts : timestamp;
            rec.op = failed_op;

            uint64_t recovered_cas_old = 0;
            const FailureClass fclass = InflightTracker::Classify(
                rec, remote_log.data(), remote_log.size(), &recovered_cas_old);

            if (fclass == FailureClass::kPostFailure) {
                stat_post_failure_skipped_.fetch_add(1);
                if (failed_op.op == OpType::kCas || failed_op.op == OpType::kFaa) {
                    if (atomic_old_out != nullptr) {
                        *atomic_old_out = recovered_cas_old;
                    }
                    if (failed_op.local_buf != nullptr) {
                        std::memcpy(failed_op.local_buf, &recovered_cas_old, sizeof(uint64_t));
                    }
                }
                if (recovered_on_out != nullptr) {
                    *recovered_on_out = TransportKind::kTcp;
                }
                return Status::Ok();
            }

            stat_pre_failure_retransmits_.fetch_add(1);
        }
    } else if (protected_op && blind_mode) {
        stat_pre_failure_retransmits_.fetch_add(1);
    }

    const uint32_t imm_tag = protected_op ? PackImmTag(timestamp, slot) : 0;
    Status replay_st = tcp_backend_->Execute(failed_op, channel_id_, imm_tag, atomic_old_out);
    if (!replay_st.ok()) {
        return Status::AllPathsFailed("TCP fallback replay failed: " + replay_st.ToString());
    }
    RecordOpStat(TransportKind::kTcp);
    if (recovered_on_out != nullptr) {
        *recovered_on_out = TransportKind::kTcp;
    }
    return Status::Ok();
}

bool Channel::SwitchTransportWithQuiesce(TransportKind target, const std::string& reason) {
    TransportKind prev = TransportKind::kNone;
    uint64_t new_epoch = 0;

    {
        std::unique_lock<std::mutex> lock(gate_mu_);
        gate_cv_.wait(lock, [this]() { return !switching_; });
        prev = switch_sink_->active_transport.load();
        if (prev == target) {
            return false;
        }
        switching_ = true;
        gate_cv_.wait(lock, [this]() { return inflight_ops_ == 0; });

        new_epoch = epoch_.fetch_add(1) + 1;
        switch_sink_->active_transport.store(target);

        if (prev == TransportKind::kTcp && target != TransportKind::kTcp) {
            stat_upgrades_.fetch_add(1);
        } else if (prev != TransportKind::kTcp && target == TransportKind::kTcp) {
            stat_downgrades_.fetch_add(1);
        }

        switching_ = false;
    }
    gate_cv_.notify_all();

    EmitSwitchEvent(prev, target, new_epoch, reason);
    return true;
}

void Channel::EmitSwitchEvent(TransportKind from, TransportKind to, uint64_t epoch,
                              const std::string& reason) {
    TransportSwitchEvent ev{};
    ev.from = from;
    ev.to = to;
    ev.epoch = epoch;
    ev.reason = reason;
    switch_sink_->Invoke(ev);
}

bool Channel::RunProbeCycleOnce() {
    if (closed_.load()) {
        return false;
    }
    if (core_queue_ != nullptr && core_node_ != nullptr) {
        return core_node_->RunProbeCycleForPeer(core_queue_->peer_node_id());
    }
    if (rdma_backend_ == nullptr) {
        return false;
    }
    const TransportPolicy pol = policy_.load();
    if (pol != TransportPolicy::kAuto && pol != TransportPolicy::kPreferRdma) {
        return false;
    }
    if (switch_sink_->active_transport.load() != TransportKind::kTcp) {
        return false;
    }

    const uint64_t token = rdma_health_.TryAdmitProbe();
    if (token == 0) {
        return false;
    }

    stat_probes_sent_.fetch_add(1);
    Status conn_st = rdma_backend_->Connect();
    if (!conn_st.ok()) {
        stat_probes_failed_.fetch_add(1);
        rdma_health_.RecordProbeFailure(token);
        return false;
    }

    uint64_t rtt_us = 0;
    Status probe_st = rdma_backend_->Probe(&rtt_us);
    if (!probe_st.ok()) {
        stat_probes_failed_.fetch_add(1);
        rdma_backend_->Disconnect();
        rdma_health_.RecordProbeFailure(token);
        return false;
    }

    stat_probes_succeeded_.fetch_add(1);
    const bool ready_to_upgrade = rdma_health_.RecordProbeSuccess(token, rtt_us);
    if (ready_to_upgrade) {
        return SwitchTransportWithQuiesce(rdma_backend_->Kind(), "rdma_probe_recovered");
    }
    return false;
}

void Channel::ProbeLoop() {
    const uint32_t sleep_ms =
        health_cfg_.probe_interval_ms > 0 ? std::min<uint32_t>(health_cfg_.probe_interval_ms, 100)
                                          : 100;
    while (!closed_.load()) {
        RunProbeCycleOnce();
        std::unique_lock<std::mutex> lock(probe_sleep_mu_);
        probe_sleep_cv_.wait_for(lock, std::chrono::milliseconds(sleep_ms),
                                 [this]() { return closed_.load(); });
    }
}

void Channel::RecordOpStat(TransportKind kind) {
    switch (kind) {
        case TransportKind::kRdmaRc:
            stat_ops_rdma_rc_.fetch_add(1);
            break;
        case TransportKind::kRdmaDc:
            stat_ops_rdma_dc_.fetch_add(1);
            break;
        case TransportKind::kTcp:
            stat_ops_tcp_.fetch_add(1);
            break;
        case TransportKind::kNone:
            break;
    }
}

}  // namespace raid
