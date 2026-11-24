#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

#include "raid/channel.h"
#include "raid/completion_log.h"
#include "raid/rdma_transport.h"
#include "raid/status.h"
#include "raid/tcp_transport.h"
#include "raid/types.h"

namespace raid {

// Top-level R-AID runtime entry point.
// Manages memory registration, server listeners (RDMA + TCP), and client channels.
// Works seamlessly on RDMA-equipped clusters AND on TCP-only development machines.
class Engine {
public:
    static Status Create(const EngineConfig& config, std::unique_ptr<Engine>* out);
    ~Engine();

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Register local memory for both RDMA (across all NICs) and TCP RMA.
    Status RegisterMemory(void* ptr, size_t size, MemRegion* out);
    Status UnregisterMemory(const MemRegion& mr);

    // Start listening for incoming peer connections (TCP RMA + optional RDMA).
    Status Listen(const EndpointAddr& local_addr);
    void Stop();

    // Actual TCP port bound by Listen() (helpful when local_addr.tcp_port == 0).
    uint16_t ListeningTcpPort() const;

    // Connect to a remote peer and return an auto-downgrading/upgrading Channel.
    Status Connect(const EndpointAddr& peer, std::unique_ptr<Channel>* out);

    // Configure global transport-switch callback inherited by newly created channels.
    void SetTransportSwitchCallback(SwitchCallback cb);

    bool RdmaAvailable() const;
    const EngineConfig& config() const { return config_; }

    // Access shared ServerRegionTable (primarily for diagnostics/tests).
    std::shared_ptr<ServerRegionTable> RegionTable() const { return regions_; }

private:
    explicit Engine(EngineConfig config);

    EngineConfig config_;
    std::shared_ptr<ServerRegionTable> regions_;
    std::unique_ptr<TcpRmaServer> tcp_server_;
    std::unique_ptr<RdmaContext> rdma_ctx_;

    std::atomic<uint64_t> next_channel_id_{1};
    mutable std::mutex cb_mu_;
    SwitchCallback default_switch_cb_;
};

}  // namespace raid
