#include "raid/core/dc_bridge_mlx5.h"

#include <infiniband/mlx5dv.h>
#include <infiniband/verbs.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace raid {
namespace core {

namespace {

constexpr uint64_t kRaidDcAccessKey = 0x524149444443ull;  // "RAIDDC"

uint64_t SteadyUs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

uint64_t SplitMix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

ibv_mtu ClampMtu(uint8_t raw_mtu) {
    if (raw_mtu >= IBV_MTU_256 && raw_mtu <= IBV_MTU_4096) {
        return static_cast<ibv_mtu>(raw_mtu);
    }
    return IBV_MTU_1024;
}

struct DcTargetHandle {
    ibv_ah* ah = nullptr;
    uint32_t dct_num = 0;
    uint16_t lid = 0;
    uint64_t local_epoch = 0;
    uint64_t remote_epoch = 0;

    ~DcTargetHandle() {
        if (ah != nullptr) {
            ibv_destroy_ah(ah);
            ah = nullptr;
        }
    }
};

struct DciInstance {
    std::mutex mu;
    ibv_context* ctx = nullptr;
    ibv_pd* pd = nullptr;
    uint8_t port_num = 1;
    uint8_t mtu = IBV_MTU_1024;

    ibv_cq* cq = nullptr;
    ibv_qp* qp = nullptr;
    ibv_qp_ex* qp_ex = nullptr;
    mlx5dv_qp_ex* dv_qp_ex = nullptr;
    bool supports_faa = false;
    uint64_t next_wr_id = 1;

    ~DciInstance() { DestroyLocked(); }

    void DestroyLocked() {
        qp_ex = nullptr;
        dv_qp_ex = nullptr;
        if (qp != nullptr) {
            ibv_qp_attr err_attr{};
            err_attr.qp_state = IBV_QPS_ERR;
            (void)ibv_modify_qp(qp, &err_attr, IBV_QP_STATE);
            ibv_destroy_qp(qp);
            qp = nullptr;
        }
        if (cq != nullptr) {
            ibv_destroy_cq(cq);
            cq = nullptr;
        }
    }

    Status CreateOrRecreateLocked() {
        DestroyLocked();

        cq = ibv_create_cq(ctx, 512, nullptr, nullptr, 0);
        if (cq == nullptr) {
            return Status::TransportError("DCI ibv_create_cq failed: " +
                                          std::string(std::strerror(errno)));
        }

        ibv_qp_init_attr_ex init_attr{};
        init_attr.qp_type = IBV_QPT_DRIVER;
        init_attr.send_cq = cq;
        init_attr.recv_cq = cq;
        init_attr.pd = pd;
        init_attr.cap.max_send_wr = 512;
        init_attr.cap.max_send_sge = 8;
        init_attr.sq_sig_all = 0;
        init_attr.comp_mask = IBV_QP_INIT_ATTR_SEND_OPS_FLAGS | IBV_QP_INIT_ATTR_PD;
        init_attr.send_ops_flags = IBV_QP_EX_WITH_SEND | IBV_QP_EX_WITH_RDMA_READ |
                                   IBV_QP_EX_WITH_RDMA_WRITE | IBV_QP_EX_WITH_ATOMIC_CMP_AND_SWP |
                                   IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD;

        mlx5dv_qp_init_attr dv_attr{};
        dv_attr.comp_mask =
            MLX5DV_QP_INIT_ATTR_MASK_DC | MLX5DV_QP_INIT_ATTR_MASK_QP_CREATE_FLAGS;
        dv_attr.create_flags = MLX5DV_QP_CREATE_DISABLE_SCATTER_TO_CQE;
        dv_attr.dc_init_attr.dc_type = MLX5DV_DCTYPE_DCI;

        supports_faa = true;
        qp = mlx5dv_create_qp(ctx, &init_attr, &dv_attr);
        if (qp == nullptr) {
            supports_faa = false;
            init_attr.send_ops_flags &= ~static_cast<uint64_t>(IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD);
            qp = mlx5dv_create_qp(ctx, &init_attr, &dv_attr);
        }
        if (qp == nullptr) {
            const int err = errno;
            DestroyLocked();
            return Status::NotSupported("mlx5dv_create_qp(DCI) failed: " +
                                        std::string(std::strerror(err)));
        }

        ibv_qp_attr to_init{};
        to_init.qp_state = IBV_QPS_INIT;
        to_init.pkey_index = 0;
        to_init.port_num = port_num;
        int rc = ibv_modify_qp(qp, &to_init, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT);
        if (rc != 0) {
            DestroyLocked();
            return Status::TransportError("DCI modify INIT failed: " +
                                          std::string(std::strerror(rc)));
        }

        ibv_qp_attr to_rtr{};
        to_rtr.qp_state = IBV_QPS_RTR;
        to_rtr.path_mtu = ClampMtu(mtu);
        to_rtr.ah_attr.port_num = port_num;
        to_rtr.ah_attr.is_global = 1;
        rc = ibv_modify_qp(qp, &to_rtr, IBV_QP_STATE | IBV_QP_PATH_MTU | IBV_QP_AV);
        if (rc != 0) {
            DestroyLocked();
            return Status::TransportError("DCI modify RTR failed: " +
                                          std::string(std::strerror(rc)));
        }

        ibv_qp_attr to_rts{};
        to_rts.qp_state = IBV_QPS_RTS;
        to_rts.timeout = 12;  // ~16.7 ms
        to_rts.retry_cnt = 2;
        to_rts.rnr_retry = 5;
        to_rts.min_rnr_timer = 1;
        to_rts.sq_psn = 0x1145u;
        to_rts.max_rd_atomic = 16;
        rc = ibv_modify_qp(qp, &to_rts,
                           IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY |
                               IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER);
        if (rc != 0) {
            DestroyLocked();
            return Status::TransportError("DCI modify RTS failed: " +
                                          std::string(std::strerror(rc)));
        }

        qp_ex = ibv_qp_to_qp_ex(qp);
        dv_qp_ex = qp_ex ? mlx5dv_qp_ex_from_ibv_qp_ex(qp_ex) : nullptr;
        if (qp_ex == nullptr || dv_qp_ex == nullptr) {
            DestroyLocked();
            return Status::NotSupported("mlx5dv_qp_ex_from_ibv_qp_ex returned null");
        }
        return Status::Ok();
    }

