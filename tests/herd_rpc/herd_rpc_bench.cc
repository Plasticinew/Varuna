// HERD request-path measurements migrated onto R-AID (`raid::core::Node` + `LogicalQueue`).
//
// `herd_native` posts raw 64-byte RC WRITEs on standard libibverbs.
// `herd_varuna` / `herd_blind` / `timeline` post 64-byte HERD PUT requests directly through
// `raid::core::LogicalQueue` (`PostSendChain` + `PollSendCompletion` / `PollTillCompletion`),
// exercising R-AID's `WRITE_WITH_IMM` completion-log witness, `DcBridgePlugin` O(1) bridging,
// pure-Verbs `TcpBond` RC QP rebuild, and selective vs. blind replay.
//
//   herd_rpc_bench server <bind_ip> <port> <ib_dev> [backup_dev]
//   herd_rpc_bench perf <server_ip> <port> <ib_dev> <seconds> [depth]
//   herd_rpc_bench correct <server_ip> <port> <ib_dev> <trials>
//   herd_rpc_bench timeline <server_ip> <port> <ib_dev> <record_ms> <fail_ms> [backup_dev] [mode]

#include <arpa/inet.h>
#include <fcntl.h>
#include <infiniband/verbs.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "raid/core/dc_bridge_mlx5.h"
#include "raid/core/node.h"

namespace {

constexpr uint8_t kMicaOpPut = 112;
constexpr uint8_t kHerdMicaOffset = 10;
constexpr uint8_t kHerdOpPut = kMicaOpPut + kHerdMicaOffset;
constexpr int kMicaMaxValue = 64 - (16 + 1 + 1);
constexpr int kGidIndex = 3;
constexpr int kIbPort = 1;
constexpr int kBurst = 16;
constexpr int kMaxScaleQps = 32;
constexpr size_t kSharedBufBytes = 64 * 1024;

void pin_thread_to_cpu(int cpu_id) {
    if (cpu_id < 0) return;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(cpu_id, &cpuset);
    (void)pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
}

struct MicaKey {
    uint64_t unused;
    uint32_t bkt;
    uint16_t server;
    uint16_t tag;
};

struct HerdRequest {
    MicaKey key;
    uint8_t opcode;
    uint8_t val_len;
    uint8_t value[kMicaMaxValue];
};
static_assert(sizeof(HerdRequest) == 64, "HERD request is one cache line");

struct Slot {
    HerdRequest req;
    uint64_t log;
    uint64_t exec;
    uint64_t seen;
};

struct Remote {
    Slot slots[kBurst];
};

uint64_t field_off(int slot, size_t field) {
    return static_cast<uint64_t>(slot) * sizeof(Slot) + field;
}

struct Exch {
    uint32_t qpn;
    uint32_t psn;
    uint32_t rkey;
    uint64_t addr;
    uint8_t gid[16];
};

struct NativeConn {
    ibv_context *ctx = nullptr;
    ibv_pd *pd = nullptr;
    ibv_cq *cq = nullptr;
    ibv_qp *qp = nullptr;
    ibv_mr *mr = nullptr;
    void *buf = nullptr;
    bool owns_buf = false;
    uint32_t rkey = 0;
    uint64_t remote_addr = 0;
    int fd = -1;
};

[[noreturn]] void die(const char *what) {
    std::fprintf(stderr, "%s: %s\n", what, std::strerror(errno));
    std::exit(1);
}

void io_full(int fd, void *buf, size_t len, bool write) {
    auto *p = static_cast<unsigned char *>(buf);
    size_t done = 0;
    while (done < len) {
        ssize_t n = write ? ::send(fd, p + done, len - done, MSG_NOSIGNAL)
                          : ::recv(fd, p + done, len - done, 0);
        if (n <= 0) {
            die(write ? "send" : "recv");
        }
        done += static_cast<size_t>(n);
    }
}

void send_line(int fd, const char *line) {
    io_full(fd, const_cast<char *>(line), std::strlen(line), true);
}

void recv_line(int fd, char *buf, size_t cap) {
    size_t n = 0;
    while (n + 1 < cap) {
        char c = 0;
        io_full(fd, &c, 1, false);
        if (c == '\n') {
            break;
        }
        buf[n++] = c;
    }
    buf[n] = 0;
}

uint64_t now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

void spin_ns(uint64_t ns) {
    if (ns == 0) return;
    uint64_t start = now_ns();
    while (now_ns() - start < ns) {
    }
}

void drain_async(ibv_context *ctx) {
    int flags = fcntl(ctx->async_fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(ctx->async_fd, F_SETFL, flags | O_NONBLOCK);
    }
    for (;;) {
        ibv_async_event ev{};
        if (ibv_get_async_event(ctx, &ev) != 0) {
            break;
        }
        ibv_ack_async_event(&ev);
    }
}

ibv_context *open_dev(const char *name) {
    int num = 0;
    ibv_device **list = ibv_get_device_list(&num);
    if (list == nullptr) {
        die("ibv_get_device_list");
    }
    for (int i = 0; i < num; i++) {
        if (std::strcmp(ibv_get_device_name(list[i]), name) == 0) {
            ibv_context *ctx = ibv_open_device(list[i]);
            ibv_free_device_list(list);
            if (ctx == nullptr) {
                die("ibv_open_device");
            }
            return ctx;
        }
    }
    ibv_free_device_list(list);
    std::fprintf(stderr, "device %s not found\n", name);
    std::exit(1);
}

void modify_init(ibv_qp *qp) {
    ibv_qp_attr attr{};
    attr.qp_state = IBV_QPS_INIT;
    attr.pkey_index = 0;
    attr.port_num = kIbPort;
    attr.qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE;
    if (ibv_modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS) != 0) {
        die("modify QP INIT");
    }
}

void modify_rtr(ibv_qp *qp, const Exch &peer) {
    ibv_qp_attr attr{};
    attr.qp_state = IBV_QPS_RTR;
    attr.path_mtu = IBV_MTU_1024;
    attr.dest_qp_num = peer.qpn;
    attr.rq_psn = peer.psn;
    attr.max_dest_rd_atomic = 4;
    attr.min_rnr_timer = 12;
    attr.ah_attr.is_global = 1;
    attr.ah_attr.port_num = kIbPort;
    std::memcpy(attr.ah_attr.grh.dgid.raw, peer.gid, 16);
    attr.ah_attr.grh.sgid_index = kGidIndex;
    attr.ah_attr.grh.hop_limit = 64;
    int flags = IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
                IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER;
    if (ibv_modify_qp(qp, &attr, flags) != 0) {
        die("modify QP RTR");
    }
}

void modify_rts(ibv_qp *qp, uint32_t psn) {
    ibv_qp_attr attr{};
    attr.qp_state = IBV_QPS_RTS;
    attr.timeout = 14;
    attr.retry_cnt = 7;
    attr.rnr_retry = 7;
    attr.sq_psn = psn;
    attr.max_rd_atomic = 4;
    int flags = IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN |
                IBV_QP_MAX_QP_RD_ATOMIC;
    if (ibv_modify_qp(qp, &attr, flags) != 0) {
        die("modify QP RTS");
    }
}

