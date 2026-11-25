#include "raid/core/verbs_rc.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace raid {
namespace core {

namespace {

bool IsAllZeroGid(const ibv_gid& g) {
    for (uint8_t b : g.raw) {
        if (b != 0) {
            return false;
        }
    }
    return true;
}

bool IsIpv4MappedGid(const ibv_gid& g) {
    for (int i = 0; i < 10; ++i) {
        if (g.raw[i] != 0) {
            return false;
        }
    }
    return g.raw[10] == 0xff && g.raw[11] == 0xff;
}

bool GidMatchesIpv4(const ibv_gid& g, const std::string& ip) {
    if (!IsIpv4MappedGid(g) || ip.empty()) {
        return false;
    }
    struct in_addr addr {};
    if (::inet_pton(AF_INET, ip.c_str(), &addr) != 1) {
        return false;
    }
    return std::memcmp(g.raw + 12, &addr.s_addr, 4) == 0;
}

std::string ReadSysfsLine(const std::string& path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        return "";
    }
    std::string line;
    std::getline(ifs, line);
    return line;
}

bool IsRoceV2GidIndex(const std::string& mlx_name, uint8_t port_num, int idx) {
    std::ostringstream oss;
    oss << "/sys/class/infiniband/" << mlx_name << "/ports/"
        << static_cast<int>(port_num) << "/gid_attrs/types/" << idx;
    const std::string type = ReadSysfsLine(oss.str());
    return type.find("RoCE v2") != std::string::npos || type.find("v2") != std::string::npos;
}

bool IsEthAdminUp(const std::string& eth_name) {
    if (eth_name.empty()) {
        return true;
    }
    const std::string flags_str = ReadSysfsLine("/sys/class/net/" + eth_name + "/flags");
    if (flags_str.empty()) {
        return true;
    }
    unsigned long flags = std::strtoul(flags_str.c_str(), nullptr, 0);
    return (flags & 0x1ul /* IFF_UP */) != 0;
}

}  // namespace

std::string FormatGid(const std::array<uint8_t, 16>& gid) {
    char buf[64];
    std::snprintf(buf, sizeof(buf),
                  "%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x:%02x%02x",
                  gid[0], gid[1], gid[2], gid[3], gid[4], gid[5], gid[6], gid[7],
                  gid[8], gid[9], gid[10], gid[11], gid[12], gid[13], gid[14], gid[15]);
    return std::string(buf);
}

