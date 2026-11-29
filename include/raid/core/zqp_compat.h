#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "raid/core/node.h"
#include "raid/status.h"

namespace raid {
namespace core {

// Parse a legacy zQP JSON device config file (`node_id`, `mlx_names`, `eth_names`, `ips`, `ports`)
// directly into a pure-Verbs `raid::core::NodeConfig` (zero Boost / zero rdma_cm dependency).
Status LoadNodeConfigFromZqpJson(const std::string& json_path, NodeConfig* out);

// Progressive Compatibility Handle for legacy zQP callers (Motor, HERD, latency_test, recover_correct).
// Accepts raw remote virtual pointers (`void* remote_addr`) and ignores potentially stale caller
// `lkey` / `rkey` values, dynamically resolving `(RegId, offset)` and orthogonal 2D `(lkey, rkey)`
// across bilateral NIC failovers and TcpBond fallback.
class ZqpCompatQueue {
public:
    ZqpCompatQueue(Node* node, std::shared_ptr<LogicalQueue> queue);
    ~ZqpCompatQueue();

    ZqpCompatQueue(const ZqpCompatQueue&) = delete;
    ZqpCompatQueue& operator=(const ZqpCompatQueue&) = delete;

    LogicalQueue* underlying() const { return queue_.get(); }
    Node* node() const { return node_; }

    void SetFaaMode(FaaMode mode) {
        if (queue_) queue_->SetFaaMode(mode);
    }
    FaaMode GetFaaMode() const {
        return queue_ ? queue_->GetFaaMode() : FaaMode::kCasExactlyOnce;
    }

    // Equivalent to `zQP_RPC_GetAddr`: returns base virtual address and rkey[0] of peer's region.
    bool GetRemoteBaseAddr(uint64_t* addr_out, uint32_t* rkey_out) const;

    // Synchronous zQP-style RMA (returns 0 on success, -1 on error).
    int Read(void* local_addr, uint32_t lkey, uint64_t length, void* remote_addr, uint32_t rkey);
    int Write(void* local_addr, uint32_t lkey, uint64_t length, void* remote_addr, uint32_t rkey);

    // Note on legacy z_CAS convention:
    //   - Caller stores `expected` in `*static_cast<uint64_t*>(local_addr)` before calling `CAS`.
    //   - Upon return (0), `*static_cast<uint64_t*>(local_addr)` is overwritten with `old_val`.
    int CAS(void* local_addr, uint32_t lkey, uint64_t new_val, void* remote_addr, uint32_t rkey);
    int FAA(void* local_addr,
            uint32_t lkey,
            uint64_t add_val,
            void* remote_addr,
            uint32_t rkey,
            FaaMode mode = FaaMode::kCasExactlyOnce);

    // Coroutine-friendly async wrappers compatible with Motor/HERD `wr_ids` polling.
    int ReadAsync(void* local_addr,
                  uint32_t lkey,
                  uint64_t length,
                  void* remote_addr,
                  uint32_t rkey,
                  std::vector<uint64_t>* wr_ids);

    int WriteAsync(void* local_addr,
                   uint32_t lkey,
                   uint64_t length,
                   void* remote_addr,
                   uint32_t rkey,
                   std::vector<uint64_t>* wr_ids);

    int CASAsync(void* local_addr,
                 uint32_t lkey,
                 uint64_t new_val,
                 void* remote_addr,
                 uint32_t rkey,
                 std::vector<uint64_t>* wr_ids);

    int FAAAsync(void* local_addr,
                 uint32_t lkey,
                 uint64_t add_val,
                 void* remote_addr,
                 uint32_t rkey,
                 std::vector<uint64_t>* wr_ids,
                 FaaMode mode = FaaMode::kCasExactlyOnce);

    int PollCompletion(uint64_t wr_id);
    int PollCompletion(std::vector<uint64_t>* wr_ids);

private:
    struct AsyncOpState {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        int rc = 0;
    };

    bool Resolve(void* remote_addr, size_t length, RegId* reg_out, uint64_t* off_out) const;
    uint64_t SubmitAsync(std::function<int()> fn);

    Node* node_ = nullptr;
    std::shared_ptr<LogicalQueue> queue_;
    std::shared_ptr<void> async_executor_;

