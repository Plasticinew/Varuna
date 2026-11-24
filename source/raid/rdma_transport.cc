#include "raid/rdma_transport.h"

#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "zQP.h"

namespace raid {

namespace {

constexpr size_t kBounceBufBytes = 64u * 1024u;
constexpr uint64_t kRdmaQpLogIdTag = (1ull << 63);

}  // namespace

struct RdmaContext::Impl {
    zrdma::zEndpoint* ep = nullptr;
    zrdma::zPD* pd = nullptr;
    zrdma::zQP_listener* listener = nullptr;
    std::shared_ptr<ServerRegionTable> shared_regions;

    mutable std::mutex mr_mu;
    struct LocalMrEntry {
        uint8_t* addr = nullptr;
        size_t size = 0;
        uint32_t region_id = 0;
        uint32_t lkey = 0;
        ibv_mr* mr = nullptr;
    };
    std::unordered_map<uint32_t, LocalMrEntry> local_mrs;

    std::mutex listener_mu;
    std::vector<std::thread> listener_threads;
    bool listeners_started = false;

    ~Impl() {
        if (listener != nullptr) {
            listener->stop.store(true);
        }
        // zQP_listen blocks in rdma_get_cm_event; detach cleanly on shutdown.
        for (auto& t : listener_threads) {
            if (t.joinable()) {
                t.detach();
            }
        }
        if (pd != nullptr) {
            zrdma::zPD_destroy(pd);
            pd = nullptr;
        }
        if (ep != nullptr) {
            zrdma::zEP_destroy(ep);
            ep = nullptr;
        }
    }

    bool FindLocalLkey(const void* buf, size_t len, uint32_t* lkey_out) const {
        if (buf == nullptr) {
            return false;
        }
        const auto ptr = reinterpret_cast<uintptr_t>(buf);
        std::lock_guard<std::mutex> lock(mr_mu);
        for (const auto& kv : local_mrs) {
            const auto base = reinterpret_cast<uintptr_t>(kv.second.addr);
            if (ptr >= base && (ptr - base) <= kv.second.size &&
                len <= kv.second.size - (ptr - base)) {
                *lkey_out = kv.second.lkey;
                return true;
            }
        }
        return false;
    }
};

class RdmaRaidBackend : public TransportBackend {
public:
    RdmaRaidBackend(std::shared_ptr<RdmaContext::Impl> ctx,
                      EndpointAddr peer,
                      uint32_t timeout_ms)
        : ctx_(std::move(ctx)), peer_(std::move(peer)), timeout_ms_(timeout_ms) {}

    ~RdmaRaidBackend() override { Disconnect(); }

    TransportKind Kind() const override {
        std::lock_guard<std::mutex> lock(mu_);
        if (data_qp_ != nullptr && data_qp_->current_device != data_qp_->primary_device) {
            int d = data_qp_->current_device;
            bool rc_ready =
                (d >= 0 && static_cast<size_t>(d) < data_qp_->m_requestors.size() &&
                 data_qp_->m_requestors[d] != nullptr &&
                 data_qp_->m_requestors[d]->status_ == zrdma::ZSTATUS_CONNECTED);
            if (!rc_ready || data_qp_->in_recovery.load()) {
                return TransportKind::kRdmaDc;
            }
        }
        return TransportKind::kRdmaRc;
    }

    bool IsConnected() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return connected_ && data_qp_ != nullptr;
    }