Status QueryPortAndGid(ibv_context* ctx,
                       const LocalNicConfig& cfg,
                       NicDesc* desc_inout,
                       bool* changed_out) {
    if (ctx == nullptr || desc_inout == nullptr) {
        return Status::InvalidArgument("QueryPortAndGid requires non-null ctx and desc");
    }

    const NicState prev_state = desc_inout->state;
    const auto prev_gid = desc_inout->gid;
    const uint8_t prev_gid_idx = desc_inout->gid_index;

    ibv_port_attr pattr{};
    if (ibv_query_port(ctx, cfg.port_num, &pattr) != 0) {
        desc_inout->state = NicState::kDown;
        if (changed_out != nullptr) {
            *changed_out = (prev_state != NicState::kDown);
        }
        return Status::TransportError("ibv_query_port failed on " + cfg.mlx_name + ": " +
                                      std::strerror(errno));
    }

    desc_inout->port_num = cfg.port_num;
    desc_inout->lid = pattr.lid;
    desc_inout->mtu = static_cast<uint8_t>(pattr.active_mtu);

    if (pattr.state != IBV_PORT_ACTIVE || !IsEthAdminUp(cfg.eth_name)) {
        desc_inout->state = NicState::kDown;
        if (changed_out != nullptr) {
            *changed_out = (prev_state != NicState::kDown);
        }
        return Status::Ok();
    }

    const int gid_tbl_len = pattr.gid_tbl_len > 0 ? std::min<int>(pattr.gid_tbl_len, 64) : 16;

    // Fast path: if previously UP with an exact IPv4 RoCEv2 GID, verify the cached index first
    // before scanning sysfs across 0..gid_tbl_len-1.
    if (prev_state == NicState::kUp && !cfg.ip.empty() && prev_gid_idx < gid_tbl_len) {
        ibv_gid cached_g{};
        if (ibv_query_gid(ctx, cfg.port_num, prev_gid_idx, &cached_g) == 0 &&
            GidMatchesIpv4(cached_g, cfg.ip) &&
            IsRoceV2GidIndex(cfg.mlx_name, cfg.port_num, prev_gid_idx)) {
            desc_inout->state = NicState::kUp;
            desc_inout->gid_index = prev_gid_idx;
            std::memcpy(desc_inout->gid.data(), cached_g.raw, 16);
            if (changed_out != nullptr) {
                *changed_out = (desc_inout->gid != prev_gid);
            }
            return Status::Ok();
        }
    }

    // GID selection priority for RoCEv2:
    //   1. RoCE v2 + IPv4-mapped matching cfg.ip
    //   2. RoCE v2 + any IPv4-mapped GID
    //   3. (Only if !require_ipv4_gid or InfiniBand link layer) RoCE v2 link-local / IB GID
    int best_exact_v2 = -1;
    ibv_gid exact_v2_gid{};

    int best_any_v4_v2 = -1;
    ibv_gid any_v4_v2_gid{};

    int best_any_v2 = -1;
    ibv_gid any_v2_gid{};

    int best_any_valid = -1;
    ibv_gid any_valid_gid{};

    for (int i = 0; i < gid_tbl_len; ++i) {
        ibv_gid g{};
        if (ibv_query_gid(ctx, cfg.port_num, i, &g) != 0 || IsAllZeroGid(g)) {
            continue;
        }
        const bool is_v2 = IsRoceV2GidIndex(cfg.mlx_name, cfg.port_num, i);
        if (best_any_valid < 0) {
            best_any_valid = i;
            any_valid_gid = g;
        }
        if (is_v2) {
            if (best_any_v2 < 0) {
                best_any_v2 = i;
                any_v2_gid = g;
            }
            if (IsIpv4MappedGid(g)) {
                if (best_any_v4_v2 < 0) {
                    best_any_v4_v2 = i;
                    any_v4_v2_gid = g;
                }
                if (GidMatchesIpv4(g, cfg.ip)) {
                    best_exact_v2 = i;
                    exact_v2_gid = g;
                    break;
                }
            }
        }
    }

    int chosen_idx = -1;
    ibv_gid chosen_gid{};

    const bool is_ethernet = (pattr.link_layer == IBV_LINK_LAYER_ETHERNET);
    if (best_exact_v2 >= 0) {
        chosen_idx = best_exact_v2;
        chosen_gid = exact_v2_gid;
    } else if (best_any_v4_v2 >= 0 && cfg.ip.empty()) {
        chosen_idx = best_any_v4_v2;
        chosen_gid = any_v4_v2_gid;
    } else if (!is_ethernet || !cfg.require_ipv4_gid) {
        if (best_any_v2 >= 0) {
            chosen_idx = best_any_v2;
            chosen_gid = any_v2_gid;
        } else if (best_any_valid >= 0) {
            chosen_idx = best_any_valid;
            chosen_gid = any_valid_gid;
        }
    }

    if (chosen_idx < 0) {
        // Port is physically UP, but required RoCEv2 IPv4 GID is absent (e.g., GID fault injected).
        desc_inout->state = NicState::kDown;
    } else {
        desc_inout->state = NicState::kUp;
        desc_inout->gid_index = static_cast<uint8_t>(chosen_idx);
        std::memcpy(desc_inout->gid.data(), chosen_gid.raw, 16);
    }

    if (changed_out != nullptr) {
        const bool state_changed = (desc_inout->state != prev_state);
        const bool gid_changed = (desc_inout->state == NicState::kUp) &&
                                 (desc_inout->gid != prev_gid ||
                                  desc_inout->gid_index != prev_gid_idx);
        *changed_out = state_changed || gid_changed;
    }
    return Status::Ok();
}