void qp_to_err(NativeConn *c) {
    ibv_qp_attr attr{};
    attr.qp_state = IBV_QPS_ERR;
    if (ibv_modify_qp(c->qp, &attr, IBV_QP_STATE) != 0) {
        die("modify QP ERR");
    }
}

void qp_reset_init(NativeConn *c) {
    drain_async(c->ctx);
    ibv_qp_attr attr{};
    attr.qp_state = IBV_QPS_RESET;
    if (ibv_modify_qp(c->qp, &attr, IBV_QP_STATE) != 0) {
        die("modify QP RESET");
    }
    modify_init(c->qp);
}

NativeConn open_native_conn(const char *dev, void *shared_buf, size_t bytes) {
    NativeConn c;
    c.ctx = open_dev(dev);
    c.pd = ibv_alloc_pd(c.ctx);
    if (c.pd == nullptr) die("ibv_alloc_pd");
    if (shared_buf != nullptr) {
        c.buf = shared_buf;
        c.owns_buf = false;
    } else {
        if (posix_memalign(&c.buf, 4096, bytes) != 0) die("posix_memalign");
        std::memset(c.buf, 0, bytes);
        c.owns_buf = true;
    }
    c.mr = ibv_reg_mr(c.pd, c.buf, bytes,
                      IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE);
    if (c.mr == nullptr) die("ibv_reg_mr");
    c.cq = ibv_create_cq(c.ctx, 256, nullptr, nullptr, 0);
    ibv_qp_init_attr init{};
    init.send_cq = c.cq;
    init.recv_cq = c.cq;
    init.cap.max_send_wr = 128;
    init.cap.max_recv_wr = 16;
    init.cap.max_send_sge = 1;
    init.cap.max_recv_sge = 1;
    init.cap.max_inline_data = 128;
    init.qp_type = IBV_QPT_RC;
    c.qp = ibv_create_qp(c.pd, &init);
    if (c.cq == nullptr || c.qp == nullptr) die("create qp");
    modify_init(c.qp);
    return c;
}

void close_native_conn(NativeConn *c) {
    if (c == nullptr) return;
    if (c->qp != nullptr) {
        (void)ibv_destroy_qp(c->qp);
        c->qp = nullptr;
    }
    if (c->cq != nullptr) {
        (void)ibv_destroy_cq(c->cq);
        c->cq = nullptr;
    }
    if (c->mr != nullptr) {
        (void)ibv_dereg_mr(c->mr);
        c->mr = nullptr;
    }
    if (c->pd != nullptr) {
        (void)ibv_dealloc_pd(c->pd);
        c->pd = nullptr;
    }
    if (c->ctx != nullptr) {
        (void)ibv_close_device(c->ctx);
        c->ctx = nullptr;
    }
    if (c->owns_buf && c->buf != nullptr) {
        std::free(c->buf);
    }
    c->buf = nullptr;
    c->owns_buf = false;
}

Exch local_exch(const NativeConn &c, uint32_t psn, uint64_t addr) {
    Exch ex{};
    ex.qpn = c.qp->qp_num;
    ex.psn = psn;
    ex.rkey = c.mr->rkey;
    ex.addr = addr;
    ibv_gid gid{};
    if (ibv_query_gid(c.ctx, kIbPort, kGidIndex, &gid) != 0) {
        die("ibv_query_gid");
    }
    std::memcpy(ex.gid, gid.raw, 16);
    return ex;
}

Exch handshake(NativeConn *c, const Exch &mine) {
    Exch peer{};
    io_full(c->fd, const_cast<Exch *>(&mine), sizeof(mine), true);
    io_full(c->fd, &peer, sizeof(peer), false);
    c->rkey = peer.rkey;
    c->remote_addr = peer.addr;
    modify_rtr(c->qp, peer);
    modify_rts(c->qp, mine.psn);
    return peer;
}

HerdRequest make_put(uint64_t token) {
    HerdRequest req{};
    req.key.bkt = 7;
    req.opcode = kHerdOpPut;
    req.val_len = sizeof(token);
    std::memcpy(req.value, &token, sizeof(token));
    return req;
}

HerdRequest *req_slot(void *buf, int slot) {
    return reinterpret_cast<HerdRequest *>(buf) + slot;
}

void post_native_request_at(NativeConn *c, int slot, const HerdRequest &req, uint64_t wr_id = 0) {
    HerdRequest *local = req_slot(c->buf, slot);
    std::memcpy(local, &req, sizeof(req));
    ibv_sge sge{reinterpret_cast<uintptr_t>(local), sizeof(req), c->mr->lkey};
    ibv_send_wr wr{};
    wr.wr_id = wr_id;
    wr.sg_list = &sge;
    wr.num_sge = 1;
    wr.opcode = IBV_WR_RDMA_WRITE;
    wr.send_flags = IBV_SEND_SIGNALED;
    wr.wr.rdma.remote_addr = c->remote_addr + field_off(slot, offsetof(Slot, req));
    wr.wr.rdma.rkey = c->rkey;
    ibv_send_wr *bad = nullptr;
    if (ibv_post_send(c->qp, &wr, &bad) != 0) {
        die("ibv_post_send native");
    }
}

void post_raid_request_at(raid::core::LogicalQueue *q,
                          void *local_buf_base,
                          uint64_t remote_base_addr,
                          int slot,
                          const HerdRequest &req,
                          uint64_t user_wr_id) {
    HerdRequest *local = req_slot(local_buf_base, slot);
    std::memcpy(local, &req, sizeof(req));
    ibv_sge sge{reinterpret_cast<uintptr_t>(local), sizeof(req), 0};
    ibv_send_wr wr{};
    wr.wr_id = user_wr_id;
    wr.sg_list = &sge;
    wr.num_sge = 1;
    wr.opcode = IBV_WR_RDMA_WRITE;
    wr.send_flags = IBV_SEND_SIGNALED;
    wr.wr.rdma.remote_addr = remote_base_addr + field_off(slot, offsetof(Slot, req));
    wr.wr.rdma.rkey = 0;
    ibv_send_wr *bad = nullptr;
    raid::Status st = q->PostSendChain(&wr, &bad, static_cast<int64_t>(user_wr_id));
    if (!st.ok()) {
        std::fprintf(stderr, "PostSendChain failed: %s\n", st.ToString().c_str());
        std::exit(1);
    }
}

int poll_native_once(NativeConn *c, bool errors_ok) {
    ibv_wc wc[8]{};
    int n = ibv_poll_cq(c->cq, 8, wc);
    if (n < 0) die("ibv_poll_cq");
    for (int i = 0; i < n; i++) {
        if (wc[i].status != IBV_WC_SUCCESS && !errors_ok) {
            std::fprintf(stderr, "CQE status %s\n", ibv_wc_status_str(wc[i].status));
            std::exit(1);
        }
    }
    return n;
}

void wait_native_cqes(NativeConn *c, int want) {
    int got = 0;
    uint64_t start = now_ns();
    while (got < want) {
        got += poll_native_once(c, false);
        if (now_ns() - start > 2000000000ull) {
            std::fprintf(stderr, "CQ timeout want=%d got=%d\n", want, got);
            std::exit(1);
        }
    }
}

