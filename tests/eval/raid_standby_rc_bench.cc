// Pre-Created Hot-Standby RC QPs (2x / 4x / 8x) vs. R-AID Adaptive DCQP (1x) Benchmark
//
// Strictly binds all RDMA and OOB TCP traffic to 10.10.1.0/24 experimental NICs
// (`ens1f0`/`mlx5_2` and `ens1f1`/`mlx5_3`). Never touches management NICs.
//
// Modes:
//   server <ip0> <oob_port> <ip1>
//   client <srv_ip0> <oob_port> <cli_ip0> <cli_ip1> <csv_out>
//   asym_server <dc_mode:disabled|auto|standby2x> <ip0> <port0> <ip1> <port1> <duration_ms>
//   asym_client <dc_mode:disabled|auto|standby2x> <ip0> <port0> <ip1> <port1> <srv_ip0> <srv_port0> <qps> <duration_ms>

#include <arpa/inet.h>
#include <infiniband/verbs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

#include "raid/core/dc_bridge.h"
#include "raid/core/dc_bridge_mlx5.h"
#include "raid/core/node.h"
#include "raid/core/verbs_rc.h"
#include "raid/raid.h"

namespace {

using Clock = std::chrono::steady_clock;

uint64_t NowUs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            Clock::now().time_since_epoch())
            .count());
}

void EnforceExpIp(const std::string& ip) {
    if (ip.rfind("128.110.", 0) == 0 ||
        (ip.rfind("10.10.1.", 0) != 0 && ip != "127.0.0.1")) {
        std::fprintf(stderr, "FATAL: non-experimental IP '%s'\n", ip.c_str());
        std::exit(2);
    }
}

struct ProcMemInfo {
    double vmpin_mib = 0.0;
    double vmrss_mib = 0.0;
};

ProcMemInfo ReadProcMem() {
    ProcMemInfo info{};
    std::ifstream f("/proc/self/status");
    std::string line;
    while (std::getline(f, line)) {
        long kb = 0;
        if (std::sscanf(line.c_str(), "VmPin: %ld kB", &kb) == 1) {
            info.vmpin_mib = static_cast<double>(kb) / 1024.0;
        } else if (std::sscanf(line.c_str(), "VmRSS: %ld kB", &kb) == 1) {
            info.vmrss_mib = static_cast<double>(kb) / 1024.0;
        }
    }
    return info;
}

