#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "raid/completion_log.h"
#include "raid/transport.h"
#include "raid/types.h"

namespace raid {

// RAII wrapper around R-AID's multi-NIC RDMA runtime (zEndpoint, zPD, zQP_listener).
// Uses PIMPL so public headers never leak <infiniband/verbs.h> or <rdma/rdma_cma.h>.
class RdmaContext {
public:
    RdmaContext();
    ~RdmaContext();

    RdmaContext(const RdmaContext&) = delete;
    RdmaContext& operator=(const RdmaContext&) = delete;

    // Initialize RDMA devices from EngineConfig. If RDMA hardware is unavailable or
    // config is absent, returns a non-OK Status so Engine can cleanly degrade to TCP-only.
    Status Initialize(const EngineConfig& config,
                      std::shared_ptr<ServerRegionTable> shared_regions);

    bool IsReady() const;
    size_t DeviceCount() const;

    // Register local memory across all initialized RDMA PDs (hiding per-NIC lkey/rkey).
    Status RegisterLocalMemory(void* addr, size_t size, uint32_t region_id);
    Status UnregisterLocalMemory(uint32_t region_id);

    // Start RDMA CM listeners on configured devices (for server mode).
    Status StartListeners();
    void StopListeners();

    // Create a per-channel RDMA backend connected to peer's RDMA endpoint.
    std::unique_ptr<TransportBackend> CreateClientBackend(const EndpointAddr& peer,
                                                          uint32_t timeout_ms);

private:
    struct Impl;
    friend class RdmaRaidBackend;
    std::shared_ptr<Impl> impl_;
};

}  // namespace raid