    Status PollExpectedLocked(uint64_t expected_wr_id, uint32_t timeout_ms) {
        const uint64_t eff_ms = timeout_ms > 0 ? timeout_ms : 2000;
        const uint64_t deadline = SteadyUs() + eff_ms * 1000ull;
        ibv_wc wc{};
        while (SteadyUs() < deadline) {
            const int n = ibv_poll_cq(cq, 1, &wc);
            if (n > 0) {
                if (wc.status != IBV_WC_SUCCESS) {
                    const int st_code = static_cast<int>(wc.status);
                    // Self-heal DCI immediately so subsequent requests on this NIC succeed.
                    (void)CreateOrRecreateLocked();
                    return Status::TransportError("DCQP WC error status=" +
                                                  std::to_string(st_code));
                }
                if (wc.wr_id == expected_wr_id) {
                    return Status::Ok();
                }
                continue;
            }
            if (n < 0) {
                (void)CreateOrRecreateLocked();
                return Status::TransportError("DCQP ibv_poll_cq failed");
            }
        }
        (void)CreateOrRecreateLocked();
        return Status::Timeout("DCQP send CQ poll timed out");
    }
};

struct LocalDcNic {
    NicId nic_id = 0;
    ibv_context* ctx = nullptr;
    ibv_pd* pd = nullptr;
    NicDesc desc{};
    uint32_t dci_pool_size = 8;

    std::mutex dct_mu;
    ibv_cq* dct_cq = nullptr;
    ibv_srq* srq = nullptr;
    void* srq_buf = nullptr;
    ibv_mr* srq_mr = nullptr;
    ibv_qp* dct_qp = nullptr;
    uint32_t dct_num = 0;
    uint8_t dct_gid_index = 0xFF;
    uint8_t dct_mtu = 0;

    std::vector<std::unique_ptr<DciInstance>> dcis;

    ~LocalDcNic() { DestroyAll(); }

    void DestroyDctLocked() {
        dct_num = 0;
        if (dct_qp != nullptr) {
            ibv_destroy_qp(dct_qp);
            dct_qp = nullptr;
        }
        if (srq != nullptr) {
            ibv_destroy_srq(srq);
            srq = nullptr;
        }
        if (srq_mr != nullptr) {
            ibv_dereg_mr(srq_mr);
            srq_mr = nullptr;
        }
        if (srq_buf != nullptr) {
            std::free(srq_buf);
            srq_buf = nullptr;
        }
        if (dct_cq != nullptr) {
            ibv_destroy_cq(dct_cq);
            dct_cq = nullptr;
        }
    }