Status OpenLocalDevice(const LocalNicConfig& cfg, LocalDeviceHandle* out) {
    if (out == nullptr || cfg.mlx_name.empty()) {
        return Status::InvalidArgument("OpenLocalDevice requires non-empty mlx_name and out");
    }

    int num_devs = 0;
    ibv_device** dev_list = ibv_get_device_list(&num_devs);
    if (dev_list == nullptr || num_devs <= 0) {
        return Status::NotFound("ibv_get_device_list returned no RDMA devices");
    }

    ibv_device* found = nullptr;
    for (int i = 0; i < num_devs; ++i) {
        if (dev_list[i] != nullptr && cfg.mlx_name == ibv_get_device_name(dev_list[i])) {
            found = dev_list[i];
            break;
        }
    }

    if (found == nullptr) {
        ibv_free_device_list(dev_list);
        return Status::NotFound("RDMA device not found: " + cfg.mlx_name);
    }

    ibv_context* ctx = ibv_open_device(found);
    ibv_free_device_list(dev_list);
    if (ctx == nullptr) {
        return Status::TransportError("ibv_open_device failed for " + cfg.mlx_name + ": " +
                                      std::strerror(errno));
    }

    ibv_pd* pd = ibv_alloc_pd(ctx);
    if (pd == nullptr) {
        ibv_close_device(ctx);
        return Status::TransportError("ibv_alloc_pd failed for " + cfg.mlx_name + ": " +
                                      std::strerror(errno));
    }

    out->config = cfg;
    out->ctx = ctx;
    out->pd = pd;
    out->desc = NicDesc{};
    out->desc.nic_id = cfg.nic_id;
    out->desc.rail_id = cfg.rail_id;
    out->desc.port_num = cfg.port_num;
    out->desc.eth_name = cfg.eth_name;
    out->desc.ip = cfg.ip;
    out->desc.ctrl_port = cfg.ctrl_port;
    out->desc.epoch = 1;

    Status qst = QueryPortAndGid(ctx, cfg, &out->desc, nullptr);
    if (!qst.ok()) {
        CloseLocalDevice(out);
        return qst;
    }
    return Status::Ok();
}

void CloseLocalDevice(LocalDeviceHandle* handle) {
    if (handle == nullptr) {
        return;
    }
    if (handle->pd != nullptr) {
        ibv_dealloc_pd(handle->pd);
        handle->pd = nullptr;
    }
    if (handle->ctx != nullptr) {
        ibv_close_device(handle->ctx);
        handle->ctx = nullptr;
    }
}

Status CreateFullDuplexRcQp(ibv_pd* pd,
                            ibv_cq* send_cq,
                            ibv_cq* recv_cq,
                            const RcQpCreateAttrs& attrs,
                            ibv_qp** qp_out) {
    if (pd == nullptr || send_cq == nullptr || recv_cq == nullptr || qp_out == nullptr) {
        return Status::InvalidArgument("CreateFullDuplexRcQp requires valid pd, cqs, and qp_out");
    }

    ibv_qp_init_attr init_attr{};
    init_attr.send_cq = send_cq;
    init_attr.recv_cq = recv_cq;
    init_attr.qp_type = IBV_QPT_RC;
    init_attr.sq_sig_all = attrs.sq_sig_all ? 1 : 0;
    init_attr.cap.max_send_wr = attrs.max_send_wr;
    init_attr.cap.max_recv_wr = attrs.max_recv_wr;
    init_attr.cap.max_send_sge = attrs.max_send_sge;
    init_attr.cap.max_recv_sge = attrs.max_recv_sge;
    init_attr.cap.max_inline_data = attrs.max_inline_data;

    ibv_qp* qp = ibv_create_qp(pd, &init_attr);
    if (qp == nullptr) {
        return Status::TransportError("ibv_create_qp(RC) failed: " + std::string(std::strerror(errno)));
    }
    *qp_out = qp;
    return Status::Ok();
}

Status TransitionRcQpToInit(ibv_qp* qp, uint8_t port_num, uint16_t pkey_index) {
    if (qp == nullptr) {
        return Status::InvalidArgument("TransitionRcQpToInit requires non-null qp");
    }

    ibv_qp_attr attr{};
    attr.qp_state = IBV_QPS_INIT;
    attr.pkey_index = pkey_index;
    attr.port_num = port_num;
    attr.qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ |
                           IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_ATOMIC;

    const int mask = IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS;
    const int rc = ibv_modify_qp(qp, &attr, mask);
    if (rc != 0) {
        return Status::TransportError("ibv_modify_qp(INIT) failed: " + std::string(std::strerror(rc)));
    }
    return Status::Ok();
}