    Status Connect() override {
        std::lock_guard<std::mutex> lock(mu_);
        if (connected_ && data_qp_ != nullptr) {
            return Status::Ok();
        }
        if (!ctx_ || ctx_->ep == nullptr || ctx_->pd == nullptr) {
            return Status::NotConnected("RDMA context is not initialized");
        }
        if (peer_.rdma_port == 0) {
            return Status::NotConnected("Peer RDMA port is not configured");
        }

        // Fast-fail if the primary RDMA port is physically DOWN so background upgrade probes
        // do not block in rdma_resolve_addr during a link outage.
        if (!ctx_->ep->m_devices.empty() && ctx_->ep->m_devices[0] != nullptr &&
            ctx_->ep->m_devices[0]->context != nullptr) {
            ibv_port_attr port_attr{};
            if (ibv_query_port(ctx_->ep->m_devices[0]->context, 1, &port_attr) != 0 ||
                port_attr.state != IBV_PORT_ACTIVE) {
                return Status::NotConnected("Primary RDMA port is not ACTIVE");
            }
        }

        // Reset any previously errored device status so reconnection probes can succeed
        // after a physical RDMA link recovers.
        for (auto* dev : ctx_->ep->m_devices) {
            if (dev != nullptr && dev->status.load() == zrdma::ZSTATUS_ERROR) {
                dev->status.store(zrdma::ZSTATUS_INIT);
            }
        }

        const std::string port_str = std::to_string(peer_.rdma_port);
        if (!rkey_table_) {
            rkey_table_ = std::make_unique<zrdma::rkeyTable>();
        }

        // Only run the RPC GetAddr handshake on initial connect; remote memory base & rkeys
        // remain unchanged across RDMA link down/up recovery cycles.
        if (remote_base_addr_ == 0 || remote_rkey_ == 0) {
            rpc_qp_ = zrdma::zQP_create(ctx_->pd, ctx_->ep, rkey_table_.get(), zrdma::ZQP_RPC);
            if (rpc_qp_ == nullptr) {
                return Status::TransportError("Failed to create R-AID RPC QP");
            }
            if (zrdma::zQP_connect(rpc_qp_, 0, peer_.host, port_str) != 0) {
                rpc_qp_ = nullptr;
                return Status::TransportError("Failed to connect R-AID RPC QP to " + peer_.host +
                                              ":" + port_str);
            }
            zrdma::zQP_RPC_GetAddr(rpc_qp_, &remote_base_addr_, &remote_rkey_);
        }

        data_qp_ = zrdma::zQP_create(ctx_->pd, ctx_->ep, rkey_table_.get(), zrdma::ZQP_ONESIDED);
        if (data_qp_ == nullptr) {
            return Status::TransportError("Failed to create R-AID data QP");
        }
        zrdma::zQP_bind_dci(data_qp_);
        if (zrdma::zQP_connect(data_qp_, 0, peer_.host, port_str) != 0) {
            data_qp_ = nullptr;
            return Status::TransportError("Failed to connect R-AID data QP to " + peer_.host +
                                          ":" + port_str);
        }

        if (bounce_mr_ == nullptr) {
            uint64_t addr_u64 = 0;
            bounce_mr_ = zrdma::mr_malloc_create(ctx_->pd, addr_u64, kBounceBufBytes);
            bounce_buf_ = reinterpret_cast<uint8_t*>(addr_u64);
        }

        connected_ = (remote_base_addr_ != 0 && bounce_mr_ != nullptr);
        if (!connected_) {
            return Status::TransportError("Failed to fetch remote RDMA base address or allocate bounce MR");
        }
        return Status::Ok();
    }

    void Disconnect() override {
        std::lock_guard<std::mutex> lock(mu_);
        connected_ = false;
        data_qp_ = nullptr;
        rpc_qp_ = nullptr;
    }

    Status GetRemoteRegion(uint32_t region_id, RemoteRegion* out) override {
        if (out == nullptr) {
            return Status::InvalidArgument("GetRemoteRegion requires non-null out");
        }
        std::lock_guard<std::mutex> lock(mu_);
        if (!connected_ || remote_base_addr_ == 0) {
            return Status::NotConnected("RDMA backend not connected");
        }
        out->base_addr = remote_base_addr_;
        out->size = MAX_REMOTE_SIZE;
        out->region_id = region_id == 0 ? 1 : region_id;
        return Status::Ok();
    }

    Status Execute(const OpDesc& op,
                   uint64_t /*channel_id*/,
                   uint32_t /*imm_tag*/,
                   uint64_t* atomic_old_out) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (!connected_ || data_qp_ == nullptr) {
            return Status::NotConnected("RDMA backend not connected");
        }

        void* remote_ptr = reinterpret_cast<void*>(remote_base_addr_ + op.remote_offset);

