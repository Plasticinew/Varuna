#include "raid/engine.h"

namespace raid {

Engine::Engine(EngineConfig config)
    : config_(std::move(config)),
      regions_(std::make_shared<ServerRegionTable>()),
      rdma_ctx_(std::make_unique<RdmaContext>()) {}

Engine::~Engine() { Stop(); }

Status Engine::Create(const EngineConfig& config, std::unique_ptr<Engine>* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("Engine::Create requires non-null output");
    }
    if (!config.enable_rdma && !config.enable_tcp) {
        return Status::InvalidArgument("At least one of enable_rdma or enable_tcp must be true");
    }

    std::unique_ptr<Engine> engine(new Engine(config));

    if (config.enable_rdma) {
        // Best-effort RDMA initialization: if hardware or config is absent and TCP is enabled,
        // continue cleanly in TCP-only mode.
        Status rdma_st = engine->rdma_ctx_->Initialize(config, engine->regions_);
        if (!rdma_st.ok() && !config.enable_tcp) {
            return rdma_st;
        }
    }

    *out = std::move(engine);
    return Status::Ok();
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

    if (rdma_ctx_ && rdma_ctx_->IsReady()) {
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
    if (rdma_ctx_ && rdma_ctx_->IsReady()) {
        rdma_ctx_->UnregisterLocalMemory(mr.region_id);
    }
    return regions_->UnregisterRegion(mr.region_id);
}

Status Engine::Listen(const EndpointAddr& local_addr) {
    if (config_.enable_tcp) {
        if (!tcp_server_) {
            tcp_server_ = std::make_unique<TcpRmaServer>(regions_);
        }
        Status tcp_st = tcp_server_->Start(local_addr.host, local_addr.tcp_port);
        if (!tcp_st.ok()) {
            return tcp_st;
        }
    }

    if (config_.enable_rdma && rdma_ctx_ && rdma_ctx_->IsReady()) {
        Status rdma_st = rdma_ctx_->StartListeners();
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
}

uint16_t Engine::ListeningTcpPort() const {
    return tcp_server_ ? tcp_server_->bound_port() : 0;
}

Status Engine::Connect(const EndpointAddr& peer, std::unique_ptr<Channel>* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("Engine::Connect requires non-null output");
    }

    std::unique_ptr<TransportBackend> rdma_backend;
    if (config_.enable_rdma && rdma_ctx_ && rdma_ctx_->IsReady() && peer.rdma_port != 0) {
        rdma_backend = rdma_ctx_->CreateClientBackend(peer, config_.health.op_timeout_ms);
    }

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
        ch_id, std::move(rdma_backend), std::move(tcp_backend),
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

bool Engine::RdmaAvailable() const { return rdma_ctx_ && rdma_ctx_->IsReady(); }

}  // namespace raid