bool WriteFull(int fd, const void* buf, size_t len) {
    const auto* p = static_cast<const uint8_t*>(buf);
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::send(fd, p + off, len - off, MSG_NOSIGNAL);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool ReadFull(int fd, void* buf, size_t len) {
    auto* p = static_cast<uint8_t*>(buf);
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::recv(fd, p + off, len - off, 0);
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

struct WireQpInfo {
    uint8_t nic_idx;
    uint8_t port_num;
    uint8_t mtu;
    uint8_t gid_index;
    uint16_t lid;
    uint16_t reserved;
    uint32_t qpn;
    uint32_t psn;
    uint8_t gid[16];
};

struct WireBatchHeader {
    uint32_t cmd;          // 1 = setup_case, 2 = teardown_case, 9 = quit
    uint32_t logical_qps;  // N
    uint32_t multiplier;   // M (1 for raid_dc, 2/4/8 for standby RC)
    uint32_t use_dc;       // 1 if DcBridge initialized alongside 1x RC
};

struct WireServerHello {
    uint64_t mr_addr[2];
    uint32_t mr_rkey[2];
    uint32_t dct_num[2];
    WireQpInfo nic_ep[2];
};

struct WireMemReply {
    double vmpin_delta_mib;
    double vmrss_delta_mib;
};

raid::core::QpEndpointInfo FromWire(const WireQpInfo& w) {
    raid::core::QpEndpointInfo ep{};
    ep.qpn = w.qpn;
    ep.psn = w.psn;
    ep.port_num = w.port_num;
    ep.mtu = w.mtu;
    ep.lid = w.lid;
    ep.gid_index = w.gid_index;
    std::memcpy(ep.gid.data(), w.gid, 16);
    return ep;
}

WireQpInfo ToWire(uint8_t nic_idx, const raid::core::NicDesc& d, uint32_t qpn, uint32_t psn) {
    WireQpInfo w{};
    w.nic_idx = nic_idx;
    w.port_num = d.port_num;
    w.mtu = d.mtu;
    w.gid_index = d.gid_index;
    w.lid = d.lid;
    w.qpn = qpn;
    w.psn = psn;
    std::memcpy(w.gid, d.gid.data(), 16);
    return w;
}

struct QpGroup {
    std::vector<ibv_cq*> cqs;
    std::vector<ibv_qp*> qps;
    std::vector<uint8_t> local_nic_of_qp;
    std::vector<uint8_t> remote_nic_of_qp;
    std::shared_ptr<raid::core::DcBridgePlugin> dc;

    void Destroy() {
        for (ibv_qp* qp : qps) {
            if (qp) ibv_destroy_qp(qp);
        }
        qps.clear();
        for (ibv_cq* cq : cqs) {
            if (cq) ibv_destroy_cq(cq);
        }
        cqs.clear();
        local_nic_of_qp.clear();
        remote_nic_of_qp.clear();
        dc.reset();
    }
    ~QpGroup() { Destroy(); }
};

constexpr size_t kBufSize = 4ULL * 1024ULL * 1024ULL;
constexpr int kNumCqShardsPerNic = 4;

int RunScaleServer(const std::string& ip0, uint16_t oob_port, const std::string& ip1) {
    EnforceExpIp(ip0);
    EnforceExpIp(ip1);

    raid::core::LocalNicConfig ncfg[2] = {
        {0, 0, "mlx5_2", "ens1f0", ip0, 18900, 1, true},
        {1, 1, "mlx5_3", "ens1f1", ip1, 18901, 1, true},
    };
    raid::core::LocalDeviceHandle dev[2];
    for (int i = 0; i < 2; ++i) {
        dev[i].desc.nic_id = static_cast<uint16_t>(i);
        dev[i].desc.rail_id = static_cast<uint16_t>(i);
        auto st = raid::core::OpenLocalDevice(ncfg[i], &dev[i]);
        if (!st.ok()) {
            std::fprintf(stderr, "OpenLocalDevice[%d] failed: %s\n", i, st.ToString().c_str());
            return 1;
        }
    }

    void* buf = nullptr;
    if (posix_memalign(&buf, 4096, kBufSize) != 0) return 1;
    std::memset(buf, 0x33, kBufSize);
    ibv_mr* mr[2] = {nullptr, nullptr};
    const int mr_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ |
                         IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_ATOMIC;
    for (int i = 0; i < 2; ++i) {
        mr[i] = ibv_reg_mr(dev[i].pd, buf, kBufSize, mr_flags);
        if (!mr[i]) return 1;
    }

    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(oob_port);
    ::inet_pton(AF_INET, ip0.c_str(), &addr.sin_addr);
    if (::bind(lfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(lfd, 4) != 0) {
        std::perror("server bind/listen");
        return 1;
    }
    std::printf("STANDBY_SERVER_READY %s:%u\n", ip0.c_str(), oob_port);
    std::fflush(stdout);

    int cfd = ::accept(lfd, nullptr, nullptr);
    if (cfd < 0) return 1;
    ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    WireServerHello hello{};
    for (int i = 0; i < 2; ++i) {
        hello.mr_addr[i] = reinterpret_cast<uint64_t>(buf);
        hello.mr_rkey[i] = mr[i]->rkey;
        hello.nic_ep[i] = ToWire(static_cast<uint8_t>(i), dev[i].desc, 0, 0);
    }
    if (!WriteFull(cfd, &hello, sizeof(hello))) return 1;

    QpGroup active_group;
    ProcMemInfo base_mem = ReadProcMem();

    while (true) {
        WireBatchHeader hdr{};
        if (!ReadFull(cfd, &hdr, sizeof(hdr))) break;
        if (hdr.cmd == 9) break;
        if (hdr.cmd == 2) {
            active_group.Destroy();
            uint32_t ack = 1;
            if (!WriteFull(cfd, &ack, sizeof(ack))) break;
            continue;
        }
        if (hdr.cmd != 1 && hdr.cmd != 3) break;

        active_group.Destroy();
        base_mem = ReadProcMem();

        const size_t total_qps = static_cast<size_t>(hdr.logical_qps) * hdr.multiplier;
        std::vector<WireQpInfo> cli_qps(total_qps);
        if (!ReadFull(cfd, cli_qps.data(), total_qps * sizeof(WireQpInfo))) break;

        uint32_t dct_nums[2] = {0, 0};
        if (hdr.use_dc) {
            active_group.dc = raid::core::CreateMlx5DcBridgePlugin();
            for (int i = 0; i < 2; ++i) {
                auto st = active_group.dc->InitLocalNic(
                    static_cast<uint16_t>(i), dev[i].ctx, dev[i].pd, dev[i].desc, 8, &dct_nums[i]);
                if (!st.ok()) {
                    std::fprintf(stderr, "srv dc InitLocalNic failed: %s\n", st.ToString().c_str());
                    return 1;
                }
            }
        }

        // Create sharded CQs per NIC (sized cleanly to support large QP fan-in).
        for (int n = 0; n < 2; ++n) {
            for (int s = 0; s < kNumCqShardsPerNic; ++s) {
                ibv_cq* cq = ibv_create_cq(dev[n].ctx, 8192, nullptr, nullptr, 0);
                if (!cq) return 1;
                active_group.cqs.push_back(cq);
            }
        }

        raid::core::RcQpCreateAttrs cattrs{};
        cattrs.max_send_wr = 256;
        cattrs.max_recv_wr = 256;
        cattrs.max_inline_data = 64;

        raid::core::RcQpRtsAttrs rattrs{};
        rattrs.timeout = 14;
        rattrs.retry_cnt = 3;

        std::vector<WireQpInfo> srv_qps(total_qps);
        active_group.qps.resize(total_qps, nullptr);

        for (size_t i = 0; i < total_qps; ++i) {
            // hdr.cmd == 1: multi-rail standby QPs (even rep on Rail 0, odd rep on Rail 1)
            // hdr.cmd == 3: single-HCA (mlx5_2 -> mlx5_2) pure QPC SRAM working-set sweep!
            const size_t rep = i / hdr.logical_qps;
            const uint8_t srv_nic = (hdr.cmd == 3) ? 0 : static_cast<uint8_t>(rep % 2);
            ibv_cq* cq = active_group.cqs[srv_nic * kNumCqShardsPerNic + (i % kNumCqShardsPerNic)];
            ibv_qp* qp = nullptr;
            auto st = raid::core::CreateFullDuplexRcQp(dev[srv_nic].pd, cq, cq, cattrs, &qp);
            if (!st.ok()) {
                std::fprintf(stderr, "srv CreateFullDuplexRcQp[%zu] failed: %s\n", i, st.ToString().c_str());
                return 1;
            }
            active_group.qps[i] = qp;
            st = raid::core::TransitionRcQpToInit(qp, dev[srv_nic].desc.port_num);
            if (!st.ok()) return 1;

            const uint32_t psn = static_cast<uint32_t>((0x2000u + i * 17u) & 0xFFFFFFu);
            srv_qps[i] = ToWire(srv_nic, dev[srv_nic].desc, qp->qp_num, psn);
            auto local_ep = FromWire(srv_qps[i]);
            auto remote_ep = FromWire(cli_qps[i]);
            st = raid::core::TransitionRcQpToRtr(qp, local_ep, remote_ep);
            if (!st.ok()) {
                std::fprintf(stderr, "srv RTR[%zu] failed: %s\n", i, st.ToString().c_str());
                return 1;
            }
            rattrs.sq_psn = psn;
            st = raid::core::TransitionRcQpToRts(qp, rattrs);
            if (!st.ok()) return 1;
        }

        ProcMemInfo after_mem = ReadProcMem();
        WireMemReply mrep{};
        mrep.vmpin_delta_mib = std::max(0.0, after_mem.vmpin_mib - base_mem.vmpin_mib);
        mrep.vmrss_delta_mib = std::max(0.0, after_mem.vmrss_mib - base_mem.vmrss_mib);

        if (!WriteFull(cfd, dct_nums, sizeof(dct_nums))) break;
        if (!WriteFull(cfd, srv_qps.data(), total_qps * sizeof(WireQpInfo))) break;
        if (!WriteFull(cfd, &mrep, sizeof(mrep))) break;
    }

    active_group.Destroy();
    ::close(cfd);
    ::close(lfd);
    for (int i = 0; i < 2; ++i) {
        if (mr[i]) ibv_dereg_mr(mr[i]);
        raid::core::CloseLocalDevice(&dev[i]);
    }
    free(buf);
    return 0;
}

double MeasureWriteMops(const QpGroup& grp,
                        const std::vector<size_t>& qp_indices,
                        const uint64_t srv_mr_addr[2],
                        const uint32_t srv_mr_rkey[2],
                        void* local_buf,
                        const uint32_t local_lkey[2],
                        uint64_t duration_us) {
    const size_t kQCount = qp_indices.size();
    if (kQCount == 0) return 0.0;

    alignas(64) uint8_t payload[64];
    std::memset(payload, 0xAB, sizeof(payload));
    std::memcpy(local_buf, payload, sizeof(payload));

    // Partition QPs by CQ shard (`qidx % kNumCqShardsPerNic`) across 4 concurrent worker threads
    // posting 4-WR chains so ConnectX-5's WQE/QPC engine is genuinely saturated (~15-20 Mops/s)!
    std::vector<size_t> shard_qps[kNumCqShardsPerNic];
    for (size_t qidx : qp_indices) {
        shard_qps[qidx % kNumCqShardsPerNic].push_back(qidx);
    }

    std::atomic<uint64_t> total_ops{0};
    std::atomic<bool> start_flag{false};

    auto worker_fn = [&](int s) {
        const auto& my_qps = shard_qps[s];
        const size_t m = my_qps.size();
        if (m == 0) return;
        const uint8_t nic0 = grp.local_nic_of_qp[my_qps[0]];
        ibv_cq* cq = grp.cqs[nic0 * kNumCqShardsPerNic + s];
        std::vector<uint32_t> unsig(m, 0);
        constexpr uint32_t kBatch = 4;
        constexpr uint32_t kSigEvery = 32;
        ibv_wc wcs[64];

        auto post_chain_on_slot = [&](size_t local_i, uint64_t seq) -> bool {
            const size_t qidx = my_qps[local_i];
            const uint8_t lnic = grp.local_nic_of_qp[qidx];
            const uint8_t rnic = grp.remote_nic_of_qp[qidx];
            ibv_sge sges[kBatch];
            ibv_send_wr wrs[kBatch];
            for (uint32_t b = 0; b < kBatch; ++b) {
                const bool sig = ((++unsig[local_i] % kSigEvery) == 0);
                sges[b].addr = reinterpret_cast<uint64_t>(local_buf);
                sges[b].length = 64;
                sges[b].lkey = local_lkey[lnic];
                std::memset(&wrs[b], 0, sizeof(ibv_send_wr));
                wrs[b].wr_id = local_i;
                wrs[b].sg_list = &sges[b];
                wrs[b].num_sge = 1;
                wrs[b].opcode = IBV_WR_RDMA_WRITE;
                wrs[b].send_flags = IBV_SEND_INLINE | (sig ? IBV_SEND_SIGNALED : 0);
                const size_t offset = (((qidx * 2654435761ULL) + (seq + b) * 64ULL) & (kBufSize - 64ULL));
                wrs[b].wr.rdma.remote_addr = srv_mr_addr[rnic] + offset;
                wrs[b].wr.rdma.rkey = srv_mr_rkey[rnic];
                wrs[b].next = (b + 1 < kBatch) ? &wrs[b + 1] : nullptr;
            }
            ibv_send_wr* bad = nullptr;
            for (int attempt = 0; attempt < 4000; ++attempt) {
                int rc = ibv_post_send(grp.qps[qidx], &wrs[0], &bad);
                if (rc == 0) return true;
                if (rc == ENOMEM) {
                    (void)ibv_poll_cq(cq, 64, wcs);
                    continue;
                }
                return false;
            }
            return false;
        };

        while (!start_flag.load(std::memory_order_acquire)) {}

        // Warmup 25 ms
        const uint64_t warm_end = NowUs() + 25000;
        size_t cur = 0;
        const size_t stride = (m > 1) ? 37 : 1;
        uint64_t wops = 0;
        while (NowUs() < warm_end) {
            for (int k = 0; k < 8; ++k) {
                (void)post_chain_on_slot(cur, wops);
                cur = (cur + stride) % m;
                wops += kBatch;
            }
            (void)ibv_poll_cq(cq, 64, wcs);
        }
        while (ibv_poll_cq(cq, 64, wcs) > 0) {}

        // Timed run
        const uint64_t t0 = NowUs();
        const uint64_t t_end = t0 + duration_us;
        uint64_t ops = 0;
        while (NowUs() < t_end) {
            for (int k = 0; k < 8; ++k) {
                if (!post_chain_on_slot(cur, ops)) break;
                cur = (cur + stride) % m;
                ops += kBatch;
            }
            (void)ibv_poll_cq(cq, 64, wcs);
        }
        total_ops.fetch_add(ops, std::memory_order_relaxed);

        // Drain shard QPs
        for (size_t li = 0; li < m; ++li) {
            const size_t qidx = my_qps[li];
            const uint8_t lnic = grp.local_nic_of_qp[qidx];
            const uint8_t rnic = grp.remote_nic_of_qp[qidx];
            ibv_sge sge{reinterpret_cast<uint64_t>(local_buf), 64, local_lkey[lnic]};
            ibv_send_wr wr{};
            wr.wr_id = li;
            wr.sg_list = &sge;
            wr.num_sge = 1;
            wr.opcode = IBV_WR_RDMA_WRITE;
            wr.send_flags = IBV_SEND_INLINE | IBV_SEND_SIGNALED;
            wr.wr.rdma.remote_addr = srv_mr_addr[rnic];
            wr.wr.rdma.rkey = srv_mr_rkey[rnic];
            ibv_send_wr* bad = nullptr;
            (void)ibv_post_send(grp.qps[qidx], &wr, &bad);
            if ((li % 32) == 31) (void)ibv_poll_cq(cq, 64, wcs);
        }
        const uint64_t drain_end = NowUs() + 50000;
        while (NowUs() < drain_end) {
            if (ibv_poll_cq(cq, 64, wcs) == 0) break;
        }
    };

    std::vector<std::thread> ths;
    for (int s = 0; s < kNumCqShardsPerNic; ++s) {
        ths.emplace_back(worker_fn, s);
    }
    start_flag.store(true, std::memory_order_release);
    for (auto& th : ths) th.join();

    return static_cast<double>(total_ops.load()) / static_cast<double>(duration_us);
}

int RunScaleClient(const std::string& srv_ip0,
                   uint16_t oob_port,
                   const std::string& cli_ip0,
                   const std::string& cli_ip1,
                   const std::string& csv_out) {
    EnforceExpIp(srv_ip0);
    EnforceExpIp(cli_ip0);
    EnforceExpIp(cli_ip1);

    raid::core::LocalNicConfig ncfg[2] = {
        {0, 0, "mlx5_2", "ens1f0", cli_ip0, 18910, 1, true},
        {1, 1, "mlx5_3", "ens1f1", cli_ip1, 18911, 1, true},
    };
    raid::core::LocalDeviceHandle dev[2];
    for (int i = 0; i < 2; ++i) {
        dev[i].desc.nic_id = static_cast<uint16_t>(i);
        dev[i].desc.rail_id = static_cast<uint16_t>(i);
        auto st = raid::core::OpenLocalDevice(ncfg[i], &dev[i]);
        if (!st.ok()) return 1;
    }

    void* buf = nullptr;
    if (posix_memalign(&buf, 4096, kBufSize) != 0) return 1;
    std::memset(buf, 0x77, kBufSize);
    ibv_mr* mr[2] = {nullptr, nullptr};
    uint32_t lkey[2] = {0, 0};
    for (int i = 0; i < 2; ++i) {
        mr[i] = ibv_reg_mr(dev[i].pd, buf, kBufSize, IBV_ACCESS_LOCAL_WRITE);
        if (!mr[i]) return 1;
        lkey[i] = mr[i]->lkey;
    }

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    sockaddr_in saddr{};
    saddr.sin_family = AF_INET;
    saddr.sin_port = htons(oob_port);
    ::inet_pton(AF_INET, srv_ip0.c_str(), &saddr.sin_addr);
    for (int retry = 0; retry < 50; ++retry) {
        if (::connect(fd, reinterpret_cast<sockaddr*>(&saddr), sizeof(saddr)) == 0) break;
        usleep(100000);
    }

    WireServerHello hello{};
    if (!ReadFull(fd, &hello, sizeof(hello))) {
        std::fprintf(stderr, "Failed to read server hello\n");
        return 1;
    }

    struct CaseSpec {
        const char* mode_name;
        uint32_t multiplier;
        uint32_t use_dc;
        uint32_t cmd;
    };
    const CaseSpec specs[] = {
        {"raid_dc_1x", 1, 1, 1},
        {"standby_rc_2x", 2, 0, 1},
        {"standby_rc_4x", 4, 0, 1},
        {"standby_rc_8x", 8, 0, 1},
        {"single_hca_qpc_1x", 1, 0, 3},
        {"single_hca_qpc_2x", 2, 0, 3},
        {"single_hca_qpc_4x", 4, 0, 3},
        {"single_hca_qpc_8x", 8, 0, 3},
    };
    const uint32_t q_counts[] = {64, 256, 512, 1024};
    constexpr int kTrials = 3;

    FILE* cf = std::fopen(csv_out.c_str(), "w");
    if (!cf) return 1;
    std::fprintf(cf,
                 "trial,mode,logical_qps,multiplier,total_rc_qps,setup_ms,"
                 "cli_vmpin_mib,srv_vmpin_mib,pair_vmpin_mib,cli_vmrss_mib,srv_vmrss_mib,"
                 "primary_active_mops,all_qps_active_mops\n");
    std::fflush(cf);

    for (uint32_t n_qps : q_counts) {
        for (const auto& sp : specs) {
            for (int trial = 1; trial <= kTrials; ++trial) {
                ProcMemInfo base_mem = ReadProcMem();
                QpGroup grp;
                const size_t total_qps = static_cast<size_t>(n_qps) * sp.multiplier;

                const uint64_t t_setup_0 = NowUs();

                uint32_t cli_dct[2] = {0, 0};
                if (sp.use_dc) {
                    grp.dc = raid::core::CreateMlx5DcBridgePlugin();
                    for (int i = 0; i < 2; ++i) {
                        auto st = grp.dc->InitLocalNic(
                            static_cast<uint16_t>(i), dev[i].ctx, dev[i].pd, dev[i].desc, 8, &cli_dct[i]);
                        if (!st.ok()) return 1;
                    }
                }

                for (int n = 0; n < 2; ++n) {
                    for (int s = 0; s < kNumCqShardsPerNic; ++s) {
                        ibv_cq* cq = ibv_create_cq(dev[n].ctx, 8192, nullptr, nullptr, 0);
                        if (!cq) return 1;
                        grp.cqs.push_back(cq);
                    }
                }

                raid::core::RcQpCreateAttrs cattrs{};
                cattrs.max_send_wr = 256;
                cattrs.max_recv_wr = 256;
                cattrs.max_inline_data = 64;

                raid::core::RcQpRtsAttrs rattrs{};
                rattrs.timeout = 14;
                rattrs.retry_cnt = 3;

                std::vector<WireQpInfo> cli_qps(total_qps);
                grp.qps.resize(total_qps, nullptr);
                grp.local_nic_of_qp.resize(total_qps, 0);
                grp.remote_nic_of_qp.resize(total_qps, 0);

                for (size_t i = 0; i < total_qps; ++i) {
                    const size_t rep = i / n_qps;
                    const uint8_t nic = (sp.cmd == 3) ? 0 : static_cast<uint8_t>(rep % 2);
                    grp.local_nic_of_qp[i] = nic;
                    grp.remote_nic_of_qp[i] = nic;

                    ibv_cq* cq = grp.cqs[nic * kNumCqShardsPerNic + (i % kNumCqShardsPerNic)];
                    ibv_qp* qp = nullptr;
                    auto st = raid::core::CreateFullDuplexRcQp(dev[nic].pd, cq, cq, cattrs, &qp);
                    if (!st.ok()) return 1;
                    grp.qps[i] = qp;
                    st = raid::core::TransitionRcQpToInit(qp, dev[nic].desc.port_num);
                    if (!st.ok()) return 1;
                    const uint32_t psn = static_cast<uint32_t>((0x1000u + i * 13u) & 0xFFFFFFu);
                    cli_qps[i] = ToWire(nic, dev[nic].desc, qp->qp_num, psn);
                }

                WireBatchHeader hdr{sp.cmd, n_qps, sp.multiplier, sp.use_dc};
                if (!WriteFull(fd, &hdr, sizeof(hdr))) return 1;
                if (!WriteFull(fd, cli_qps.data(), total_qps * sizeof(WireQpInfo))) return 1;

                uint32_t srv_dct[2] = {0, 0};
                std::vector<WireQpInfo> srv_qps(total_qps);
                WireMemReply srv_mem{};
                if (!ReadFull(fd, srv_dct, sizeof(srv_dct))) return 1;
                if (!ReadFull(fd, srv_qps.data(), total_qps * sizeof(WireQpInfo))) return 1;
                if (!ReadFull(fd, &srv_mem, sizeof(srv_mem))) return 1;

                for (size_t i = 0; i < total_qps; ++i) {
                    auto lep = FromWire(cli_qps[i]);
                    auto rep = FromWire(srv_qps[i]);
                    auto st = raid::core::TransitionRcQpToRtr(grp.qps[i], lep, rep);
                    if (!st.ok()) return 1;
                    rattrs.sq_psn = cli_qps[i].psn;
                    st = raid::core::TransitionRcQpToRts(grp.qps[i], rattrs);
                    if (!st.ok()) return 1;
                }

                if (sp.use_dc && grp.dc) {
                    std::vector<raid::core::NicDesc> ldescs = {dev[0].desc, dev[1].desc};
                    std::vector<raid::core::NicDesc> rdescs = {dev[0].desc, dev[1].desc};
                    for (int i = 0; i < 2; ++i) {
                        rdescs[i].dct_num = srv_dct[i];
                        rdescs[i].lid = hello.nic_ep[i].lid;
                        rdescs[i].mtu = hello.nic_ep[i].mtu;
                        rdescs[i].gid_index = hello.nic_ep[i].gid_index;
                        std::memcpy(rdescs[i].gid.data(), hello.nic_ep[i].gid, 16);
                    }
                    grp.dc->SyncPeerPaths(2, ldescs, rdescs, [](const raid::core::NicDesc& l, const raid::core::NicDesc& r) {
                        return l.rail_id == r.rail_id;
                    });
                }

                const double setup_ms = static_cast<double>(NowUs() - t_setup_0) / 1000.0;
                ProcMemInfo after_mem = ReadProcMem();
                const double cli_vmpin = std::max(0.0, after_mem.vmpin_mib - base_mem.vmpin_mib);
                const double cli_vmrss = std::max(0.0, after_mem.vmrss_mib - base_mem.vmrss_mib);
                const double pair_vmpin = cli_vmpin + srv_mem.vmpin_delta_mib;

                // 1) Measure primary active N QPs (Rail 0 -> Rail 0) while standby QPs reside in ICM
                std::vector<size_t> primary_idx(n_qps);
                std::iota(primary_idx.begin(), primary_idx.end(), 0);
                const double primary_mops = MeasureWriteMops(
                    grp, primary_idx, hello.mr_addr, hello.mr_rkey, buf, lkey, 200000);

                // 2) For single-HCA QPC sweep (cmd == 3), measure cycling across ALL total_qps on mlx5_2!
                double all_mops = primary_mops;
                if (sp.cmd == 3) {
                    std::vector<size_t> all_idx(total_qps);
                    std::iota(all_idx.begin(), all_idx.end(), 0);
                    all_mops = MeasureWriteMops(
                        grp, all_idx, hello.mr_addr, hello.mr_rkey, buf, lkey, 250000);
                }

                std::printf(
                    "STANDBY_ROW trial=%d mode=%s N=%u M=%u total_qps=%zu setup_ms=%.2f "
                    "cli_pin=%.2f srv_pin=%.2f pair_pin=%.2f primary_mops=%.3f all_mops=%.3f\n",
                    trial, sp.mode_name, n_qps, sp.multiplier, total_qps, setup_ms,
                    cli_vmpin, srv_mem.vmpin_delta_mib, pair_vmpin, primary_mops, all_mops);
                std::fflush(stdout);

                std::fprintf(cf, "%d,%s,%u,%u,%zu,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.4f,%.4f\n",
                             trial, sp.mode_name, n_qps, sp.multiplier, total_qps, setup_ms,
                             cli_vmpin, srv_mem.vmpin_delta_mib, pair_vmpin,
                             cli_vmrss, srv_mem.vmrss_delta_mib,
                             primary_mops, all_mops);
                std::fflush(cf);

                // Teardown cleanly on both ends before next run
                grp.Destroy();
                WireBatchHeader td{2, 0, 0, 0};
                if (!WriteFull(fd, &td, sizeof(td))) return 1;
                uint32_t ack = 0;
                if (!ReadFull(fd, &ack, sizeof(ack))) return 1;
                usleep(50000);
            }
        }
    }

    WireBatchHeader quit{9, 0, 0, 0};
    (void)WriteFull(fd, &quit, sizeof(quit));
    std::fclose(cf);
    ::close(fd);
    for (int i = 0; i < 2; ++i) {
        if (mr[i]) ibv_dereg_mr(mr[i]);
        raid::core::CloseLocalDevice(&dev[i]);
    }
    free(buf);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s <server|client> ...\n", argv[0]);
        return 1;
    }
    std::string mode = argv[1];
    if (mode == "server" && argc >= 5) {
        return RunScaleServer(argv[2], static_cast<uint16_t>(std::atoi(argv[3])), argv[4]);
    }
    if (mode == "client" && argc >= 7) {
        return RunScaleClient(argv[2], static_cast<uint16_t>(std::atoi(argv[3])),
                              argv[4], argv[5], argv[6]);
    }
    std::fprintf(stderr, "Invalid arguments\n");
    return 1;
}