        switch (op.op) {
            case OpType::kRead: {
                uint32_t lkey = 0;
                bool direct = ctx_->FindLocalLkey(op.local_buf, op.length, &lkey);
                if (!direct && op.length > kBounceBufBytes) {
                    return Status::InvalidArgument("Unregistered RDMA read buffer exceeds bounce limit");
                }
                void* target_local = direct ? op.local_buf : bounce_buf_;
                uint32_t use_lkey = direct ? lkey : bounce_mr_->lkey;
                int rc = zrdma::z_read(data_qp_, target_local, use_lkey, op.length,
                                       remote_ptr, remote_rkey_);
                if (rc != 0) {
                    connected_ = false;
                    return Status::TransportError("R-AID z_read failed");
                }
                if (!direct && op.length > 0) {
                    std::memcpy(op.local_buf, bounce_buf_, op.length);
                }
                return Status::Ok();
            }

            case OpType::kWrite: {
                uint32_t lkey = 0;
                bool direct = ctx_->FindLocalLkey(op.local_buf, op.length, &lkey);
                if (!direct && op.length > kBounceBufBytes) {
                    return Status::InvalidArgument("Unregistered RDMA write buffer exceeds bounce limit");
                }
                void* src_local = direct ? op.local_buf : bounce_buf_;
                uint32_t use_lkey = direct ? lkey : bounce_mr_->lkey;
                if (!direct && op.length > 0) {
                    std::memcpy(bounce_buf_, op.local_buf, op.length);
                }
                int rc = zrdma::z_write(data_qp_, src_local, use_lkey, op.length,
                                        remote_ptr, remote_rkey_);
                last_qp_id_ = static_cast<uint64_t>(data_qp_->qp_id_);
                last_log_slot_ = static_cast<uint16_t>(
                    (data_qp_->entry_end_.load() - 1 + WR_ENTRY_NUM) % WR_ENTRY_NUM);
                last_log_ts_ = static_cast<uint16_t>(data_qp_->time_stamp);
                last_cas_uid_ = 0;
                has_last_op_log_ = true;
                if (rc != 0) {
                    connected_ = false;
                    return Status::TransportError("R-AID z_write failed");
                }
                return Status::Ok();
            }

            case OpType::kCas: {
                uint64_t expected = op.compare_val;
                std::memcpy(bounce_buf_, &expected, sizeof(uint64_t));
                int rc = zrdma::z_CAS(data_qp_, bounce_buf_, bounce_mr_->lkey,
                                      op.swap_or_add, remote_ptr, remote_rkey_);
                last_qp_id_ = static_cast<uint64_t>(data_qp_->qp_id_);
                last_log_slot_ = static_cast<uint16_t>(
                    (data_qp_->entry_end_.load() - 1 + WR_ENTRY_NUM) % WR_ENTRY_NUM);
                last_log_ts_ = static_cast<uint16_t>(data_qp_->time_stamp);
                zrdma::zAtomic_entry ae{};
                ae.time_stamp = last_log_ts_;
                ae.qp_id = static_cast<uint16_t>(data_qp_->qp_id_);
                ae.offset = last_log_slot_;
                std::memcpy(&last_cas_uid_, &ae, sizeof(uint64_t));
                has_last_op_log_ = true;
                if (rc != 0) {
                    connected_ = false;
                    return Status::TransportError("R-AID z_CAS failed");
                }
                uint64_t old_val = 0;
                std::memcpy(&old_val, bounce_buf_, sizeof(uint64_t));
                if (atomic_old_out != nullptr) {
                    *atomic_old_out = old_val;
                }
                if (op.local_buf != nullptr) {
                    std::memcpy(op.local_buf, &old_val, sizeof(uint64_t));
                }
                return Status::Ok();
            }

            case OpType::kFaa:
                return Status::NotSupported("RDMA FAA not enabled on R-AID zQP; use TCP fallback");
        }
        return Status::NotSupported("Unsupported OpType");
    }

    uint64_t RemoteLogId(uint64_t fallback_channel_id) const override {
        std::lock_guard<std::mutex> lock(mu_);
        if (data_qp_ != nullptr && data_qp_->qp_id_ > 0) {
            return kRdmaQpLogIdTag | static_cast<uint64_t>(data_qp_->qp_id_);
        }
        if (last_qp_id_ > 0) {
            return kRdmaQpLogIdTag | last_qp_id_;
        }
        return fallback_channel_id;
    }

    bool GetLastOpLogInfo(uint16_t* slot, uint16_t* timestamp, uint64_t* cas_uid) const override {
        std::lock_guard<std::mutex> lock(mu_);
        if (!has_last_op_log_) {
            return false;
        }
        if (slot != nullptr) {
            *slot = last_log_slot_;
        }
        if (timestamp != nullptr) {
            *timestamp = last_log_ts_;
        }
        if (cas_uid != nullptr) {
            *cas_uid = last_cas_uid_;
        }
        return true;
    }

    Status ReadCompletionLog(uint64_t /*channel_id*/,
                             CompletionLogSlot* out_slots,
                             size_t slot_count) override {
        if (out_slots == nullptr || slot_count == 0) {
            return Status::InvalidArgument("ReadCompletionLog requires non-null buffer");
        }
        // When RDMA is healthy, R-AID zQP reads its own server_cmd_msg_ log during z_recovery;
        // cross-transport recovery uses the surviving TCP backend's ReadCompletionLog.
        std::memset(out_slots, 0, slot_count * sizeof(CompletionLogSlot));
        return Status::NotSupported("Cross-transport completion log fetch should use TCP backend");
    }

    Status Probe(uint64_t* rtt_us) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (!connected_ || data_qp_ == nullptr || bounce_mr_ == nullptr) {
            return Status::NotConnected("RDMA backend not connected");
        }
        const auto t0 = std::chrono::steady_clock::now();
        int rc = zrdma::z_read(data_qp_, bounce_buf_, bounce_mr_->lkey, sizeof(uint64_t),
                               reinterpret_cast<void*>(remote_base_addr_), remote_rkey_);
        if (rc != 0) {
            connected_ = false;
            return Status::TransportError("RDMA 8B health probe failed");
        }
        if (rtt_us != nullptr) {
            const auto t1 = std::chrono::steady_clock::now();
            *rtt_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
        }
        return Status::Ok();
    }