    std::atomic<uint64_t> next_wr_id_{1};
    std::mutex async_mu_;
    std::unordered_map<uint64_t, std::shared_ptr<AsyncOpState>> pending_async_;
};

// Drop-in C-style free functions mirroring `zrdma::z_*` signatures.
namespace zqp_compat {

inline void zQP_RPC_GetAddr(ZqpCompatQueue* qp, uint64_t* addr, uint32_t* rkey) {
    if (qp != nullptr) {
        (void)qp->GetRemoteBaseAddr(addr, rkey);
    }
}

inline int z_read(ZqpCompatQueue* qp,
                  void* local_addr,
                  uint32_t lkey,
                  uint64_t length,
                  void* remote_addr,
                  uint32_t rkey) {
    return qp ? qp->Read(local_addr, lkey, length, remote_addr, rkey) : -1;
}

inline int z_write(ZqpCompatQueue* qp,
                   void* local_addr,
                   uint32_t lkey,
                   uint64_t length,
                   void* remote_addr,
                   uint32_t rkey) {
    return qp ? qp->Write(local_addr, lkey, length, remote_addr, rkey) : -1;
}

inline int z_CAS(ZqpCompatQueue* qp,
                 void* local_addr,
                 uint32_t lkey,
                 uint64_t new_val,
                 void* remote_addr,
                 uint32_t rkey) {
    return qp ? qp->CAS(local_addr, lkey, new_val, remote_addr, rkey) : -1;
}

inline int z_FAA(ZqpCompatQueue* qp,
                 void* local_addr,
                 uint32_t lkey,
                 uint64_t add_val,
                 void* remote_addr,
                 uint32_t rkey,
                 FaaMode mode = FaaMode::kCasExactlyOnce) {
    return qp ? qp->FAA(local_addr, lkey, add_val, remote_addr, rkey, mode) : -1;
}

inline int z_FAA_blind(ZqpCompatQueue* qp,
                       void* local_addr,
                       uint32_t lkey,
                       uint64_t add_val,
                       void* remote_addr,
                       uint32_t rkey) {
    return qp ? qp->FAA(local_addr, lkey, add_val, remote_addr, rkey, FaaMode::kBlindRetransmit)
              : -1;
}

inline int z_FAA_cas(ZqpCompatQueue* qp,
                     void* local_addr,
                     uint32_t lkey,
                     uint64_t add_val,
                     void* remote_addr,
                     uint32_t rkey) {
    return qp ? qp->FAA(local_addr, lkey, add_val, remote_addr, rkey, FaaMode::kCasExactlyOnce)
              : -1;
}

inline int z_read_async(ZqpCompatQueue* qp,
                        void* local_addr,
                        uint32_t lkey,
                        uint64_t length,
                        void* remote_addr,
                        uint32_t rkey,
                        std::vector<uint64_t>* wr_ids) {
    return qp ? qp->ReadAsync(local_addr, lkey, length, remote_addr, rkey, wr_ids) : -1;
}

inline int z_write_async(ZqpCompatQueue* qp,
                         void* local_addr,
                         uint32_t lkey,
                         uint64_t length,
                         void* remote_addr,
                         uint32_t rkey,
                         std::vector<uint64_t>* wr_ids) {
    return qp ? qp->WriteAsync(local_addr, lkey, length, remote_addr, rkey, wr_ids) : -1;
}

inline int z_CAS_async(ZqpCompatQueue* qp,
                       void* local_addr,
                       uint32_t lkey,
                       uint64_t new_val,
                       void* remote_addr,
                       uint32_t rkey,
                       std::vector<uint64_t>* wr_ids) {
    return qp ? qp->CASAsync(local_addr, lkey, new_val, remote_addr, rkey, wr_ids) : -1;
}

inline int z_FAA_async(ZqpCompatQueue* qp,
                       void* local_addr,
                       uint32_t lkey,
                       uint64_t add_val,
                       void* remote_addr,
                       uint32_t rkey,
                       std::vector<uint64_t>* wr_ids,
                       FaaMode mode = FaaMode::kCasExactlyOnce) {
    return qp ? qp->FAAAsync(local_addr, lkey, add_val, remote_addr, rkey, wr_ids, mode) : -1;
}

inline int z_poll_completion(ZqpCompatQueue* qp, uint64_t wr_id) {
    return qp ? qp->PollCompletion(wr_id) : -1;
}

inline int z_poll_completion(ZqpCompatQueue* qp, std::vector<uint64_t>* wr_ids) {
    return qp ? qp->PollCompletion(wr_ids) : -1;
}

}  // namespace zqp_compat

}  // namespace core
}  // namespace raid