    Status CreateDctLocked(const NicDesc& cur_desc) {
        DestroyDctLocked();

        dct_cq = ibv_create_cq(ctx, 1024, nullptr, nullptr, 0);
        if (dct_cq == nullptr) {
            return Status::TransportError("DCT ibv_create_cq failed");
        }

        ibv_srq_init_attr srq_attr{};
        srq_attr.attr.max_wr = 1024;
        srq_attr.attr.max_sge = 1;
        srq = ibv_create_srq(pd, &srq_attr);
        if (srq == nullptr) {
            DestroyDctLocked();
            return Status::TransportError("DCT ibv_create_srq failed");
        }

        if (posix_memalign(&srq_buf, 4096, 4096) != 0 || srq_buf == nullptr) {
            DestroyDctLocked();
            return Status::Internal("posix_memalign failed for DCT SRQ credit buffer");
        }
        std::memset(srq_buf, 0, 4096);
        srq_mr = ibv_reg_mr(pd, srq_buf, 4096, IBV_ACCESS_LOCAL_WRITE);
        if (srq_mr == nullptr) {
            DestroyDctLocked();
            return Status::TransportError("DCT SRQ ibv_reg_mr failed");
        }

        // Pre-post 1024 SRQ credits (one credit per concurrent incoming DCI stream).
        ibv_sge credit_sge{reinterpret_cast<uintptr_t>(srq_buf), 64, srq_mr->lkey};
        ibv_recv_wr credit_wr{};
        credit_wr.sg_list = &credit_sge;
        credit_wr.num_sge = 1;
        for (int i = 0; i < 1024; ++i) {
            ibv_recv_wr* bad = nullptr;
            if (ibv_post_srq_recv(srq, &credit_wr, &bad) != 0) {
                break;
            }
        }

        ibv_qp_init_attr_ex init_attr{};
        init_attr.qp_type = IBV_QPT_DRIVER;
        init_attr.send_cq = dct_cq;
        init_attr.recv_cq = dct_cq;
        init_attr.pd = pd;
        init_attr.srq = srq;
        init_attr.cap.max_send_wr = 1;
        init_attr.cap.max_recv_wr = 1;
        init_attr.cap.max_send_sge = 1;
        init_attr.cap.max_recv_sge = 1;
        init_attr.comp_mask = IBV_QP_INIT_ATTR_PD;

        mlx5dv_qp_init_attr dv_attr{};
        dv_attr.comp_mask = MLX5DV_QP_INIT_ATTR_MASK_DC;
        dv_attr.dc_init_attr.dc_type = MLX5DV_DCTYPE_DCT;
        dv_attr.dc_init_attr.dct_access_key = kRaidDcAccessKey;

        dct_qp = mlx5dv_create_qp(ctx, &init_attr, &dv_attr);
        if (dct_qp == nullptr) {
            const int err = errno;
            DestroyDctLocked();
            return Status::NotSupported("mlx5dv_create_qp(DCT) failed: " +
                                        std::string(std::strerror(err)));
        }

        ibv_qp_attr to_init{};
        to_init.qp_state = IBV_QPS_INIT;
        to_init.pkey_index = 0;
        to_init.port_num = cur_desc.port_num;
        to_init.qp_access_flags = IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ |
                                  IBV_ACCESS_REMOTE_ATOMIC;
        int rc = ibv_modify_qp(
            dct_qp, &to_init,
            IBV_QP_STATE | IBV_QP_ACCESS_FLAGS | IBV_QP_PORT | IBV_QP_PKEY_INDEX);
        if (rc != 0) {
            DestroyDctLocked();
            return Status::TransportError("DCT modify INIT failed: " +
                                          std::string(std::strerror(rc)));
        }

        ibv_qp_attr to_rtr{};
        to_rtr.qp_state = IBV_QPS_RTR;
        to_rtr.path_mtu = ClampMtu(cur_desc.mtu);
        to_rtr.min_rnr_timer = 1;
        to_rtr.ah_attr.is_global = 1;
        to_rtr.ah_attr.port_num = cur_desc.port_num;
        to_rtr.ah_attr.grh.hop_limit = 64;
        to_rtr.ah_attr.grh.traffic_class = 0;
        to_rtr.ah_attr.grh.sgid_index = cur_desc.gid_index;
        rc = ibv_modify_qp(dct_qp, &to_rtr,
                           IBV_QP_STATE | IBV_QP_MIN_RNR_TIMER | IBV_QP_AV | IBV_QP_PATH_MTU);
        if (rc != 0) {
            DestroyDctLocked();
            return Status::TransportError("DCT modify RTR failed: " +
                                          std::string(std::strerror(rc)));
        }

        dct_num = dct_qp->qp_num;
        dct_gid_index = cur_desc.gid_index;
        dct_mtu = cur_desc.mtu;
        return Status::Ok();
    }