private:
    std::shared_ptr<RdmaContext::Impl> ctx_;
    EndpointAddr peer_;
    uint32_t timeout_ms_ = 2000;

    mutable std::mutex mu_;
    bool connected_ = false;
    std::unique_ptr<zrdma::rkeyTable> rkey_table_;
    zrdma::zQP* rpc_qp_ = nullptr;
    zrdma::zQP* data_qp_ = nullptr;
    uint64_t remote_base_addr_ = 0;
    uint32_t remote_rkey_ = 0;
    uint8_t* bounce_buf_ = nullptr;
    ibv_mr* bounce_mr_ = nullptr;
    uint64_t last_qp_id_ = 0;
    uint16_t last_log_slot_ = 0;
    uint16_t last_log_ts_ = 0;
    uint64_t last_cas_uid_ = 0;
    bool has_last_op_log_ = false;
};

// ==================== RdmaContext ====================

RdmaContext::RdmaContext() : impl_(std::make_shared<Impl>()) {}
RdmaContext::~RdmaContext() = default;

Status RdmaContext::Initialize(const EngineConfig& config,
                               std::shared_ptr<ServerRegionTable> shared_regions) {
    impl_->shared_regions = std::move(shared_regions);

    if (!config.enable_rdma) {
        return Status::NotSupported("RDMA disabled by EngineConfig");
    }
    if (config.rdma_config_file.empty()) {
        return Status::NotSupported("No rdma_config_file configured; running in TCP-only mode");
    }

    zrdma::zDeviceConfig dev_cfg{};
    if (zrdma::load_config(config.rdma_config_file.c_str(), &dev_cfg) != 0 ||
        dev_cfg.num_devices == 0) {
        return Status::TransportError("Failed to load RDMA device config: " +
                                      config.rdma_config_file);
    }

    impl_->ep = zrdma::zEP_create(config.rdma_config_file);
    if (impl_->ep == nullptr || impl_->ep->m_device_num <= 0) {
        return Status::TransportError("Failed to open RDMA devices from " +
                                      config.rdma_config_file);
    }

    impl_->pd = zrdma::zPD_create(impl_->ep, /*pool_size=*/1);
    if (impl_->pd == nullptr) {
        return Status::TransportError("Failed to create R-AID zPD");
    }

    return Status::Ok();
}

bool RdmaContext::IsReady() const {
    return impl_ && impl_->ep != nullptr && impl_->pd != nullptr && impl_->ep->m_device_num > 0;
}

size_t RdmaContext::DeviceCount() const {
    if (!IsReady()) {
        return 0;
    }
    return static_cast<size_t>(impl_->ep->m_device_num);
}

Status RdmaContext::RegisterLocalMemory(void* addr, size_t size, uint32_t region_id) {
    if (!IsReady()) {
        return Status::NotConnected("RDMA context not ready");
    }
    ibv_mr* mr = zrdma::mr_create(impl_->pd, addr, size);
    if (mr == nullptr) {
        return Status::TransportError("RDMA mr_create failed");
    }
    if (impl_->listener != nullptr) {
        zrdma::zQP_reg_mem(impl_->listener, addr, size);
    }

    std::lock_guard<std::mutex> lock(impl_->mr_mu);
    Impl::LocalMrEntry entry;
    entry.addr = static_cast<uint8_t*>(addr);
    entry.size = size;
    entry.region_id = region_id;
    entry.lkey = mr->lkey;
    entry.mr = mr;
    impl_->local_mrs[region_id] = entry;
    return Status::Ok();
}

