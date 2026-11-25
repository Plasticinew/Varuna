#pragma once

#include "zQP.h"
#include "rlib/logging.hpp"

namespace zrdma {

enum ConnStatus {
    SUCC = 0,
    TIMEOUT = 1,
    WRONG_ARG = 2,
    ERR = 3,
    NOT_READY = 4,
    UNKNOWN = 5
};

constexpr struct timeval default_timeout = {0, 8000};
constexpr struct timeval no_timeout = {0, 0};  // forever

class RCQP {
    struct mr {
        uint64_t buf = 0;
        uint32_t key = 0;
    };

public:
    RCQP(raid::core::Node* node,
         raid::core::NodeId peer_id,
         uint64_t local_addr,
         uint32_t lkey) {
        raid::Status st = node->OpenQueue(peer_id, &queue_);
        if (!st.ok() || !queue_) {
            RDMA_LOG(FATAL) << "raid::core::Node::OpenQueue failed: " << st.ToString();
        }
        if (!node->GetPeerDefaultRegion(peer_id, &remote_mr_.buf, &remote_mr_.key)) {
            RDMA_LOG(FATAL) << "GetPeerDefaultRegion failed for peer_id=" << peer_id;
        }
        local_mr_.buf = local_addr;
        local_mr_.key = lkey;
        RDMA_LOG(INFO) << "RCQP (raid::core::LogicalQueue) created! qid=" << queue_->queue_id()
                       << " local_addr=" << local_mr_.buf << " remote_addr=" << remote_mr_.buf
                       << " remote_rkey=" << remote_mr_.key;
    }

    ~RCQP() = default;

    ConnStatus post_send(ibv_wr_opcode op,
                         char* local_buf,
                         uint32_t len,
                         uint64_t off,
                         int flags,
                         uint64_t wr_id = 0,
                         uint32_t imm = 0) {
        ibv_sge sge{};
        sge.addr = reinterpret_cast<uint64_t>(local_buf);
        sge.length = len;
        sge.lkey = local_mr_.key;

        ibv_send_wr sr{};
        sr.wr_id = wr_id;
        sr.opcode = op;
        sr.num_sge = 1;
        sr.next = nullptr;
        sr.sg_list = &sge;
        sr.send_flags = static_cast<unsigned int>(flags);
        sr.imm_data = imm;
        sr.wr.rdma.remote_addr = remote_mr_.buf + off;
        sr.wr.rdma.rkey = remote_mr_.key;

        ibv_send_wr* bad_sr = nullptr;
        raid::Status st = queue_->PostSendChain(&sr, &bad_sr, static_cast<int64_t>(wr_id));
        return st.ok() ? SUCC : ERR;
    }

    ConnStatus post_batch(struct ibv_send_wr* send_sr,
                          ibv_send_wr** bad_sr_addr,
                          int /*num*/ = 0) {
        raid::Status st = queue_->PostSendChain(send_sr, bad_sr_addr, -1);
        return st.ok() ? SUCC : ERR;
    }

    ConnStatus post_cas(char* local_buf,
                        uint64_t off,
                        uint64_t compare,
                        uint64_t swap,
                        int flags,
                        uint64_t wr_id = 0) {
        ibv_sge sge{};
        sge.addr = reinterpret_cast<uint64_t>(local_buf);
        sge.length = sizeof(uint64_t);
        sge.lkey = local_mr_.key;

        ibv_send_wr sr{};
        sr.wr_id = wr_id;
        sr.opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
        sr.num_sge = 1;
        sr.next = nullptr;
        sr.sg_list = &sge;
        sr.send_flags = static_cast<unsigned int>(flags);
        sr.wr.atomic.remote_addr = remote_mr_.buf + off;
        sr.wr.atomic.rkey = remote_mr_.key;
        sr.wr.atomic.compare_add = compare;
        sr.wr.atomic.swap = swap;

        ibv_send_wr* bad_sr = nullptr;
        raid::Status st = queue_->PostSendChain(&sr, &bad_sr, static_cast<int64_t>(wr_id));
        return st.ok() ? SUCC : ERR;
    }

    ConnStatus poll_till_completion(ibv_wc& wc, struct timeval /*timeout*/ = default_timeout) {
        raid::Status st = queue_->PollTillCompletion(&wc);
        return st.ok() ? SUCC : ERR;
    }

    int poll_send_completion(ibv_wc& wc) {
        return queue_->PollSendCompletion(&wc);
    }

    void discard_recovered(uint64_t wr_id) {
        queue_->DiscardRecoveredCompletion(wr_id);
    }

    mr local_mr_;
    mr remote_mr_;

private:
    std::shared_ptr<raid::core::LogicalQueue> queue_;
};

}  // namespace zrdma