    void DestroyAll() {
        for (auto& dci : dcis) {
            if (dci) {
                std::lock_guard<std::mutex> lk(dci->mu);
                dci->DestroyLocked();
            }
        }
        dcis.clear();
        std::lock_guard<std::mutex> lk(dct_mu);
        DestroyDctLocked();
    }
};

class Mlx5DcBridgePlugin final : public DcBridgePlugin {
public:
    ~Mlx5DcBridgePlugin() override { Shutdown(); }

    const char* Name() const override { return "mlx5dv_dc_bridge"; }

    Status InitLocalNic(NicId nic_id,
                        ibv_context* ctx,
                        ibv_pd* pd,
                        const NicDesc& desc,
                        uint32_t dci_pool_size,
                        uint32_t* dct_num_out) override {
        if (ctx == nullptr || pd == nullptr) {
            return Status::InvalidArgument("InitLocalNic requires valid ctx and pd");
        }

        auto nic = std::make_unique<LocalDcNic>();
        nic->nic_id = nic_id;
        nic->ctx = ctx;
        nic->pd = pd;
        nic->desc = desc;
        nic->dci_pool_size = dci_pool_size > 0 ? dci_pool_size : 8;

        // Allocate pooled DCIs first; if mlx5dv DC is unsupported by hardware/driver,
        // CreateOrRecreateLocked returns Status::NotSupported immediately.
        nic->dcis.reserve(nic->dci_pool_size);
        for (uint32_t k = 0; k < nic->dci_pool_size; ++k) {
            auto dci = std::make_unique<DciInstance>();
            dci->ctx = ctx;
            dci->pd = pd;
            dci->port_num = desc.port_num;
            dci->mtu = desc.mtu;
            Status st = dci->CreateOrRecreateLocked();
            if (!st.ok()) {
                return st;
            }
            nic->dcis.push_back(std::move(dci));
        }

        uint32_t out_dct = 0;
        if (desc.state == NicState::kUp) {
            std::lock_guard<std::mutex> lk(nic->dct_mu);
            Status st = nic->CreateDctLocked(desc);
            if (!st.ok()) {
                return st;
            }
            out_dct = nic->dct_num;
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            if (local_nics_.size() <= nic_id) {
                local_nics_.resize(static_cast<size_t>(nic_id) + 1);
            }
            local_nics_[nic_id] = std::move(nic);
        }

        if (dct_num_out != nullptr) {
            *dct_num_out = out_dct;
        }
        return Status::Ok();
    }

    Status RefreshLocalNic(NicId nic_id,
                           const NicDesc& fresh_desc,
                           uint32_t* dct_num_out) override {
        LocalDcNic* nic = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (nic_id < local_nics_.size()) {
                nic = local_nics_[nic_id].get();
            }
        }
        if (nic == nullptr) {
            return Status::NotFound("LocalDcNic not initialized");
        }
        if (fresh_desc.state != NicState::kUp) {
            if (dct_num_out != nullptr) *dct_num_out = 0;
            return Status::Ok();
        }

        // Refresh DCT if missing, GID/MTU changed, or QP exited RTR.
        {
            std::lock_guard<std::mutex> lk(nic->dct_mu);
            nic->desc = fresh_desc;
            bool need_recreate = (nic->dct_qp == nullptr || nic->dct_num == 0 ||
                                  nic->dct_gid_index != fresh_desc.gid_index ||
                                  nic->dct_mtu != fresh_desc.mtu);
            if (!need_recreate && nic->dct_qp != nullptr) {
                ibv_qp_attr qattr{};
                ibv_qp_init_attr qinit{};
                if (ibv_query_qp(nic->dct_qp, &qattr, IBV_QP_STATE, &qinit) != 0 ||
                    qattr.qp_state != IBV_QPS_RTR) {
                    need_recreate = true;
                }
            }
            if (need_recreate) {
                Status st = nic->CreateDctLocked(fresh_desc);
                if (!st.ok()) {
                    return st;
                }
            }
            if (dct_num_out != nullptr) {
                *dct_num_out = nic->dct_num;
            }
        }

