#include "raid/engine.h"

#include "raid/core/node.h"

namespace raid {

namespace {

TransportKind TierToTransportKind(core::TransportTier tier) {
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

Engine::Engine(EngineConfig config)
    : config_(std::move(config)),
      regions_(std::make_shared<ServerRegionTable>()),
      rdma_ctx_(std::make_unique<RdmaContext>()),
      registry_(std::make_shared<ChannelRegistry>()) {}

Engine::~Engine() { Stop(); }

Status Engine::Create(const EngineConfig& config, std::unique_ptr<Engine>* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("Engine::Create requires non-null output");
    }
    if (!config.enable_rdma && !config.enable_tcp) {
        return Status::InvalidArgument("At least one of enable_rdma or enable_tcp must be true");
    }

    std::unique_ptr<Engine> engine(new Engine(config));

    if (config.enable_rdma || !config.tcp_binds.empty()) {
        Status core_st = engine->rdma_ctx_->Initialize(config, engine->regions_);
        if (!core_st.ok() && !config.enable_tcp) {
            return core_st;
        }
        if (core_st.ok()) {
            engine->WireCoreCallbacks();
        }
    }

    *out = std::move(engine);
    return Status::Ok();
}

void Engine::WireCoreCallbacks() {
    core::Node* node = CoreNode();
    if (node == nullptr) {
        return;
    }

    std::weak_ptr<ChannelRegistry> weak_reg = registry_;
    node->SetFailoverCallback([weak_reg](const core::FailoverEvent& fev) {
        auto reg = weak_reg.lock();
        if (!reg) {
            return;
        }
        std::shared_ptr<Channel::SwitchSink> sink;
        {
            std::lock_guard<std::mutex> lock(reg->mu);
            auto it = reg->sinks.find(fev.queue_id);
            if (it != reg->sinks.end()) {
                sink = it->second.lock();
                if (!sink) {
                    reg->sinks.erase(it);
                }
            }
        }
        if (sink) {
            TransportSwitchEvent ev{};
            ev.from = TierToTransportKind(fev.from_tier);
            ev.to = TierToTransportKind(fev.to_tier);
            ev.epoch = fev.path_epoch;
            ev.reason = fev.reason;
            ev.from_local_nic = fev.from_path.local_nic;
            ev.from_remote_nic = fev.from_path.remote_nic;
            ev.to_local_nic = fev.to_path.local_nic;
            ev.to_remote_nic = fev.to_path.remote_nic;
            ev.switch_latency_us = fev.duration_us;
            sink->Invoke(ev);
        }
    });

    node->SetIncomingQueueCallback([this](std::shared_ptr<core::LogicalQueue> q) {
        IncomingChannelCallback inc_cb;
        {
            std::lock_guard<std::mutex> lock(cb_mu_);
            inc_cb = incoming_channel_cb_;
        }
        if (!inc_cb) {
            return;
        }
        std::unique_ptr<Channel> uptr = WrapCoreQueue(q);
        std::shared_ptr<Channel> sptr(std::move(uptr));
        inc_cb(std::move(sptr));
    });
}

std::unique_ptr<Channel> Engine::WrapCoreQueue(const std::shared_ptr<core::LogicalQueue>& q) {
    SwitchCallback cb;
    {
        std::lock_guard<std::mutex> lock(cb_mu_);
        cb = default_switch_cb_;
    }

    std::weak_ptr<ChannelRegistry> weak_reg = registry_;
    auto on_close = [weak_reg](uint64_t qid) {
        if (auto reg = weak_reg.lock()) {
            std::lock_guard<std::mutex> lock(reg->mu);
            reg->sinks.erase(qid);
        }
    };

    const uint64_t ch_id = next_channel_id_.fetch_add(1);
    auto channel = std::make_unique<Channel>(
        ch_id, CoreNode(), q, config_.default_policy, config_.health, std::move(cb),
        std::move(on_close));
    {
        std::lock_guard<std::mutex> lock(registry_->mu);
        registry_->sinks[q->queue_id()] = channel->GetSwitchSink();
    }
    return channel;
}

Status Engine::RegisterMemory(void* ptr, size_t size, MemRegion* out) {
    if (ptr == nullptr || size == 0 || out == nullptr) {
        return Status::InvalidArgument("RegisterMemory requires non-null ptr, size > 0, and out");
    }

    uint32_t region_id = 0;
    Status st = regions_->RegisterRegion(ptr, size, &region_id);
    if (!st.ok()) {
        return st;
    }

    if (CoreNode() != nullptr) {
        Status rdma_st = rdma_ctx_->RegisterLocalMemory(ptr, size, region_id);
        if (!rdma_st.ok() && !config_.enable_tcp) {
            regions_->UnregisterRegion(region_id);
            return rdma_st;
        }
    }

    out->addr = ptr;
    out->size = size;
    out->region_id = region_id;
    return Status::Ok();
}

Status Engine::UnregisterMemory(const MemRegion& mr) {
    if (!mr.valid()) {
        return Status::InvalidArgument("Invalid MemRegion");
    }
    if (CoreNode() != nullptr) {
        return rdma_ctx_->UnregisterLocalMemory(mr.region_id);
    }
    return regions_->UnregisterRegion(mr.region_id);
}

Status Engine::Start() {
    if (CoreNode() == nullptr) {
        return Status::NotSupported("Bilateral core node is not configured");
    }
    return rdma_ctx_->StartListeners(/*allow_ephemeral_fallback=*/false);
}

Status Engine::Listen(const EndpointAddr& local_addr) {
    if (config_.enable_tcp && !local_addr.host.empty()) {
        if (!tcp_server_) {
            tcp_server_ = std::make_unique<TcpRmaServer>(regions_);
        }
        Status tcp_st = tcp_server_->Start(local_addr.host, local_addr.tcp_port);
        if (!tcp_st.ok()) {
            return tcp_st;
        }
    }

    if (CoreNode() != nullptr) {
        Status rdma_st = rdma_ctx_->StartListeners(/*allow_ephemeral_fallback=*/false);
        if (!rdma_st.ok() && !config_.enable_tcp) {
            return rdma_st;
        }
    }

    return Status::Ok();
}

void Engine::Stop() {
    if (tcp_server_) {
        tcp_server_->Stop();
    }
    if (rdma_ctx_) {
        rdma_ctx_->StopListeners();
    }
    std::lock_guard<std::mutex> lock(peer_cache_mu_);
    peer_seed_cache_.clear();
}

uint16_t Engine::ListeningTcpPort() const {
    return tcp_server_ ? tcp_server_->bound_port() : 0;
}

std::vector<uint16_t> Engine::ControlPorts() const {
    core::Node* node = CoreNode();
    return node ? node->ControlBoundPorts() : std::vector<uint16_t>{};
}

Status Engine::ConnectPeer(const std::string& seed_ip,
                           uint16_t seed_port,
                           uint32_t* peer_node_id_out) {
    core::Node* node = CoreNode();
    if (node == nullptr) {
        return Status::NotConnected("Bilateral core node is not initialized");
    }
    Status st = rdma_ctx_->StartListeners(/*allow_ephemeral_fallback=*/true);
    if (!st.ok()) {
        return st;
    }

    const std::string key = seed_ip + ":" + std::to_string(seed_port);
    {
        std::lock_guard<std::mutex> lock(peer_cache_mu_);
        auto it = peer_seed_cache_.find(key);
        if (it != peer_seed_cache_.end()) {
            if (peer_node_id_out != nullptr) {
                *peer_node_id_out = it->second;
            }
            return Status::Ok();
        }
    }

    uint32_t peer_id = 0;
    st = node->ConnectPeer(seed_ip, seed_port, &peer_id);
    if (!st.ok()) {
        return st;
    }
    {
        std::lock_guard<std::mutex> lock(peer_cache_mu_);
        peer_seed_cache_[key] = peer_id;
    }
    if (peer_node_id_out != nullptr) {
        *peer_node_id_out = peer_id;
    }
    return Status::Ok();
}

Status Engine::OpenChannel(uint32_t peer_node_id, std::unique_ptr<Channel>* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("Engine::OpenChannel requires non-null output");
    }
    core::Node* node = CoreNode();
    if (node == nullptr) {
        return Status::NotConnected("Bilateral core node is not initialized");
    }
    std::shared_ptr<core::LogicalQueue> q;
    Status st = node->OpenQueue(peer_node_id, &q);
    if (!st.ok()) {
        return st;
    }
    auto channel = WrapCoreQueue(q);
    st = channel->Connect();
    if (!st.ok()) {
        return st;
    }
    *out = std::move(channel);
    return Status::Ok();
}

Status Engine::OpenChannelBatch(uint32_t peer_node_id,
                                size_t count,
                                std::vector<std::unique_ptr<Channel>>* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("Engine::OpenChannelBatch requires non-null output");
    }
    out->clear();
    core::Node* node = CoreNode();
    if (node == nullptr) {
        return Status::NotConnected("Bilateral core node is not initialized");
    }
    std::vector<std::shared_ptr<core::LogicalQueue>> qs;
    Status st = node->OpenQueueBatch(peer_node_id, count, &qs);
    if (!st.ok()) {
        return st;
    }
    out->reserve(qs.size());
    for (const auto& q : qs) {
        auto ch = WrapCoreQueue(q);
        st = ch->Connect();
        if (!st.ok()) {
            return st;
        }
        out->push_back(std::move(ch));
    }
    return Status::Ok();
}

