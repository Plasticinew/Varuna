#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "raid/completion_log.h"
#include "raid/transport.h"
#include "raid/types.h"

namespace raid {

namespace core {
class Node;
}  // namespace core

// Zero-rdma_cm RDMA runtime context wrapping bilateral `raid::core::Node`.
// Uses PIMPL so public SDK headers never leak <infiniband/verbs.h> or <mlx5dv.h>.
class RdmaContext {
public:
    RdmaContext();
    ~RdmaContext();

    RdmaContext(const RdmaContext&) = delete;
    RdmaContext& operator=(const RdmaContext&) = delete;

    // Initialize bilateral multi-NIC RDMA runtime from EngineConfig.
    Status Initialize(const EngineConfig& config,
                      std::shared_ptr<ServerRegionTable> shared_regions);

    bool IsReady() const;
    size_t DeviceCount() const;
    core::Node* CoreNode() const;

    Status RegisterLocalMemory(void* addr, size_t size, uint32_t region_id);
    Status UnregisterLocalMemory(uint32_t region_id);

    Status StartListeners(bool allow_ephemeral_fallback = false);
    void StopListeners();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace raid