        // Refresh DCIs on this NIC so any DCI that errored during link-down returns to RTS.
        for (auto& dci : nic->dcis) {
            if (!dci) continue;
            std::lock_guard<std::mutex> dlk(dci->mu);
            dci->port_num = fresh_desc.port_num;
            dci->mtu = fresh_desc.mtu;
            ibv_qp_attr qattr{};
            ibv_qp_init_attr qinit{};
            if (dci->qp == nullptr ||
                ibv_query_qp(dci->qp, &qattr, IBV_QP_STATE, &qinit) != 0 ||
                qattr.qp_state != IBV_QPS_RTS) {
                (void)dci->CreateOrRecreateLocked();
            }
        }
        return Status::Ok();
    }

    void SyncPeerPaths(NodeId peer_id,
                       const std::vector<NicDesc>& local_nics,
                       const std::vector<NicDesc>& remote_nics,
                       const PathAllowFn& allow_path) override {
        std::lock_guard<std::mutex> lock(mu_);
        auto& mat = peer_targets_[peer_id];
        if (mat.size() < local_nics.size()) {
            mat.resize(local_nics.size());
        }

        for (size_t i = 0; i < local_nics.size(); ++i) {
            if (mat[i].size() < remote_nics.size()) {
                mat[i].resize(remote_nics.size());
            }
            if (i >= local_nics_.size() || !local_nics_[i]) {
                continue;
            }
            ibv_pd* pd = local_nics_[i]->pd;
            const auto& ldesc = local_nics[i];

            for (size_t j = 0; j < remote_nics.size(); ++j) {
                const auto& rdesc = remote_nics[j];
                const bool allowed = !allow_path || allow_path(ldesc, rdesc);
                if (ldesc.state != NicState::kUp || rdesc.state != NicState::kUp ||
                    rdesc.dct_num == 0 || !allowed) {
                    mat[i][j].reset();
                    continue;
                }
                // Eagerly pre-create same-rail AHs (zero ARP stall risk on isolated multi-rail
                // switches); preserve already-resolved cross-rail AHs when epochs match, while
                // deferring cold cross-rail AH creation to `EnsureUsablePath` on asymmetric faults.
                if (ldesc.rail_id != rdesc.rail_id) {
                    const auto& existing = mat[i][j];
                    if (!(existing && existing->ah != nullptr &&
                          existing->dct_num == rdesc.dct_num &&
                          existing->local_epoch == ldesc.epoch &&
                          existing->remote_epoch == rdesc.epoch)) {
                        mat[i][j].reset();
                    }
                    continue;
                }

                const auto& cur = mat[i][j];
                if (cur && cur->ah != nullptr && cur->dct_num == rdesc.dct_num &&
                    cur->local_epoch == ldesc.epoch && cur->remote_epoch == rdesc.epoch) {
                    continue;
                }

                ibv_ah_attr ah_attr{};
                ah_attr.is_global = 1;
                ah_attr.dlid = rdesc.lid;
                ah_attr.sl = 0;
                ah_attr.src_path_bits = 0;
                ah_attr.port_num = ldesc.port_num;
                ah_attr.grh.hop_limit = 64;
                ah_attr.grh.sgid_index = ldesc.gid_index;
                ah_attr.grh.flow_label = 0;
                ah_attr.grh.traffic_class = 0;
                std::memcpy(ah_attr.grh.dgid.raw, rdesc.gid.data(), 16);

                ibv_ah* new_ah = ibv_create_ah(pd, &ah_attr);
                if (new_ah == nullptr) {
                    mat[i][j].reset();
                    continue;
                }

                auto handle = std::make_shared<DcTargetHandle>();
                handle->ah = new_ah;
                handle->dct_num = rdesc.dct_num;
                handle->lid = rdesc.lid;
                handle->local_epoch = ldesc.epoch;
                handle->remote_epoch = rdesc.epoch;
                mat[i][j] = std::move(handle);
            }
        }
    }