Status RdmaContext::UnregisterLocalMemory(uint32_t region_id) {
    std::lock_guard<std::mutex> lock(impl_->mr_mu);
    impl_->local_mrs.erase(region_id);
    return Status::Ok();
}

Status RdmaContext::StartListeners() {
    if (!IsReady()) {
        return Status::NotConnected("RDMA context not ready");
    }
    std::lock_guard<std::mutex> lock(impl_->listener_mu);
    if (impl_->listeners_started) {
        return Status::Ok();
    }

    impl_->listener = zrdma::zQP_listener_create(impl_->pd, impl_->ep);
    if (impl_->listener == nullptr) {
        return Status::TransportError("Failed to create zQP_listener");
    }

    // Bind any already-registered memory regions to the RDMA listener.
    {
        std::lock_guard<std::mutex> mr_lock(impl_->mr_mu);
        for (const auto& kv : impl_->local_mrs) {
            zrdma::zQP_reg_mem(impl_->listener, kv.second.addr, kv.second.size);
        }
    }

    // Bridge responder-side RDMA completion logs (zQP_listener::qp_info) into TCP fallback
    // queries so clients can still classify pre/post-failure RDMA ops if all RDMA NICs fail.
    if (impl_->shared_regions) {
        std::weak_ptr<Impl> weak_impl = impl_;
        impl_->shared_regions->SetExternalLogReader(
            [weak_impl](uint64_t log_id, CompletionLogSlot* out_slots, size_t slot_count) -> bool {
                if ((log_id & kRdmaQpLogIdTag) == 0) {
                    return false;
                }
                auto locked = weak_impl.lock();
                if (!locked || locked->listener == nullptr || locked->listener->qp_info == nullptr) {
                    return false;
                }
                const uint64_t qp_id = log_id & ~kRdmaQpLogIdTag;
                if (qp_id >= MAX_QP_NUM || locked->listener->qp_info[qp_id].addr == 0) {
                    return false;
                }
                auto* base = reinterpret_cast<void*>(locked->listener->qp_info[qp_id].addr);
                const auto* wr_log = static_cast<const zrdma::zWR_entry*>(base);
                const size_t n = std::min<size_t>(slot_count, WR_ENTRY_NUM);
                for (size_t i = 0; i < n; ++i) {
                    const auto* cas_buf = zrdma::cas_buffer_at(base, static_cast<int>(i));
                    uint16_t ts = static_cast<uint16_t>(wr_log[i].time_stamp);
                    uint16_t fin = (wr_log[i].time_stamp != 0 || wr_log[i].finished != 0) ? 1 : 0;
                    if (ts == 0 && cas_buf->time_stamp != 0) {
                        ts = static_cast<uint16_t>(cas_buf->time_stamp);
                        fin = 1;
                    }
                    out_slots[i].time_stamp = ts;
                    out_slots[i].finished = fin;
                    out_slots[i].reserved = 0;
                    out_slots[i].cas_old_value = cas_buf->buffer;
                }
                if (slot_count > n) {
                    std::memset(out_slots + n, 0, (slot_count - n) * sizeof(CompletionLogSlot));
                }
                return true;
            });
    }

    for (int i = 0; i < impl_->ep->m_device_num; ++i) {
        std::string ip = impl_->ep->m_devices[i]->eth_ip;
        std::string port = impl_->ep->m_devices[i]->port;
        impl_->listener_threads.emplace_back([listener = impl_->listener, i, ip, port]() {
            zrdma::zQP_listen(listener, i, ip, port);
        });
    }

    impl_->listeners_started = true;
    return Status::Ok();
}

void RdmaContext::StopListeners() {
    std::lock_guard<std::mutex> lock(impl_->listener_mu);
    if (impl_->listener != nullptr) {
        impl_->listener->stop.store(true);
    }
}

std::unique_ptr<TransportBackend> RdmaContext::CreateClientBackend(const EndpointAddr& peer,
                                                                   uint32_t timeout_ms) {
    if (!IsReady() || peer.rdma_port == 0) {
        return nullptr;
    }
    return std::make_unique<RdmaRaidBackend>(impl_, peer, timeout_ms);
}

}  // namespace raid