int drain_native_cq(NativeConn *c) {
    int got = 0;
    uint64_t start = now_ns();
    while (now_ns() - start < 2000000ull) {
        int n = poll_native_once(c, true);
        got += n;
        if (n == 0 && now_ns() - start > 200000ull) break;
    }
    return got;
}

uint64_t percentile(std::vector<uint64_t> lat, int pct) {
    if (lat.empty()) return 0;
    std::sort(lat.begin(), lat.end());
    size_t i = lat.size() * static_cast<size_t>(pct) / 100;
    if (i >= lat.size()) i = lat.size() - 1;
    return lat[i];
}

// Map experimental mlx device name + side (`is_server`) to strict 10.10.1.0/24 experimental NICs.
raid::core::LocalNicConfig make_nic_cfg(raid::core::NicId nic_id,
                                        const char *mlx_name,
                                        bool is_server,
                                        uint16_t ctrl_port,
                                        const char *server_ip_hint = nullptr) {
    raid::core::LocalNicConfig nic{};
    nic.nic_id = nic_id;
    nic.rail_id = nic_id;
    nic.mlx_name = mlx_name;
    nic.port_num = 1;
    nic.ctrl_port = ctrl_port;
    nic.require_ipv4_gid = true;
    const bool local_loopback =
        (server_ip_hint != nullptr && std::strcmp(server_ip_hint, "10.10.1.1") == 0);
    if (std::strcmp(mlx_name, "mlx5_2") == 0) {
        nic.eth_name = "ens1f0";
        nic.ip = (is_server && !local_loopback) ? "10.10.1.3" : "10.10.1.1";
    } else if (std::strcmp(mlx_name, "mlx5_3") == 0) {
        nic.eth_name = "ens1f1";
        nic.ip = (is_server && !local_loopback) ? "10.10.1.4" : "10.10.1.2";
    } else {
        std::fprintf(stderr, "Unsupported device %s (must be mlx5_2 or mlx5_3)\n", mlx_name);
        std::exit(1);
    }
    return nic;
}

std::unique_ptr<raid::core::Node> create_raid_node(raid::core::NodeId node_id,
                                                   bool is_server,
                                                   const char *primary_dev,
                                                   const char *backup_dev,
                                                   uint16_t base_ctrl_port,
                                                   raid::core::DcBridgeMode dc_mode,
                                                   const char *server_ip_hint = nullptr) {
    raid::core::EnableMlx5DcBridgePlugin();
    raid::core::NodeConfig cfg{};
    cfg.node_id = node_id;
    cfg.dc_bridge.mode = dc_mode;
    cfg.dc_bridge.dci_pool_size = 4;
    cfg.nic_poll_ms = 5;
    cfg.nics.push_back(make_nic_cfg(0, primary_dev, is_server, base_ctrl_port, server_ip_hint));
    if (backup_dev != nullptr && std::strcmp(primary_dev, backup_dev) != 0) {
        cfg.nics.push_back(make_nic_cfg(1, backup_dev, is_server,
                                        static_cast<uint16_t>(base_ctrl_port + 1), server_ip_hint));
    }
    std::unique_ptr<raid::core::Node> node;
    raid::Status st = raid::core::Node::Create(cfg, &node);
    if (!st.ok()) {
        std::fprintf(stderr, "Node::Create failed: %s\n", st.ToString().c_str());
        std::exit(1);
    }
    if (!is_server) {
        node->UseEphemeralControlPorts();
    }
    return node;
}

int listen_on(const char *ip, int port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) die("socket");
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, ip, &addr.sin_addr);
    if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) die("bind");
    if (listen(fd, 4) != 0) die("listen");
    return fd;
}

int tcp_connect(const char *ip, int port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) die("socket");
    timeval tv{};
    tv.tv_sec = 5;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, ip, &addr.sin_addr);
    if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) die("connect");
    return fd;
}

void poll_herd_partition(Remote *remotes, int q_begin, int q_end, std::atomic<bool> *run, int cpu) {
    pin_thread_to_cpu(cpu);
    while (run->load(std::memory_order_relaxed)) {
        for (int qi = q_begin; qi < q_end; qi++) {
            Remote *remote = &remotes[qi];
            for (int i = 0; i < kBurst; i++) {
                uint8_t op = *reinterpret_cast<volatile uint8_t *>(&remote->slots[i].req.opcode);
                if (op < kHerdOpPut) {
                    continue;
                }
                remote->slots[i].req.opcode = static_cast<uint8_t>(op - kHerdMicaOffset);
                uint64_t seen = 0;
                std::memcpy(&seen, remote->slots[i].req.value, sizeof(seen));
                __atomic_store_n(&remote->slots[i].seen, seen, __ATOMIC_RELEASE);
                __atomic_fetch_add(&remote->slots[i].exec, 1, __ATOMIC_RELEASE);
            }
        }
    }
}