    bool EnsureUsablePath(NodeId peer_id,
                          PathId path,
                          const NicDesc& ldesc,
                          const NicDesc& rdesc) override {
        if (!path.valid() || ldesc.state != NicState::kUp || rdesc.state != NicState::kUp ||
            rdesc.dct_num == 0) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        const size_t li = static_cast<size_t>(path.local_nic);
        const size_t rj = static_cast<size_t>(path.remote_nic);
        if (li >= local_nics_.size() || !local_nics_[li]) {
            return false;
        }
        auto& mat = peer_targets_[peer_id];
        if (mat.size() <= li) {
            mat.resize(li + 1);
        }
        if (mat[li].size() <= rj) {
            mat[li].resize(rj + 1);
        }
        const auto& cur = mat[li][rj];
        if (cur && cur->ah != nullptr && cur->dct_num == rdesc.dct_num &&
            cur->local_epoch == ldesc.epoch && cur->remote_epoch == rdesc.epoch) {
            return true;
        }

        ibv_ah_attr ah_attr{};
        ah_attr.is_global = 1;
        ah_attr.dlid = rdesc.lid;
        ah_attr.sl = 0;
        ah_attr.src_path_bits = 0;
        ah_attr.port_num = ldesc.port_num;
        ah_attr.grh.hop_limit = 64;
        ah_attr.grh.sgid_index = ldesc.gid_index;
        ah_attr.grh.flow_label = 0;
        ah_attr.grh.traffic_class = 0;
        std::memcpy(ah_attr.grh.dgid.raw, rdesc.gid.data(), 16);

        ibv_ah* new_ah = ibv_create_ah(local_nics_[li]->pd, &ah_attr);
        if (new_ah == nullptr) {
            mat[li][rj].reset();
            return false;
        }
        auto handle = std::make_shared<DcTargetHandle>();
        handle->ah = new_ah;
        handle->dct_num = rdesc.dct_num;
        handle->lid = rdesc.lid;
        handle->local_epoch = ldesc.epoch;
        handle->remote_epoch = rdesc.epoch;
        mat[li][rj] = std::move(handle);
        return true;
    }

    bool HasUsablePath(NodeId peer_id, PathId path) const override {
        if (!path.valid()) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        auto it = peer_targets_.find(peer_id);
        if (it == peer_targets_.end()) {
            return false;
        }
        const auto& mat = it->second;
        const size_t li = static_cast<size_t>(path.local_nic);
        const size_t rj = static_cast<size_t>(path.remote_nic);
        if (li >= mat.size() || rj >= mat[li].size()) {
            return false;
        }
        const auto& t = mat[li][rj];
        return t != nullptr && t->ah != nullptr && t->dct_num != 0;
    }

    Status Read(NodeId peer_id,
                PathId path,
                uint64_t flow_key,
                void* local_addr,
                uint32_t lkey,
                uint64_t remote_addr,
                uint32_t rkey,
                uint32_t length,
                uint32_t timeout_ms) override {
        DciInstance* dci = nullptr;
        std::shared_ptr<DcTargetHandle> target;
        Status lst = LookupDciAndTarget(peer_id, path, flow_key, &dci, &target);
        if (!lst.ok()) {
            return lst;
        }

        std::lock_guard<std::mutex> dlk(dci->mu);
        if (dci->qp_ex == nullptr || dci->dv_qp_ex == nullptr) {
            Status rst = dci->CreateOrRecreateLocked();
            if (!rst.ok()) return rst;
        }

        const uint64_t wr_id = dci->next_wr_id++;
        ibv_wr_start(dci->qp_ex);
        dci->qp_ex->wr_id = wr_id;
        dci->qp_ex->wr_flags = IBV_SEND_SIGNALED;
        ibv_wr_rdma_read(dci->qp_ex, rkey, remote_addr);
        ibv_wr_set_sge(dci->qp_ex, lkey, reinterpret_cast<uintptr_t>(local_addr), length);
        mlx5dv_wr_set_dc_addr(dci->dv_qp_ex, target->ah, target->dct_num, kRaidDcAccessKey);
        const int rc = ibv_wr_complete(dci->qp_ex);
        if (rc != 0) {
            (void)dci->CreateOrRecreateLocked();
            return Status::TransportError("DCQP Read ibv_wr_complete failed: " +
                                          std::string(std::strerror(rc)));
        }
        return dci->PollExpectedLocked(wr_id, timeout_ms);
    }

