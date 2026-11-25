#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "raid/channel.h"
#include "raid/completion_log.h"
#include "raid/rdma_transport.h"
#include "raid/status.h"
#include "raid/tcp_transport.h"
#include "raid/types.h"

namespace raid {

// Top-level R-AID runtime entry point.
//
// Unified M3 engine built directly on bilateral `raid::core::Node` (zero `rdma_cm`,
// zero legacy `zQP`), supporting both:
//   1. Classic Client/Server workflow (`Listen(local_addr)` + `Connect(peer_addr, &ch)`), and
//   2. Symmetric Bilateral Multi-NIC P2P workflow (`Start()` + `ConnectPeer(...)` +
//      `OpenChannel(...)` + `SetIncomingChannelCallback(...)`).
class Engine {
public:
    using IncomingChannelCallback = std::function<void(std::shared_ptr<Channel>)>;

    static Status Create(const EngineConfig& config, std::unique_ptr<Engine>* out);
    ~Engine();

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Register local memory across all initialized RDMA NICs and TCP RMA region table.
    Status RegisterMemory(void* ptr, size_t size, MemRegion* out);
    Status UnregisterMemory(const MemRegion& mr);

    // Start symmetric bilateral multi-NIC control plane (`TcpBond` + `NicMonitor` + probes).
    Status Start();

    // Classic server listener (starts `TcpRmaServer` + bilateral `core::Node` listeners).
    Status Listen(const EndpointAddr& local_addr);
    void Stop();

    // Actual TCP port bound by Listen() (helpful when local_addr.tcp_port == 0).
    uint16_t ListeningTcpPort() const;

    // Bound bilateral `TcpBond` control ports across local NICs/binds.
    std::vector<uint16_t> ControlPorts() const;

    // Bilateral P2P seed handshake (auto-discovers all peer NICs, GIDs, DCTs, MRs, & subflows).
    Status ConnectPeer(const std::string& seed_ip,
                       uint16_t seed_port,
                       uint32_t* peer_node_id_out = nullptr);

    // Open a bidirectional fault-tolerant Channel to an already-connected `peer_node_id`.
    Status OpenChannel(uint32_t peer_node_id, std::unique_ptr<Channel>* out);

    // Open `count` bidirectional Channels to `peer_node_id` via batched 1-RTT OOB `kQpOpenReq`.
    Status OpenChannelBatch(uint32_t peer_node_id,
                            size_t count,
                            std::vector<std::unique_ptr<Channel>>* out);

    // Classic endpoint connect (uses bilateral `core::Node` when RDMA is configured and
    // `peer.rdma_port != 0`, or standalone `TcpRmaClientBackend` for pure-TCP endpoints).
    Status Connect(const EndpointAddr& peer, std::unique_ptr<Channel>* out);

    // Configure global transport-switch callback inherited by newly created channels.
    void SetTransportSwitchCallback(SwitchCallback cb);

    // Optional callback invoked when a remote peer opens a symmetric bilateral Channel to us.
    void SetIncomingChannelCallback(IncomingChannelCallback cb);

    bool RdmaAvailable() const;
    bool DcBridgeAvailable() const;
    uint32_t NodeId() const;
    core::Node* CoreNode() const;
    const EngineConfig& config() const { return config_; }

    // Access shared ServerRegionTable (primarily for diagnostics/tests).
    std::shared_ptr<ServerRegionTable> RegionTable() const { return regions_; }

private:
    struct ChannelRegistry {
        std::mutex mu;
        std::unordered_map<uint64_t, std::weak_ptr<Channel::SwitchSink>> sinks;
    };

    explicit Engine(EngineConfig config);
    void WireCoreCallbacks();
    std::unique_ptr<Channel> WrapCoreQueue(const std::shared_ptr<core::LogicalQueue>& q);

    EngineConfig config_;
    std::shared_ptr<ServerRegionTable> regions_;
    std::unique_ptr<TcpRmaServer> tcp_server_;
    std::unique_ptr<RdmaContext> rdma_ctx_;
    std::shared_ptr<ChannelRegistry> registry_;

    mutable std::mutex peer_cache_mu_;
    std::unordered_map<std::string, uint32_t> peer_seed_cache_;

    std::atomic<uint64_t> next_channel_id_{1};
    mutable std::mutex cb_mu_;
    SwitchCallback default_switch_cb_;
    IncomingChannelCallback incoming_channel_cb_;
};

}  // namespace raid