void serve(const char *ip, int port, const char *dev, const char *backup_dev) {
    void *shared_buf = nullptr;
    if (posix_memalign(&shared_buf, 4096, kSharedBufBytes) != 0) die("posix_memalign");
    std::memset(shared_buf, 0, kSharedBufBytes);

    const uint16_t raid_port = static_cast<uint16_t>(port + 100);
    auto raid_node = create_raid_node(/*node_id=*/2, /*is_server=*/true, dev, backup_dev,
                                      raid_port, raid::core::DcBridgeMode::kAlways, ip);
    raid::MemRegion raid_mr{};
    if (!raid_node->RegisterMemory(shared_buf, kSharedBufBytes, &raid_mr).ok() ||
        !raid_node->Start().ok()) {
        std::fprintf(stderr, "raid server Start failed\n");
        std::exit(1);
    }

    NativeConn primary = open_native_conn(dev, shared_buf, kSharedBufBytes);
    int listen_fd = listen_on(ip, port);
    std::printf("herd bench listening %s:%d dev=%s backup=%s raid_ctrl=%u imm_shards=%u\n",
                ip, port, dev, backup_dev, static_cast<unsigned>(raid_port),
                static_cast<unsigned>(raid_node->ImmCqShardsPerNic()));
    std::fflush(stdout);

    for (;;) {
        int fd = accept(listen_fd, nullptr, nullptr);
        if (fd < 0) die("accept");
        primary.fd = fd;
        uint64_t addr = reinterpret_cast<uint64_t>(shared_buf);
        handshake(&primary, local_exch(primary, 1, addr));
        send_line(fd, "UP\n");

        std::atomic<bool> run{true};
        std::vector<std::thread> pollers;
        pollers.emplace_back(poll_herd_partition, static_cast<Remote *>(shared_buf), 0, 1, &run, 0);
        std::vector<NativeConn> extra_native;
        for (;;) {
            char line[64];
            recv_line(fd, line, sizeof(line));
            if (std::strcmp(line, "QUIT") == 0) {
                break;
            }
            if (std::strcmp(line, "RESET") == 0) {
                qp_reset_init(&primary);
                handshake(&primary,
                          local_exch(primary, static_cast<uint32_t>(std::rand()) & 0xffffffu, addr));
                send_line(fd, "READY\n");
                continue;
            }
            if (std::strcmp(line, "SHARDS") == 0) {
                char resp[32];
                std::snprintf(resp, sizeof(resp), "SHARDS %u\n",
                              static_cast<unsigned>(raid_node->ImmCqShardsPerNic()));
                send_line(fd, resp);
                continue;
            }
            if (std::strncmp(line, "SCALE ", 6) == 0) {
                int nq = std::atoi(line + 6);
                if (nq < 1) nq = 1;
                if (nq > kMaxScaleQps) nq = kMaxScaleQps;
                run.store(false, std::memory_order_release);
                for (auto &th : pollers) th.join();
                pollers.clear();
                for (auto &ec : extra_native) close_native_conn(&ec);
                extra_native.clear();
                extra_native.reserve(static_cast<size_t>(nq - 1));
                for (int qi = 1; qi < nq; qi++) {
                    NativeConn ec = open_native_conn(dev, shared_buf, kSharedBufBytes);
                    ec.fd = fd;
                    const uint64_t q_addr = addr + static_cast<uint64_t>(qi) * sizeof(Remote);
                    handshake(&ec, local_exch(ec, static_cast<uint32_t>(100 + qi), q_addr));
                    extra_native.push_back(ec);
                }
                run.store(true, std::memory_order_release);
                const int n_workers = std::min(nq, 12);
                for (int wi = 0; wi < n_workers; wi++) {
                    const int qb = (wi * nq) / n_workers;
                    const int qe = ((wi + 1) * nq) / n_workers;
                    pollers.emplace_back(poll_herd_partition, static_cast<Remote *>(shared_buf),
                                         qb, qe, &run, wi);
                }
                send_line(fd, "SCALED\n");
                continue;
            }
            std::fprintf(stderr, "unknown command %s\n", line);
            break;
        }
        run.store(false, std::memory_order_release);
        for (auto &th : pollers) th.join();
        for (auto &ec : extra_native) close_native_conn(&ec);
        extra_native.clear();
        ::close(fd);
        qp_reset_init(&primary);
    }
}

struct ClientHarness {
    NativeConn primary;
    int fd = -1;
    void *raid_local_buf = nullptr;
    raid::MemRegion raid_local_mr{};
    std::unique_ptr<raid::core::Node> raid_node;
    raid::core::NodeId peer_id = 0;
    uint64_t remote_base_addr = 0;
    uint32_t remote_rkey0 = 0;