    Status Write(NodeId peer_id,
                 PathId path,
                 uint64_t flow_key,
                 const void* local_addr,
                 uint32_t lkey,
                 uint64_t remote_addr,
                 uint32_t rkey,
                 uint32_t length,
                 const void* log_slot_local_addr,
                 uint32_t log_slot_lkey,
                 uint64_t remote_log_slot_addr,
                 uint32_t remote_log_rkey,
                 uint32_t timeout_ms) override {
        DciInstance* dci = nullptr;
        std::shared_ptr<DcTargetHandle> target;
        Status lst = LookupDciAndTarget(peer_id, path, flow_key, &dci, &target);
        if (!lst.ok()) {
            return lst;
        }

        const bool with_log = (log_slot_local_addr != nullptr && remote_log_slot_addr != 0 &&
                               remote_log_rkey != 0);

        std::lock_guard<std::mutex> dlk(dci->mu);
        if (dci->qp_ex == nullptr || dci->dv_qp_ex == nullptr) {
            Status rst = dci->CreateOrRecreateLocked();
            if (!rst.ok()) return rst;
        }

        const uint64_t wr_id = dci->next_wr_id++;
        ibv_wr_start(dci->qp_ex);

        // WQE 1: Payload RDMA WRITE (unsignaled if chained with completion log WQE).
        dci->qp_ex->wr_id = with_log ? 0 : wr_id;
        dci->qp_ex->wr_flags = with_log ? 0 : IBV_SEND_SIGNALED;
        ibv_wr_rdma_write(dci->qp_ex, rkey, remote_addr);
        ibv_wr_set_sge(dci->qp_ex, lkey, reinterpret_cast<uintptr_t>(local_addr), length);
        mlx5dv_wr_set_dc_addr(dci->dv_qp_ex, target->ah, target->dct_num, kRaidDcAccessKey);

        // WQE 2 (optional): Ordered 16B CompletionLogSlot RDMA WRITE on the same DCI burst!
        if (with_log) {
            dci->qp_ex->wr_id = wr_id;
            dci->qp_ex->wr_flags = IBV_SEND_SIGNALED;
            ibv_wr_rdma_write(dci->qp_ex, remote_log_rkey, remote_log_slot_addr);
            ibv_wr_set_sge(dci->qp_ex, log_slot_lkey,
                           reinterpret_cast<uintptr_t>(log_slot_local_addr), 16);
            mlx5dv_wr_set_dc_addr(dci->dv_qp_ex, target->ah, target->dct_num, kRaidDcAccessKey);
        }

        const int rc = ibv_wr_complete(dci->qp_ex);
        if (rc != 0) {
            (void)dci->CreateOrRecreateLocked();
            return Status::TransportError("DCQP Write ibv_wr_complete failed: " +
                                          std::string(std::strerror(rc)));
        }
        return dci->PollExpectedLocked(wr_id, timeout_ms);
    }

    Status CompareAndSwap(NodeId peer_id,
                          PathId path,
                          uint64_t flow_key,
                          void* result_local_addr,
                          uint32_t result_lkey,
                          uint64_t remote_addr,
                          uint32_t rkey,
                          uint64_t expected,
                          uint64_t swap_val,
                          uint64_t* observed_old_out,
                          uint32_t timeout_ms) override {
        DciInstance* dci = nullptr;
        std::shared_ptr<DcTargetHandle> target;
        Status lst = LookupDciAndTarget(peer_id, path, flow_key, &dci, &target);
        if (!lst.ok()) {
            return lst;
        }

        std::lock_guard<std::mutex> dlk(dci->mu);
        if (dci->qp_ex == nullptr || dci->dv_qp_ex == nullptr) {
            Status rst = dci->CreateOrRecreateLocked();
            if (!rst.ok()) return rst;
        }

        auto* res_u64 = static_cast<uint64_t*>(result_local_addr);
        *res_u64 = 0;

        const uint64_t wr_id = dci->next_wr_id++;
        ibv_wr_start(dci->qp_ex);
        dci->qp_ex->wr_id = wr_id;
        dci->qp_ex->wr_flags = IBV_SEND_SIGNALED;
        ibv_wr_atomic_cmp_swp(dci->qp_ex, rkey, remote_addr, expected, swap_val);
        ibv_wr_set_sge(dci->qp_ex, result_lkey, reinterpret_cast<uintptr_t>(res_u64),
                       sizeof(uint64_t));
        mlx5dv_wr_set_dc_addr(dci->dv_qp_ex, target->ah, target->dct_num, kRaidDcAccessKey);
        const int rc = ibv_wr_complete(dci->qp_ex);
        if (rc != 0) {
            (void)dci->CreateOrRecreateLocked();
            return Status::TransportError("DCQP CAS ibv_wr_complete failed: " +
                                          std::string(std::strerror(rc)));
        }

        Status pst = dci->PollExpectedLocked(wr_id, timeout_ms);
        if (!pst.ok()) {
            return pst;
        }
        if (observed_old_out != nullptr) {
            *observed_old_out = *res_u64;
        }
        return Status::Ok();
    }