Status TransitionRcQpToRtr(ibv_qp* qp,
                           const QpEndpointInfo& local,
                           const QpEndpointInfo& remote,
                           uint8_t max_dest_rd_atomic,
                           uint8_t min_rnr_timer) {
    if (qp == nullptr) {
        return Status::InvalidArgument("TransitionRcQpToRtr requires non-null qp");
    }

    uint8_t negotiated_mtu = std::min(local.mtu, remote.mtu);
    if (negotiated_mtu < IBV_MTU_256 || negotiated_mtu > IBV_MTU_4096) {
        negotiated_mtu = IBV_MTU_1024;
    }

    ibv_qp_attr attr{};
    attr.qp_state = IBV_QPS_RTR;
    attr.path_mtu = static_cast<ibv_mtu>(negotiated_mtu);
    attr.dest_qp_num = remote.qpn;
    attr.rq_psn = remote.psn & 0xFFFFFFu;
    attr.max_dest_rd_atomic = max_dest_rd_atomic;
    attr.min_rnr_timer = min_rnr_timer;

    attr.ah_attr.is_global = 1;
    attr.ah_attr.dlid = remote.lid;
    attr.ah_attr.sl = 0;
    attr.ah_attr.src_path_bits = 0;
    attr.ah_attr.port_num = local.port_num;
    attr.ah_attr.grh.hop_limit = 64;
    attr.ah_attr.grh.sgid_index = local.gid_index;
    attr.ah_attr.grh.flow_label = 0;
    attr.ah_attr.grh.traffic_class = 0;
    std::memcpy(attr.ah_attr.grh.dgid.raw, remote.gid.data(), 16);

    const int mask = IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN |
                     IBV_QP_RQ_PSN | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER;
    const int rc = ibv_modify_qp(qp, &attr, mask);
    if (rc != 0) {
        return Status::TransportError("ibv_modify_qp(RTR) failed: " + std::string(std::strerror(rc)));
    }
    return Status::Ok();
}

Status TransitionRcQpToRts(ibv_qp* qp, const RcQpRtsAttrs& attrs) {
    if (qp == nullptr) {
        return Status::InvalidArgument("TransitionRcQpToRts requires non-null qp");
    }

    ibv_qp_attr attr{};
    attr.qp_state = IBV_QPS_RTS;
    attr.timeout = attrs.timeout;
    attr.retry_cnt = attrs.retry_cnt;
    attr.rnr_retry = attrs.rnr_retry;
    attr.sq_psn = attrs.sq_psn & 0xFFFFFFu;
    attr.max_rd_atomic = attrs.max_rd_atomic;

    const int mask = IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT |
                     IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC;
    const int rc = ibv_modify_qp(qp, &attr, mask);
    if (rc != 0) {
        return Status::TransportError("ibv_modify_qp(RTS) failed: " + std::string(std::strerror(rc)));
    }
    return Status::Ok();
}

Status FenceQpToError(ibv_qp* qp) {
    if (qp == nullptr) {
        return Status::Ok();
    }
    ibv_qp_attr attr{};
    attr.qp_state = IBV_QPS_ERR;
    const int rc = ibv_modify_qp(qp, &attr, IBV_QP_STATE);
    if (rc != 0) {
        return Status::TransportError("ibv_modify_qp(ERR) fence failed: " +
                                      std::string(std::strerror(rc)));
    }
    return Status::Ok();
}

Status PostImmRecvs(ibv_qp* qp, uint32_t count, uint64_t wr_id_base) {
    if (qp == nullptr) {
        return Status::InvalidArgument("PostImmRecvs requires non-null qp");
    }
    if (count == 0) {
        return Status::Ok();
    }
    // Chain all 0-SGE receive WRs into a single ibv_post_recv doorbell for O(1) syscall cost,
    // tagging every WR with `wr_id_base` so shared per-NIC ImmCqWorker demuxes in O(1).
    // Fast-path stack buffer avoids heap allocation on steady-state <=64 replenishment batches.
    ibv_recv_wr stack_wrs[64];
    std::vector<ibv_recv_wr> heap_wrs;
    ibv_recv_wr* wrs = stack_wrs;
    if (count > 64) {
        heap_wrs.resize(count);
        wrs = heap_wrs.data();
    }
    for (uint32_t i = 0; i < count; ++i) {
        wrs[i].wr_id = wr_id_base;
        wrs[i].sg_list = nullptr;
        wrs[i].num_sge = 0;
        wrs[i].next = (i + 1 < count) ? &wrs[i + 1] : nullptr;
    }
    ibv_recv_wr* bad_wr = nullptr;
    const int rc = ibv_post_recv(qp, &wrs[0], &bad_wr);
    if (rc != 0) {
        return Status::TransportError("ibv_post_recv batch failed: " +
                                      std::string(std::strerror(rc)));
    }
    return Status::Ok();
}

}  // namespace core
}  // namespace raid