    ~ClientHarness() {
        if (raid_node) {
            (void)raid_node->UnregisterMemory(raid_local_mr);
            raid_node->Stop();
            raid_node.reset();
        }
        if (raid_local_buf != nullptr) {
            std::free(raid_local_buf);
        }
        close_native_conn(&primary);
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
};

std::unique_ptr<ClientHarness> connect_harness(const char *ip,
                                               int port,
                                               const char *primary_dev,
                                               const char *backup_dev,
                                               raid::core::DcBridgeMode dc_mode) {
    auto h = std::make_unique<ClientHarness>();
    h->primary = open_native_conn(primary_dev, nullptr, kSharedBufBytes);
    h->fd = tcp_connect(ip, port);
    h->primary.fd = h->fd;
    handshake(&h->primary, local_exch(h->primary, 11, 0));
    char up[16];
    recv_line(h->fd, up, sizeof(up));
    if (std::strcmp(up, "UP") != 0) {
        std::fprintf(stderr, "peer not up: %s\n", up);
        std::exit(1);
    }

    if (posix_memalign(&h->raid_local_buf, 4096, kSharedBufBytes) != 0) die("posix_memalign");
    std::memset(h->raid_local_buf, 0, kSharedBufBytes);

    const raid::core::NodeId client_nid =
        static_cast<raid::core::NodeId>(1000u + (static_cast<uint32_t>(getpid()) & 0x7FFFu));
    h->raid_node = create_raid_node(client_nid, /*is_server=*/false, primary_dev, backup_dev,
                                    0, dc_mode, ip);
    if (!h->raid_node->RegisterMemory(h->raid_local_buf, kSharedBufBytes, &h->raid_local_mr).ok() ||
        !h->raid_node->Start().ok()) {
        std::fprintf(stderr, "raid client Start failed\n");
        std::exit(1);
    }
    raid::Status cst = h->raid_node->ConnectPeer(
        ip, static_cast<uint16_t>(port + 100), &h->peer_id);
    if (!cst.ok() ||
        !h->raid_node->GetPeerDefaultRegion(h->peer_id, &h->remote_base_addr, &h->remote_rkey0)) {
        std::fprintf(stderr, "raid ConnectPeer failed: %s\n", cst.ToString().c_str());
        std::exit(1);
    }
    std::printf("PATH runtime=raid_core dc_mode=%s dev=%s backup=%s\n",
                raid::core::DcBridgeModeName(dc_mode), primary_dev, backup_dev);
    std::fflush(stdout);
    return h;
}

void reconnect_native_primary(ClientHarness *h) {
    send_line(h->fd, "RESET\n");
    qp_reset_init(&h->primary);
    handshake(&h->primary,
              local_exch(h->primary, static_cast<uint32_t>(std::rand()) & 0xffffffu, 0));
    char line[16];
    recv_line(h->fd, line, sizeof(line));
    if (std::strcmp(line, "READY") != 0) {
        std::fprintf(stderr, "reset failed: %s\n", line);
        std::exit(1);
    }
}

void run_perf(const char *ip, int port, const char *dev, double seconds, int depth) {
    if (depth < 1) depth = 1;
    if (depth > kBurst) depth = kBurst;
    auto h = connect_harness(ip, port, dev, dev, raid::core::DcBridgeMode::kAlways);

    std::shared_ptr<raid::core::LogicalQueue> rq;
    if (!h->raid_node->OpenQueue(h->peer_id, &rq).ok() || !rq) {
        std::fprintf(stderr, "OpenQueue failed\n");
        std::exit(1);
    }

    HerdRequest sample = make_put(1);
    for (int i = 0; i < 200; i++) {
        post_native_request_at(&h->primary, 0, sample, 0);
        wait_native_cqes(&h->primary, 1);
        post_raid_request_at(rq.get(), h->raid_local_buf, h->remote_base_addr, 0, sample, 1);
        ibv_wc wc{};
        (void)rq->PollTillCompletion(&wc);
    }

    // 1. Measure Native HERD (raw libibverbs RC WRITE)
    {
        std::vector<uint64_t> lat;
        lat.reserve(1 << 20);
        uint64_t t_start = now_ns();
        uint64_t t_end = t_start + static_cast<uint64_t>(seconds * 1e9);
        uint64_t ops = 0;
        if (depth == 1) {
            while (now_ns() < t_end) {
                uint64_t t0 = now_ns();
                post_native_request_at(&h->primary, 0, sample, 0);
                wait_native_cqes(&h->primary, 1);
                lat.push_back(now_ns() - t0);
                ops++;
            }
        } else {
            uint64_t posted_ns[kBurst]{};
            int inflight = 0;
            for (int s = 0; s < depth; s++) {
                posted_ns[s] = now_ns();
                post_native_request_at(&h->primary, s, sample, static_cast<uint64_t>(s));
                inflight++;
            }
            ibv_wc wc[kBurst]{};
            while (now_ns() < t_end) {
                int n = ibv_poll_cq(h->primary.cq, depth, wc);
                if (n < 0) die("ibv_poll_cq");
                if (n == 0) continue;
                uint64_t now = now_ns();
                for (int i = 0; i < n; i++) {
                    if (wc[i].status != IBV_WC_SUCCESS) die("native CQE error");
                    int s = static_cast<int>(wc[i].wr_id);
                    lat.push_back(now - posted_ns[s]);
                    ops++;
                    posted_ns[s] = now;
                    post_native_request_at(&h->primary, s, sample, static_cast<uint64_t>(s));
                }
            }
            if (inflight > 0) wait_native_cqes(&h->primary, inflight);
        }
        double sec = static_cast<double>(now_ns() - t_start) / 1e9;
        std::printf(
            "PERF system=herd_native depth=%d ops=%lu seconds=%.6f kops=%.3f "
            "p25_ns=%lu p50_ns=%lu p75_ns=%lu p99_ns=%lu\n",
            depth, static_cast<unsigned long>(ops), sec, ops / sec / 1000.0,
            static_cast<unsigned long>(percentile(lat, 25)),
            static_cast<unsigned long>(percentile(lat, 50)),
            static_cast<unsigned long>(percentile(lat, 75)),
            static_cast<unsigned long>(percentile(lat, 99)));
        std::fflush(stdout);
    }

    // 2. Measure HERD + R-AID (`raid::core::LogicalQueue`)
    {
        std::vector<uint64_t> lat;
        lat.reserve(1 << 20);
        uint64_t t_start = now_ns();
        uint64_t t_end = t_start + static_cast<uint64_t>(seconds * 1e9);
        uint64_t ops = 0;
        if (depth == 1) {
            ibv_wc wc{};
            while (now_ns() < t_end) {
                uint64_t t0 = now_ns();
                post_raid_request_at(rq.get(), h->raid_local_buf, h->remote_base_addr, 0, sample, 1);
                (void)rq->PollTillCompletion(&wc);
                lat.push_back(now_ns() - t0);
                ops++;
            }
        } else {
            uint64_t posted_ns[kBurst]{};
            int inflight = 0;
            for (int s = 0; s < depth; s++) {
                posted_ns[s] = now_ns();
                post_raid_request_at(rq.get(), h->raid_local_buf, h->remote_base_addr, s, sample,
                                     static_cast<uint64_t>(s + 1));
                inflight++;
            }
            ibv_wc wc[kBurst]{};
            while (now_ns() < t_end) {
                int n = rq->PollSendCompletions(depth, wc);
                if (n < 0) die("raid PollSendCompletions");
                if (n == 0) continue;
                uint64_t now = now_ns();
                for (int i = 0; i < n; i++) {
                    int s = static_cast<int>(wc[i].wr_id) - 1;
                    lat.push_back(now - posted_ns[s]);
                    ops++;
                    posted_ns[s] = now;
                    post_raid_request_at(rq.get(), h->raid_local_buf, h->remote_base_addr, s,
                                         sample, static_cast<uint64_t>(s + 1));
                }
            }
            while (inflight > 0) {
                int n = rq->PollSendCompletions(inflight, wc);
                if (n < 0) die("raid PollSendCompletions drain");
                inflight -= n;
            }
        }
        double sec = static_cast<double>(now_ns() - t_start) / 1e9;
        std::printf(
            "PERF system=herd_varuna depth=%d ops=%lu seconds=%.6f kops=%.3f "
            "p25_ns=%lu p50_ns=%lu p75_ns=%lu p99_ns=%lu\n",
            depth, static_cast<unsigned long>(ops), sec, ops / sec / 1000.0,
            static_cast<unsigned long>(percentile(lat, 25)),
            static_cast<unsigned long>(percentile(lat, 50)),
            static_cast<unsigned long>(percentile(lat, 75)),
            static_cast<unsigned long>(percentile(lat, 99)));
        std::fflush(stdout);
    }

    send_line(h->fd, "QUIT\n");
}

struct Tally {
    int trials = 0;
    int correct = 0;
    int duplicate = 0;
    int lost = 0;
    int mismatch = 0;
};

void note_outcome(Tally *t, uint64_t delta, uint64_t seen, uint64_t token) {
    t->trials++;
    if (delta == 0) {
        t->lost++;
    } else if (delta == 1 && seen == token) {
        t->correct++;
    } else if (delta == 1) {
        t->mismatch++;
    } else {
        t->duplicate++;
    }
}

uint64_t read_remote_u64(raid::core::LogicalQueue *probe_q, uint64_t offset) {
    uint64_t val = 0;
    if (!probe_q->Read(&val, offset, sizeof(val)).ok()) {
        std::fprintf(stderr, "probe_q Read failed\n");
        std::exit(1);
    }
    return val;
}

void run_correct(const char *ip, int port, const char *dev, int trials) {
    auto h = connect_harness(ip, port, dev, dev, raid::core::DcBridgeMode::kAlways);
    std::shared_ptr<raid::core::LogicalQueue> probe_q;
    if (!h->raid_node->OpenQueue(h->peer_id, &probe_q).ok() || !probe_q) {
        die("OpenQueue probe_q");
    }

    const char *names[] = {"herd_native", "herd_blind", "herd_varuna"};
    std::printf("CORRECT_BURST slots=%d\n", kBurst);

    for (int policy = 0; policy < 3; policy++) {
        Tally tally;
        for (int trial = 0; trial < trials; trial++) {
            uint64_t before[kBurst];
            uint64_t tokens[kBurst];
            for (int s = 0; s < kBurst; s++) {
                before[s] = read_remote_u64(probe_q.get(), field_off(s, offsetof(Slot, exec)));
                tokens[s] = static_cast<uint64_t>(policy + 1) * 10000000ull +
                            static_cast<uint64_t>(trial) * static_cast<uint64_t>(kBurst) +
                            static_cast<uint64_t>(s + 1);
            }
            int split = (trial % (kBurst - 1)) + 1;

            if (policy == 0) {
                for (int s = 0; s < split; s++) {
                    post_native_request_at(&h->primary, s, make_put(tokens[s]));
                }
                spin_ns(30000);
                qp_to_err(&h->primary);
                for (int s = split; s < kBurst; s++) {
                    post_native_request_at(&h->primary, s, make_put(tokens[s]));
                }
                drain_native_cq(&h->primary);
                spin_ns(300000);
                reconnect_native_primary(h.get());
            } else {
                std::shared_ptr<raid::core::LogicalQueue> q;
                if (!h->raid_node->OpenQueue(h->peer_id, &q).ok() || !q) {
                    die("OpenQueue test q");
                }
                q->SetBlindRetransmit(policy == 1);

                for (int s = 0; s < split; s++) {
                    post_raid_request_at(q.get(), h->raid_local_buf, h->remote_base_addr, s,
                                         make_put(tokens[s]), static_cast<uint64_t>(s + 1));
                }
                spin_ns(50000);
                q->InjectRcErrorForTest();
                for (int s = split; s < kBurst; s++) {
                    post_raid_request_at(q.get(), h->raid_local_buf, h->remote_base_addr, s,
                                         make_put(tokens[s]), static_cast<uint64_t>(s + 1));
                }
                spin_ns(200000);
                int completed = 0;
                uint64_t wait_t0 = now_ns();
                while (completed < kBurst) {
                    ibv_wc wc{};
                    int n = q->PollSendCompletion(&wc);
                    if (n < 0) die("PollSendCompletion in run_correct");
                    if (n > 0) ++completed;
                    if (now_ns() - wait_t0 > 3000000000ull) die("run_correct timeout");
                }
                spin_ns(250000);
            }

            for (int s = 0; s < kBurst; s++) {
                uint64_t after = read_remote_u64(probe_q.get(), field_off(s, offsetof(Slot, exec)));
                uint64_t seen = read_remote_u64(probe_q.get(), field_off(s, offsetof(Slot, seen)));
                uint64_t delta = after >= before[s] ? after - before[s] : 0;
                note_outcome(&tally, delta, seen, tokens[s]);
            }
        }
        std::printf("CORRECT system=%s trials=%d correct=%d duplicate=%d lost=%d mismatch=%d\n",
                    names[policy], tally.trials, tally.correct, tally.duplicate, tally.lost,
                    tally.mismatch);
        std::fflush(stdout);
    }
    send_line(h->fd, "QUIT\n");
}

void run_timeline(const char *ip,
                  int port,
                  const char *primary_dev,
                  const char *backup_dev,
                  int record_ms,
                  int fail_ms,
                  const char *mode) {
    const bool rc_rebuild = std::strcmp(mode, "rc_rebuild") == 0;
    const auto dc_mode = rc_rebuild ? raid::core::DcBridgeMode::kDisabled
                                    : raid::core::DcBridgeMode::kAlways;
    auto h = connect_harness(ip, port, primary_dev, backup_dev, dc_mode);

    auto block_primary = std::make_shared<std::atomic<bool>>(false);
    auto base_pol = raid::core::PreferSameRailPolicy();
    raid::core::RoutingPolicy pol = base_pol;
    pol.allow_path = [block_primary](const raid::core::NicDesc &local,
                                     const raid::core::NicDesc &remote) {
        if (block_primary->load(std::memory_order_acquire) && local.nic_id == 0) {
            return false;
        }
        return local.rail_id == remote.rail_id;
    };
    h->raid_node->SetRoutingPolicy(pol);

    std::shared_ptr<raid::core::LogicalQueue> q;
    if (!h->raid_node->OpenQueue(h->peer_id, &q).ok() || !q) {
        die("OpenQueue timeline");
    }

    HerdRequest sample = make_put(1);
    ibv_wc wc{};
    for (int i = 0; i < 1000; i++) {
        post_raid_request_at(q.get(), h->raid_local_buf, h->remote_base_addr, 0, sample, 1);
        (void)q->PollTillCompletion(&wc);
    }

    const uint64_t bucket_ns = 100000ull;
    const uint64_t record_ns = static_cast<uint64_t>(record_ms) * 1000000ull;
    const uint64_t fail_ns = static_cast<uint64_t>(fail_ms) * 1000000ull;
    const int bins_n = static_cast<int>(record_ns / bucket_ns);
    std::vector<int> bins(static_cast<size_t>(bins_n), 0);

    auto mark = [&](uint64_t t0, uint64_t t) {
        if (t < t0 || t - t0 >= record_ns) return;
        size_t bin = static_cast<size_t>((t - t0) / bucket_ns);
        if (bin < bins.size()) bins[bin]++;
    };

    uint64_t t0 = now_ns();
    uint64_t recovery_ns = 0;
    bool failed = false;
    uint64_t token = 10;

    while (now_ns() - t0 < record_ns) {
        token++;
        HerdRequest put = make_put(token);
        if (!failed && now_ns() - t0 >= fail_ns) {
            post_raid_request_at(q.get(), h->raid_local_buf, h->remote_base_addr, 0, put, 1);
            block_primary->store(true, std::memory_order_release);
            q->InjectRcErrorForTest();
            uint64_t t_fail = now_ns();
            (void)q->PollTillCompletion(&wc);
            uint64_t t_resolved = now_ns();
            recovery_ns = t_resolved - t_fail;
            mark(t0, t_resolved);
            failed = true;
            continue;
        }
        post_raid_request_at(q.get(), h->raid_local_buf, h->remote_base_addr, 0, put, 1);
        (void)q->PollTillCompletion(&wc);
        mark(t0, now_ns());
    }

    const auto qst = q->GetStats();
    std::printf(
        "TIMELINE_DONE mode=%s end_tier=%s epoch=%lu rc_ops=%lu dc_ops=%lu tcp_ops=%lu "
        "failovers=%lu rebalances=%lu\n",
        mode, raid::core::TransportTierName(q->CurrentTier()),
        static_cast<unsigned long>(q->CurrentEpoch()),
        static_cast<unsigned long>(qst.ops_rdma_rc),
        static_cast<unsigned long>(qst.ops_rdma_dc),
        static_cast<unsigned long>(qst.ops_tcp),
        static_cast<unsigned long>(qst.failovers),
        static_cast<unsigned long>(qst.rebalances));
    std::printf("TIMELINE_META mode=%s bucket_us=100 fail_us=%d recovery_us=%.3f record_us=%d\n",
                mode, fail_ms * 1000, recovery_ns / 1000.0, record_ms * 1000);
    for (int i = 0; i < bins_n; i++) {
        double kops = bins[static_cast<size_t>(i)] / (bucket_ns / 1e9) / 1000.0;
        std::printf("TIMELINE_ROW mode=%s t_us=%d kops=%.3f\n", mode, i * 100, kops);
    }
    std::fflush(stdout);
    send_line(h->fd, "QUIT\n");
}

void run_scale(const char *ip,
               int port,
               const char *dev,
               double seconds,
               int num_qps,
               int depth,
               const char *which_sys,
               const char *backup_dev) {
    if (num_qps < 1) num_qps = 1;
    if (num_qps > 24) num_qps = 24;
    if (depth < 1) depth = 1;
    if (depth > kBurst) depth = kBurst;

    auto h = connect_harness(ip, port, dev, backup_dev, raid::core::DcBridgeMode::kAlways);
    if (backup_dev != nullptr && std::strcmp(dev, backup_dev) != 0) {
        raid::core::RoutingPolicy stripe_pol =
            raid::core::StrictRailPolicy(raid::core::RebalanceMode::kSticky);
        stripe_pol.select_path = [](const std::vector<raid::core::PathCandidate> &candidates,
                                    raid::core::PathId current,
                                    uint64_t flow_key) -> raid::core::PathId {
            std::vector<raid::core::PathId> same_rail;
            for (const auto &c : candidates) {
                if (c.IsUsableRdma() && c.IsSameRail()) {
                    if (c.path == current) return current;
                    same_rail.push_back(c.path);
                }
            }
            if (same_rail.empty()) return raid::core::PathId{};
            std::sort(same_rail.begin(), same_rail.end(),
                      [](const raid::core::PathId &a, const raid::core::PathId &b) {
                          return a.local_nic < b.local_nic;
                      });
            const size_t idx = static_cast<size_t>((flow_key & 0xFFFFFFFFu) - 1u) % same_rail.size();
            return same_rail[idx];
        };
        h->raid_node->SetRoutingPolicy(std::move(stripe_pol));
    }

    send_line(h->fd, "SHARDS\n");
    char shard_resp[32]{};
    recv_line(h->fd, shard_resp, sizeof(shard_resp));
    unsigned server_shards = 0;
    (void)std::sscanf(shard_resp, "SHARDS %u", &server_shards);

    std::vector<NativeConn> extra_native;
    std::vector<NativeConn *> native_qps;
    native_qps.push_back(&h->primary);
    if (num_qps > 1) {
        char cmd[32];
        std::snprintf(cmd, sizeof(cmd), "SCALE %d\n", num_qps);
        send_line(h->fd, cmd);
        extra_native.reserve(static_cast<size_t>(num_qps - 1));
        for (int qi = 1; qi < num_qps; qi++) {
            NativeConn ec = open_native_conn(dev, nullptr, 4096);
            ec.fd = h->fd;
            handshake(&ec, local_exch(ec, static_cast<uint32_t>(200 + qi), 0));
            extra_native.push_back(ec);
        }
        char scaled[16]{};
        recv_line(h->fd, scaled, sizeof(scaled));
        if (std::strcmp(scaled, "SCALED") != 0) {
            std::fprintf(stderr, "SCALE failed: %s\n", scaled);
            std::exit(1);
        }
        for (auto &ec : extra_native) {
            native_qps.push_back(&ec);
        }
    }

    std::vector<std::shared_ptr<raid::core::LogicalQueue>> rqs;
    if (!h->raid_node->OpenQueueBatch(h->peer_id, static_cast<size_t>(num_qps), &rqs).ok() ||
        static_cast<int>(rqs.size()) != num_qps) {
        std::fprintf(stderr, "OpenQueueBatch(%d) failed\n", num_qps);
        std::exit(1);
    }

    HerdRequest sample = make_put(1);
    for (int qi = 0; qi < num_qps; qi++) {
        void *raid_qbuf =
            static_cast<uint8_t *>(h->raid_local_buf) + static_cast<size_t>(qi) * kBurst * 64;
        const uint64_t raid_rbase =
            h->remote_base_addr + static_cast<uint64_t>(qi) * sizeof(Remote);
        for (int i = 0; i < 64; i++) {
            post_native_request_at(native_qps[static_cast<size_t>(qi)], 0, sample, 0);
            wait_native_cqes(native_qps[static_cast<size_t>(qi)], 1);
            post_raid_request_at(rqs[static_cast<size_t>(qi)].get(), raid_qbuf, raid_rbase, 0,
                                 sample, 1);
            ibv_wc wc{};
            (void)rqs[static_cast<size_t>(qi)]->PollTillCompletion(&wc);
        }
    }

    const bool do_native =
        (std::strcmp(which_sys, "both") == 0 || std::strcmp(which_sys, "native") == 0);
    const bool do_varuna =
        (std::strcmp(which_sys, "both") == 0 || std::strcmp(which_sys, "varuna") == 0);

    // 1. Multi-QP Native HERD (raw libibverbs RC WRITE)
    if (do_native) {
        std::atomic<int> ready{0};
        std::atomic<bool> start_flag{false};
        std::atomic<bool> stop_flag{false};
        std::vector<uint64_t> thread_ops(static_cast<size_t>(num_qps), 0);
        std::vector<std::vector<uint64_t>> thread_lats(static_cast<size_t>(num_qps));
        std::vector<std::thread> workers;
        workers.reserve(static_cast<size_t>(num_qps));

        for (int qi = 0; qi < num_qps; qi++) {
            workers.emplace_back([&, qi]() {
                pin_thread_to_cpu(qi % 16);
                NativeConn *nc = native_qps[static_cast<size_t>(qi)];
                auto &lats = thread_lats[static_cast<size_t>(qi)];
                lats.reserve(65536);

                ready.fetch_add(1, std::memory_order_acq_rel);
                while (!start_flag.load(std::memory_order_acquire)) {
                }

                uint64_t ops = 0;
                uint64_t posted_ns[kBurst]{};
                for (int s = 0; s < depth; s++) {
                    posted_ns[s] = now_ns();
                    post_native_request_at(nc, s, sample, static_cast<uint64_t>(s));
                }
                int inflight = depth;
                ibv_wc wcs[kBurst]{};
                while (inflight > 0) {
                    int n = ibv_poll_cq(nc->cq, depth, wcs);
                    if (n < 0) die("ibv_poll_cq scale native");
                    if (n == 0) continue;
                    const uint64_t done_ns = now_ns();
                    const bool keep_posting = !stop_flag.load(std::memory_order_relaxed);
                    for (int i = 0; i < n; i++) {
                        if (wcs[i].status != IBV_WC_SUCCESS) die("native scale wc err");
                        int s = static_cast<int>(wcs[i].wr_id);
                        if ((ops & 15u) == 0 && lats.size() < 65536) {
                            lats.push_back(done_ns - posted_ns[s]);
                        }
                        ops++;
                        inflight--;
                        if (keep_posting) {
                            posted_ns[s] = now_ns();
                            post_native_request_at(nc, s, sample, static_cast<uint64_t>(s));
                            inflight++;
                        }
                    }
                }
                thread_ops[static_cast<size_t>(qi)] = ops;
            });
        }

        while (ready.load(std::memory_order_acquire) < num_qps) {
        }
        const uint64_t t0 = now_ns();
        start_flag.store(true, std::memory_order_release);
        const uint64_t target_end = t0 + static_cast<uint64_t>(seconds * 1e9);
        while (now_ns() < target_end) {
            usleep(1000);
        }
        stop_flag.store(true, std::memory_order_release);
        for (auto &w : workers) w.join();
        const uint64_t elapsed_ns = now_ns() - t0;

        uint64_t sum_ops = 0;
        std::vector<uint64_t> all_lats;
        for (int qi = 0; qi < num_qps; qi++) {
            sum_ops += thread_ops[static_cast<size_t>(qi)];
            const auto &tl = thread_lats[static_cast<size_t>(qi)];
            all_lats.insert(all_lats.end(), tl.begin(), tl.end());
        }
        const double sec = static_cast<double>(elapsed_ns) / 1e9;
        const double kops = static_cast<double>(sum_ops) / sec / 1e3;
        const double mops = kops / 1e3;
        std::printf(
            "SCALE system=herd_native imm_shards=%u qps=%d depth=%d inflight=%d "
            "mops=%.4f kops=%.2f p50_ns=%lu p99_ns=%lu\n",
            server_shards, num_qps, depth, num_qps * depth, mops, kops,
            static_cast<unsigned long>(percentile(all_lats, 50)),
            static_cast<unsigned long>(percentile(all_lats, 99)));
        std::fflush(stdout);
    }

    // 2. Multi-QP R-AID HERD (LogicalQueue WRITE_WITH_IMM -> server sharded imm_cq pool)
    if (do_varuna) {
        std::atomic<int> ready{0};
        std::atomic<bool> start_flag{false};
        std::atomic<bool> stop_flag{false};
        std::vector<uint64_t> thread_ops(static_cast<size_t>(num_qps), 0);
        std::vector<std::vector<uint64_t>> thread_lats(static_cast<size_t>(num_qps));
        std::vector<std::thread> workers;
        workers.reserve(static_cast<size_t>(num_qps));

        for (int qi = 0; qi < num_qps; qi++) {
            workers.emplace_back([&, qi]() {
                pin_thread_to_cpu(qi % 16);
                raid::core::LogicalQueue *rq = rqs[static_cast<size_t>(qi)].get();
                void *qbuf = static_cast<uint8_t *>(h->raid_local_buf) +
                             static_cast<size_t>(qi) * kBurst * 64;
                const uint64_t rbase =
                    h->remote_base_addr + static_cast<uint64_t>(qi) * sizeof(Remote);
                auto &lats = thread_lats[static_cast<size_t>(qi)];
                lats.reserve(65536);

                ready.fetch_add(1, std::memory_order_acq_rel);
                while (!start_flag.load(std::memory_order_acquire)) {
                }

                uint64_t ops = 0;
                uint64_t posted_ns[kBurst]{};
                for (int s = 0; s < depth; s++) {
                    posted_ns[s] = now_ns();
                    post_raid_request_at(rq, qbuf, rbase, s, sample, static_cast<uint64_t>(s + 1));
                }
                int inflight = depth;
                ibv_wc wcs[kBurst]{};
                while (inflight > 0) {
                    int n = rq->PollSendCompletions(depth, wcs);
                    if (n <= 0) continue;
                    const uint64_t done_ns = now_ns();
                    const bool keep_posting = !stop_flag.load(std::memory_order_relaxed);
                    for (int i = 0; i < n; i++) {
                        int s = static_cast<int>(wcs[i].wr_id) - 1;
                        if (s >= 0 && s < depth && (ops & 15u) == 0 && lats.size() < 65536) {
                            lats.push_back(done_ns - posted_ns[s]);
                        }
                        ops++;
                        inflight--;
                        if (keep_posting && s >= 0 && s < depth) {
                            posted_ns[s] = now_ns();
                            post_raid_request_at(rq, qbuf, rbase, s, sample,
                                                 static_cast<uint64_t>(s + 1));
                            inflight++;
                        }
                    }
                }
                thread_ops[static_cast<size_t>(qi)] = ops;
            });
        }

        while (ready.load(std::memory_order_acquire) < num_qps) {
        }
        const uint64_t t0 = now_ns();
        start_flag.store(true, std::memory_order_release);
        const uint64_t target_end = t0 + static_cast<uint64_t>(seconds * 1e9);
        while (now_ns() < target_end) {
            usleep(1000);
        }
        stop_flag.store(true, std::memory_order_release);
        for (auto &w : workers) w.join();
        const uint64_t elapsed_ns = now_ns() - t0;

        uint64_t sum_ops = 0;
        std::vector<uint64_t> all_lats;
        for (int qi = 0; qi < num_qps; qi++) {
            sum_ops += thread_ops[static_cast<size_t>(qi)];
            const auto &tl = thread_lats[static_cast<size_t>(qi)];
            all_lats.insert(all_lats.end(), tl.begin(), tl.end());
        }
        const double sec = static_cast<double>(elapsed_ns) / 1e9;
        const double kops = static_cast<double>(sum_ops) / sec / 1e3;
        const double mops = kops / 1e3;
        std::printf(
            "SCALE system=herd_varuna imm_shards=%u qps=%d depth=%d inflight=%d "
            "mops=%.4f kops=%.2f p50_ns=%lu p99_ns=%lu\n",
            server_shards, num_qps, depth, num_qps * depth, mops, kops,
            static_cast<unsigned long>(percentile(all_lats, 50)),
            static_cast<unsigned long>(percentile(all_lats, 99)));
        std::fflush(stdout);
    }

    for (auto &ec : extra_native) {
        close_native_conn(&ec);
    }
    rqs.clear();
    send_line(h->fd, "QUIT\n");
}

}  // namespace

