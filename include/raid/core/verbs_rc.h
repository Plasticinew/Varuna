#pragma once

#include <infiniband/verbs.h>

#include <cstdint>
#include <string>

#include "raid/core/types.h"
#include "raid/status.h"

namespace raid {
namespace core {

// Pure standard libibverbs handle for one local RDMA NIC (zero rdma_cm, zero mlx5dv).
struct LocalDeviceHandle {
    LocalNicConfig config;
    NicDesc desc;
    ibv_context* ctx = nullptr;
    ibv_pd* pd = nullptr;

    bool valid() const { return ctx != nullptr && pd != nullptr; }
};

struct RcQpCreateAttrs {
    uint32_t max_send_wr = 1024;
    uint32_t max_recv_wr = 1024;
    uint32_t max_send_sge = 4;
    uint32_t max_recv_sge = 1;
    uint32_t max_inline_data = 256;
    bool sq_sig_all = false;
};

struct RcQpRtsAttrs {
    uint32_t sq_psn = 0;
    uint8_t timeout = 12;       // 4.096 us << 12 ≈ 16.7 ms per retry.
    uint8_t retry_cnt = 2;      // Absorbs cold RoCEv2 ARP resolution on link-up while failing fast (~50ms) on blackholes.
    uint8_t rnr_retry = 7;
    uint8_t max_rd_atomic = 16;
};

// Open a local RDMA device by `cfg.mlx_name` using pure ibv_get_device_list() + ibv_open_device(),
// allocate its PD, and populate initial port/GID/MTU/LID state in `out->desc`.
Status OpenLocalDevice(const LocalNicConfig& cfg, LocalDeviceHandle* out);

// Release PD and ibv_context owned by `handle`.
void CloseLocalDevice(LocalDeviceHandle* handle);

// Query live port state, MTU, LID, and RoCEv2/IB GID for a local device.
// Updates `desc_inout` (state, mtu, lid, gid_index, gid) and writes `changed_out` if state or GID changed.
Status QueryPortAndGid(ibv_context* ctx,
                       const LocalNicConfig& cfg,
                       NicDesc* desc_inout,
                       bool* changed_out = nullptr);

// Create a standard IBV_QPT_RC QP on `pd`.
Status CreateFullDuplexRcQp(ibv_pd* pd,
                            ibv_cq* send_cq,
                            ibv_cq* recv_cq,
                            const RcQpCreateAttrs& attrs,
                            ibv_qp** qp_out);

// Transition RC QP: RESET -> INIT with full bidirectional remote access flags.
Status TransitionRcQpToInit(ibv_qp* qp, uint8_t port_num, uint16_t pkey_index = 0);

// Transition RC QP: INIT -> RTR using negotiated min(local.mtu, remote.mtu).
Status TransitionRcQpToRtr(ibv_qp* qp,
                           const QpEndpointInfo& local,
                           const QpEndpointInfo& remote,
                           uint8_t max_dest_rd_atomic = 16,
                           uint8_t min_rnr_timer = 12);

// Transition RC QP: RTR -> RTS. Both peers execute INIT -> RTR -> RTS for full-duplex RDMA.
Status TransitionRcQpToRts(ibv_qp* qp, const RcQpRtsAttrs& attrs);

// Bilateral QP fencing: immediately transition QP to IBV_QPS_ERR so:
//   - Outbound in-flight WRs flush immediately with IBV_WC_WR_FLUSH_ERR (no 1.5s retry hang).
//   - Inbound late-arrival packets from the old path are dropped by hardware.
Status FenceQpToError(ibv_qp* qp);

// Pre-post 0-SGE receive WRs to catch peer IBV_WR_RDMA_WRITE_WITH_IMM completions.
Status PostImmRecvs(ibv_qp* qp, uint32_t count, uint64_t wr_id_base = 0);

// Format a 16-byte GID for human-readable logging.
std::string FormatGid(const std::array<uint8_t, 16>& gid);

}  // namespace core
}  // namespace raid