Status Engine::Connect(const EndpointAddr& peer, std::unique_ptr<Channel>* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("Engine::Connect requires non-null output");
    }

    // Preferred path: bilateral multi-NIC `core::Node` (Pure-Verbs RC + DcBridgePlugin + TcpBond).
    if (config_.enable_rdma && CoreNode() != nullptr && peer.rdma_port != 0) {
        uint32_t peer_id = 0;
        Status st = ConnectPeer(peer.host, peer.rdma_port, &peer_id);
        if (!st.ok() && !peer.tcp_host.empty() && peer.tcp_host != peer.host) {
            // Try secondary NIC OOB port (`rdma_port + 1`) if primary seed NIC is down at boot.
            st = ConnectPeer(peer.tcp_host, static_cast<uint16_t>(peer.rdma_port + 1), &peer_id);
        }
        if (st.ok()) {
            return OpenChannel(peer_id, out);
        }
        if (!config_.enable_tcp || config_.default_policy == TransportPolicy::kForceRdma ||
            peer.tcp_port == 0) {
            return st;
        }
    }

    // Standalone TCP RMA fallback / TCP-only client mode.
    std::unique_ptr<TransportBackend> tcp_backend;
    if (config_.enable_tcp && peer.tcp_port != 0) {
        const std::string& tcp_target = peer.tcp_host.empty() ? peer.host : peer.tcp_host;
        tcp_backend = std::make_unique<TcpRmaClientBackend>(
            tcp_target, peer.tcp_port, config_.health.op_timeout_ms);
    }

    SwitchCallback cb;
    {
        std::lock_guard<std::mutex> lock(cb_mu_);
        cb = default_switch_cb_;
    }

    const uint64_t ch_id = next_channel_id_.fetch_add(1);
    auto channel = std::make_unique<Channel>(
        ch_id, /*rdma_backend=*/nullptr, std::move(tcp_backend),
        config_.default_policy, config_.health, std::move(cb));

    Status st = channel->Connect();
    if (!st.ok()) {
        return st;
    }

    *out = std::move(channel);
    return Status::Ok();
}

void Engine::SetTransportSwitchCallback(SwitchCallback cb) {
    std::lock_guard<std::mutex> lock(cb_mu_);
    default_switch_cb_ = std::move(cb);
}

void Engine::SetIncomingChannelCallback(IncomingChannelCallback cb) {
    std::lock_guard<std::mutex> lock(cb_mu_);
    incoming_channel_cb_ = std::move(cb);
}

bool Engine::RdmaAvailable() const { return rdma_ctx_ && rdma_ctx_->IsReady(); }

bool Engine::DcBridgeAvailable() const {
    core::Node* node = CoreNode();
    return node != nullptr && node->DcBridgeActive();
}

uint32_t Engine::NodeId() const {
    core::Node* node = CoreNode();
    return node != nullptr ? node->node_id() : config_.node_id;
}

core::Node* Engine::CoreNode() const {
    return rdma_ctx_ ? rdma_ctx_->CoreNode() : nullptr;
}

}  // namespace raid