int main(int argc, char **argv) {
    if (argc < 5) {
        std::fprintf(stderr,
                     "usage: %s server|perf|scale|correct|timeline <ip> <port> <ib_dev> "
                     "[seconds|trials|record_ms fail_ms]\n",
                     argv[0]);
        return 1;
    }
    std::srand(1);
    int port = std::atoi(argv[3]);
    if (std::strcmp(argv[1], "server") == 0) {
        const char *backup_dev = argc >= 6 ? argv[5] : argv[4];
        serve(argv[2], port, argv[4], backup_dev);
        return 0;
    }
    if (std::strcmp(argv[1], "perf") == 0) {
        double seconds = argc >= 6 ? std::atof(argv[5]) : 1.0;
        int depth = argc >= 7 ? std::atoi(argv[6]) : 1;
        if (seconds < 0.05) seconds = 0.05;
        run_perf(argv[2], port, argv[4], seconds, depth);
        return 0;
    }
    if (std::strcmp(argv[1], "scale") == 0) {
        double seconds = argc >= 6 ? std::atof(argv[5]) : 1.0;
        int num_qps = argc >= 7 ? std::atoi(argv[6]) : 4;
        int depth = argc >= 8 ? std::atoi(argv[7]) : 16;
        const char *which_sys = argc >= 9 ? argv[8] : "both";
        const char *backup_dev = argc >= 10 ? argv[9] : argv[4];
        if (seconds < 0.1) seconds = 0.1;
        run_scale(argv[2], port, argv[4], seconds, num_qps, depth, which_sys, backup_dev);
        return 0;
    }
    if (std::strcmp(argv[1], "correct") == 0) {
        int trials = argc >= 6 ? std::atoi(argv[5]) : 800;
        if (trials < 1) trials = 1;
        run_correct(argv[2], port, argv[4], trials);
        return 0;
    }
    if (std::strcmp(argv[1], "timeline") == 0) {
        int record_ms = argc >= 6 ? std::atoi(argv[5]) : 30;
        int fail_ms = argc >= 7 ? std::atoi(argv[6]) : 10;
        const char *backup = argc >= 8 ? argv[7] : "mlx5_3";
        const char *mode = argc >= 9 ? argv[8] : "varuna";
        if (record_ms < fail_ms + 5) record_ms = fail_ms + 5;
        run_timeline(argv[2], port, argv[4], backup, record_ms, fail_ms, mode);
        return 0;
    }
    std::fprintf(stderr, "unknown mode %s\n", argv[1]);
    return 1;
}