    Status FetchAndAdd(NodeId peer_id,
                       PathId path,
                       uint64_t flow_key,
                       void* result_local_addr,
                       uint32_t result_lkey,
                       uint64_t remote_addr,
                       uint32_t rkey,
                       uint64_t add_val,
                       uint64_t* observed_old_out,
                       uint32_t timeout_ms) override {
        DciInstance* dci = nullptr;
        std::shared_ptr<DcTargetHandle> target;
        Status lst = LookupDciAndTarget(peer_id, path, flow_key, &dci, &target);
        if (!lst.ok()) {
            return lst;
        }

        std::lock_guard<std::mutex> dlk(dci->mu);
        if (dci->qp_ex == nullptr || dci->dv_qp_ex == nullptr) {
            Status rst = dci->CreateOrRecreateLocked();
            if (!rst.ok()) return rst;
        }
        if (!dci->supports_faa) {
            return Status::NotSupported("DCI hardware does not support IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD");
        }

        auto* res_u64 = static_cast<uint64_t*>(result_local_addr);
        *res_u64 = 0;

        const uint64_t wr_id = dci->next_wr_id++;
        ibv_wr_start(dci->qp_ex);
        dci->qp_ex->wr_id = wr_id;
        dci->qp_ex->wr_flags = IBV_SEND_SIGNALED;
        ibv_wr_atomic_fetch_add(dci->qp_ex, rkey, remote_addr, add_val);
        ibv_wr_set_sge(dci->qp_ex, result_lkey, reinterpret_cast<uintptr_t>(res_u64),
                       sizeof(uint64_t));
        mlx5dv_wr_set_dc_addr(dci->dv_qp_ex, target->ah, target->dct_num, kRaidDcAccessKey);
        const int rc = ibv_wr_complete(dci->qp_ex);
        if (rc != 0) {
            (void)dci->CreateOrRecreateLocked();
            return Status::TransportError("DCQP FAA ibv_wr_complete failed: " +
                                          std::string(std::strerror(rc)));
        }

        Status pst = dci->PollExpectedLocked(wr_id, timeout_ms);
        if (!pst.ok()) {
            return pst;
        }
        if (observed_old_out != nullptr) {
            *observed_old_out = *res_u64;
        }
        return Status::Ok();
    }

    void Shutdown() override {
        std::vector<std::unique_ptr<LocalDcNic>> nics_to_free;
        std::unordered_map<NodeId, std::vector<std::vector<std::shared_ptr<DcTargetHandle>>>>
            targets_to_free;
        {
            std::lock_guard<std::mutex> lock(mu_);
            targets_to_free.swap(peer_targets_);
            nics_to_free.swap(local_nics_);
        }
        // Destroy all ibv_ah handles BEFORE destroying local DCIs/DCTs (libibverbs PD order).
        targets_to_free.clear();
        for (auto& nic : nics_to_free) {
            if (nic) {
                nic->DestroyAll();
            }
        }
        nics_to_free.clear();
    }

private:
    Status LookupDciAndTarget(NodeId peer_id,
                              PathId path,
                              uint64_t flow_key,
                              DciInstance** dci_out,
                              std::shared_ptr<DcTargetHandle>* target_out) {
        if (!path.valid()) {
            return Status::InvalidArgument("Invalid PathId for DCQP");
        }
        std::lock_guard<std::mutex> lock(mu_);
        const size_t li = static_cast<size_t>(path.local_nic);
        const size_t rj = static_cast<size_t>(path.remote_nic);
        if (li >= local_nics_.size() || !local_nics_[li] || local_nics_[li]->dcis.empty()) {
            return Status::NotConnected("Local DCQP NIC is not initialized");
        }
        auto it = peer_targets_.find(peer_id);
        if (it == peer_targets_.end() || li >= it->second.size() || rj >= it->second[li].size() ||
            !it->second[li][rj] || it->second[li][rj]->ah == nullptr) {
            return Status::NotConnected("DCQP target AH not available for path");
        }

        auto& pool = local_nics_[li]->dcis;
        const size_t idx = static_cast<size_t>(SplitMix64(flow_key) % pool.size());
        *dci_out = pool[idx].get();
        *target_out = it->second[li][rj];
        return Status::Ok();
    }

    mutable std::mutex mu_;
    std::vector<std::unique_ptr<LocalDcNic>> local_nics_;
    std::unordered_map<NodeId, std::vector<std::vector<std::shared_ptr<DcTargetHandle>>>>
        peer_targets_;
};

}  // namespace

std::shared_ptr<DcBridgePlugin> CreateMlx5DcBridgePlugin() {
    return std::make_shared<Mlx5DcBridgePlugin>();
}

void EnableMlx5DcBridgePlugin() {
    RegisterDcBridgePluginFactory(&CreateMlx5DcBridgePlugin);
}

}  // namespace core
}  // namespace raid
