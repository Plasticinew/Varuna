// Steady-state one-sided overhead of native RC versus R-AID (`raid::core::LogicalQueue`).
//
// Each trial is one measurement window on an already-connected RC.
// Native (raw libibverbs RC QP) and R-AID (`raid::core::LogicalQueue`) run back to back
// inside the trial against the exact same 32 MiB remote region on the same NIC.
// Warmup completions are not recorded. One factor moves at a time:
//   pingpong   opcode, 8 bytes, one outstanding WR
//   latency    Read/Write size, one outstanding WR
//   bandwidth  Read/Write size, batch fixed at 16
//   depth      Read/Write batch, payload fixed at 4096 bytes
//   pattern    NCCL, batch, transaction, RPC at fixed shapes
//
// R-AID writes (`WRITE_WITH_IMM` or `OneSidedWitness`) record a completion witness; reads
// do not. `FAA` defaults to native 1-RTT hardware `FETCH_AND_ADD` (`FaaMode::kBlindRetransmit`,
// or 2-RTT `UID-CAS` when `RAID_FAA_CAS=1` / `kCasExactlyOnce` is enabled). Non-unique CAS
// (`0 -> 0`) uses R-AID's two-phase extended-status `UID-CAS` path. This process does not bring a link down.
//
//   Server: raid_micro --server <node1.json>
//   Client: raid_micro <node0.json> <target.json> [trials]

#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "raid/core/dc_bridge_mlx5.h"
#include "raid/core/node.h"
#include "raid/core/verbs_rc.h"
#include "raid/core/zqp_compat.h"

namespace {

constexpr int kMaxWr = 64;
constexpr size_t kAlloc = 32ull << 20;
constexpr uint16_t kNativePortOffset = 200;

std::atomic<bool> g_stop{false};
void handle_sig(int) { g_stop.store(true, std::memory_order_release); }

[[noreturn]] void die(const char *what) {
    std::fprintf(stderr, "raid_micro: %s\n", what);
    std::exit(1);
}

bool is_allowed_data_ip(const std::string &ip) {
    return ip == "127.0.0.1" || ip.rfind("10.10.1.", 0) == 0;
}

void validate_node_cfg(const raid::core::NodeConfig &cfg) {
    if (cfg.nics.empty()) {
        die("NodeConfig has no RDMA NICs");
    }
    for (const auto &nic : cfg.nics) {
        if (nic.eth_name == "enp1s0f0" || !is_allowed_data_ip(nic.ip)) {
            std::fprintf(stderr, "raid_micro: forbidden NIC/IP %s (%s)\n",
                         nic.eth_name.c_str(), nic.ip.c_str());
            std::exit(1);
        }
    }
}

bool parse_target_json(const std::string &path, std::string *ip_out, uint16_t *port_out) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) return false;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string s = ss.str();

    auto ip_key = s.find("\"target_ips\"");
    auto port_key = s.find("\"target_ports\"");
    if (ip_key == std::string::npos || port_key == std::string::npos) return false;

    auto lb1 = s.find('[', ip_key);
    auto q1 = s.find('"', lb1);
    auto q2 = s.find('"', q1 + 1);
    if (lb1 == std::string::npos || q1 == std::string::npos || q2 == std::string::npos) {
        return false;
    }
    *ip_out = s.substr(q1 + 1, q2 - q1 - 1);

    auto lb2 = s.find('[', port_key);
    if (lb2 == std::string::npos) return false;
    size_t pos = lb2 + 1;
    while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\n' || s[pos] == '\r' ||
                              s[pos] == '\t' || s[pos] == '"')) {
        ++pos;
    }
    *port_out = static_cast<uint16_t>(std::strtoul(s.c_str() + pos, nullptr, 10));
    return !ip_out->empty() && *port_out != 0;
}

struct Samples {
    std::vector<double> us;
    void add(double value) { us.push_back(value); }
    double pct(double p) const {
        if (us.empty()) return 0;
        std::vector<double> sorted = us;
        std::sort(sorted.begin(), sorted.end());
        size_t index = static_cast<size_t>((sorted.size() - 1) * p);
        return sorted[index];
    }
    double mean() const {
        if (us.empty()) return 0;
        double s = 0;
        for (double v : us) s += v;
        return s / static_cast<double>(us.size());
    }
    double sum() const {
        double total = 0;
        for (double v : us) total += v;
        return total;
    }
};

double now_us() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::micro>(clock::now().time_since_epoch()).count();
}

struct NativeExchWire {
    raid::core::QpEndpointInfo ep;
    uint64_t addr = 0;
    uint32_t rkey = 0;
};

void io_exact(int fd, void *buf, size_t n, bool write_mode) {
    uint8_t *p = static_cast<uint8_t *>(buf);
    size_t off = 0;
    while (off < n) {
        ssize_t r = write_mode ? ::send(fd, p + off, n - off, MSG_NOSIGNAL)
                               : ::recv(fd, p + off, n - off, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            die("native handshake socket IO failed");
        }
        off += static_cast<size_t>(r);
    }
}

struct NativeRcHandle {
    raid::core::LocalDeviceHandle dev;
    ibv_cq *cq = nullptr;
    ibv_qp *qp = nullptr;
    ibv_mr *mr = nullptr;
    void *buf = nullptr;
    uint64_t remote_addr = 0;
    uint32_t remote_rkey = 0;

    ~NativeRcHandle() {
        if (qp != nullptr) ibv_destroy_qp(qp);
        if (cq != nullptr) ibv_destroy_cq(cq);
        if (mr != nullptr) ibv_dereg_mr(mr);
        raid::core::CloseLocalDevice(&dev);
    }
};

std::unique_ptr<NativeRcHandle> create_native_rc(const raid::core::LocalNicConfig &nic_cfg,
                                                 void *buf,
                                                 size_t len,
                                                 uint32_t psn,
                                                 NativeExchWire *local_wire_out) {
    auto h = std::make_unique<NativeRcHandle>();
    if (!raid::core::OpenLocalDevice(nic_cfg, &h->dev).ok()) {
        die("OpenLocalDevice failed for native RC");
    }
    h->buf = buf;
    const int access = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ |
                       IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_ATOMIC;
    h->mr = ibv_reg_mr(h->dev.pd, buf, len, access);
    if (h->mr == nullptr) die("ibv_reg_mr failed for native RC");

    h->cq = ibv_create_cq(h->dev.ctx, 512, nullptr, nullptr, 0);
    if (h->cq == nullptr) die("ibv_create_cq failed for native RC");

    raid::core::RcQpCreateAttrs cattrs{};
    cattrs.max_send_wr = 512;
    cattrs.max_recv_wr = 256;
    if (!raid::core::CreateFullDuplexRcQp(h->dev.pd, h->cq, h->cq, cattrs, &h->qp).ok() ||
        !raid::core::TransitionRcQpToInit(h->qp, h->dev.desc.port_num).ok()) {
        die("CreateFullDuplexRcQp/Init failed for native RC");
    }

    local_wire_out->ep.qpn = h->qp->qp_num;
    local_wire_out->ep.psn = psn & 0xFFFFFFu;
    local_wire_out->ep.lid = h->dev.desc.lid;
    local_wire_out->ep.port_num = h->dev.desc.port_num;
    local_wire_out->ep.gid_index = h->dev.desc.gid_index;
    local_wire_out->ep.mtu = h->dev.desc.mtu;
    local_wire_out->ep.gid = h->dev.desc.gid;
    local_wire_out->addr = reinterpret_cast<uint64_t>(buf);
    local_wire_out->rkey = h->mr->rkey;
    return h;
}

void connect_native_rc(NativeRcHandle *h,
                       const NativeExchWire &local_wire,
                       const NativeExchWire &remote_wire) {
    if (!raid::core::TransitionRcQpToRtr(h->qp, local_wire.ep, remote_wire.ep).ok()) {
        die("TransitionRcQpToRtr failed for native RC");
    }
    raid::core::RcQpRtsAttrs rts{};
    rts.sq_psn = local_wire.ep.psn;
    rts.timeout = 14;
    rts.retry_cnt = 7;
    rts.rnr_retry = 7;
    if (!raid::core::TransitionRcQpToRts(h->qp, rts).ok()) {
        die("TransitionRcQpToRts failed for native RC");
    }
    h->remote_addr = remote_wire.addr;
    h->remote_rkey = remote_wire.rkey;
}

int run_server(const char *server_json) {
    std::signal(SIGINT, handle_sig);
    std::signal(SIGTERM, handle_sig);

    raid::core::EnableMlx5DcBridgePlugin();
    raid::core::NodeConfig cfg{};
    if (!raid::core::LoadNodeConfigFromZqpJson(server_json, &cfg).ok()) {
        die("LoadNodeConfigFromZqpJson(server) failed");
    }
    validate_node_cfg(cfg);
    cfg.dc_bridge.mode = raid::core::DcBridgeMode::kAlways;

    void *shared_buf = nullptr;
    if (posix_memalign(&shared_buf, 4096, kAlloc) != 0 || shared_buf == nullptr) {
        die("posix_memalign(server)");
    }
    std::memset(shared_buf, 0, kAlloc);

    std::unique_ptr<raid::core::Node> node;
    if (!raid::core::Node::Create(cfg, &node).ok()) {
        die("Node::Create(server) failed");
    }
    raid::MemRegion mr{};
    if (!node->RegisterMemory(shared_buf, kAlloc, &mr).ok() || !node->Start().ok()) {
        die("Node::Start(server) failed");
    }

    const std::string bind_ip = cfg.nics[0].ip;
    const uint16_t native_port = static_cast<uint16_t>(cfg.nics[0].ctrl_port + kNativePortOffset);

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) die("server socket");
    int one = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(native_port);
    inet_pton(AF_INET, bind_ip.c_str(), &addr.sin_addr);
    if (::bind(listen_fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd, 4) != 0) {
        die("server bind/listen");
    }

    std::printf("RAID_MICRO_SERVER_READY ip=%s raid_port=%u native_port=%u\n",
                bind_ip.c_str(), static_cast<unsigned>(cfg.nics[0].ctrl_port),
                static_cast<unsigned>(native_port));
    std::fflush(stdout);

    while (!g_stop.load(std::memory_order_acquire)) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listen_fd, &rfds);
        timeval tv{0, 200000};
        int sel = ::select(listen_fd + 1, &rfds, nullptr, nullptr, &tv);
        if (sel <= 0) continue;

        int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) continue;
        setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        NativeExchWire srv_wire{};
        auto native_rc = create_native_rc(cfg.nics[0], shared_buf, kAlloc, 0x12345u, &srv_wire);
        NativeExchWire cli_wire{};
        io_exact(cfd, &cli_wire, sizeof(cli_wire), false);
        connect_native_rc(native_rc.get(), srv_wire, cli_wire);
        io_exact(cfd, &srv_wire, sizeof(srv_wire), true);

        // Hold native_rc open until client finishes all trials and closes `cfd`.
        char done_byte = 0;
        while (!g_stop.load(std::memory_order_acquire)) {
            ssize_t n = ::recv(cfd, &done_byte, 1, 0);
            if (n <= 0) break;
        }
        ::close(cfd);
    }

    ::close(listen_fd);
    (void)node->UnregisterMemory(mr);
    node->Stop();
    node.reset();
    std::free(shared_buf);
    return 0;
}

int poll_one(ibv_cq *cq) {
    ibv_wc wc{};
    double start = now_us();
    while (true) {
        int n = ibv_poll_cq(cq, 1, &wc);
        if (n < 0) return -1;
        if (n > 0) return wc.status == IBV_WC_SUCCESS ? 0 : -1;
        if (now_us() - start > 2000000.0) return -1;
    }
}

struct Chain {
    ibv_send_wr wr[kMaxWr]{};
    ibv_sge sge[kMaxWr]{};
    int n = 0;
};

void link_chain(Chain *chain) {
    for (int i = 0; i < chain->n; i++) {
        chain->wr[i].next = (i + 1 < chain->n) ? &chain->wr[i + 1] : nullptr;
        chain->wr[i].sg_list = &chain->sge[i];
        chain->wr[i].num_sge = 1;
        chain->wr[i].wr_id = 1;
        chain->wr[i].send_flags = (i + 1 == chain->n) ? IBV_SEND_SIGNALED : 0;
    }
}

Chain make_rw(bool write, void *local, uint32_t lkey, uint64_t remote, uint32_t rkey, int n, size_t size) {
    Chain chain;
    chain.n = n;
    for (int i = 0; i < n; i++) {
        uint64_t off = static_cast<uint64_t>(i) * size;
        chain.sge[i].addr = reinterpret_cast<uint64_t>(local) + off;
        chain.sge[i].length = static_cast<uint32_t>(size);
        chain.sge[i].lkey = lkey;
        chain.wr[i].opcode = write ? IBV_WR_RDMA_WRITE : IBV_WR_RDMA_READ;
        chain.wr[i].wr.rdma.remote_addr = remote + off;
        chain.wr[i].wr.rdma.rkey = rkey;
    }
    link_chain(&chain);
    return chain;
}

Chain make_cas(void *local, uint32_t lkey, uint64_t remote, uint32_t rkey) {
    Chain chain;
    chain.n = 1;
    chain.sge[0].addr = reinterpret_cast<uint64_t>(local);
    chain.sge[0].length = 8;
    chain.sge[0].lkey = lkey;
    chain.wr[0].opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
    chain.wr[0].wr.atomic.remote_addr = remote;
    chain.wr[0].wr.atomic.rkey = rkey;
    chain.wr[0].wr.atomic.compare_add = 0;
    chain.wr[0].wr.atomic.swap = 0;
    link_chain(&chain);
    return chain;
}

Chain make_faa(void *local, uint32_t lkey, uint64_t remote, uint32_t rkey) {
    Chain chain;
    chain.n = 1;
    chain.sge[0].addr = reinterpret_cast<uint64_t>(local);
    chain.sge[0].length = 8;
    chain.sge[0].lkey = lkey;
    chain.wr[0].opcode = IBV_WR_ATOMIC_FETCH_AND_ADD;
    chain.wr[0].wr.atomic.remote_addr = remote;
    chain.wr[0].wr.atomic.rkey = rkey;
    chain.wr[0].wr.atomic.compare_add = 1;
    link_chain(&chain);
    return chain;
}

Chain make_txn(void *local, uint32_t lkey, uint64_t remote, uint32_t rkey) {
    Chain chain;
    chain.n = 4;
    chain.sge[0].addr = reinterpret_cast<uint64_t>(local);
    chain.sge[0].length = 8;
    chain.sge[0].lkey = lkey;
    chain.wr[0].opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
    chain.wr[0].wr.atomic.remote_addr = remote;
    chain.wr[0].wr.atomic.rkey = rkey;
    chain.wr[0].wr.atomic.compare_add = 0;
    chain.wr[0].wr.atomic.swap = 0;
    for (int i = 1; i < 4; i++) {
        uint64_t off = 4096ull * static_cast<uint64_t>(i);
        chain.sge[i].addr = reinterpret_cast<uint64_t>(local) + off;
        chain.sge[i].length = 64;
        chain.sge[i].lkey = lkey;
        chain.wr[i].opcode = IBV_WR_RDMA_READ;
        chain.wr[i].wr.rdma.remote_addr = remote + off;
        chain.wr[i].wr.rdma.rkey = rkey;
    }
    link_chain(&chain);
    return chain;
}

struct Ends {
    void *local = nullptr;
    int native_fd = -1;
    std::unique_ptr<NativeRcHandle> native_rc;
    raid::MemRegion raid_mr{};
    std::unique_ptr<raid::core::Node> raid_node;
    std::shared_ptr<raid::core::LogicalQueue> raid_q;
    uint64_t remote = 0;
    uint32_t rkey = 0;

    ~Ends() {
        raid_q.reset();
        if (raid_node) {
            (void)raid_node->UnregisterMemory(raid_mr);
            raid_node->Stop();
            raid_node.reset();
        }
        native_rc.reset();
        if (native_fd >= 0) ::close(native_fd);
        if (local != nullptr) std::free(local);
    }
};

int post_native(Ends *ends, Chain *chain) {
    ibv_send_wr *bad = nullptr;
    if (ibv_post_send(ends->native_rc->qp, chain->wr, &bad) != 0) {
        return -1;
    }
    return poll_one(ends->native_rc->cq);
}

int post_raid(Ends *ends, Chain *chain) {
    ibv_send_wr *bad = nullptr;
    if (!ends->raid_q->PostSendChain(chain->wr, &bad).ok()) {
        return -1;
    }
    ibv_wc wc{};
    return ends->raid_q->PollTillCompletion(&wc).ok() ? 0 : -1;
}

void emit(const char *kind, const char *op, const char *system, size_t bytes, int batch, int trial,
          const Samples &samples, double payload_bytes) {
    double total_us = samples.sum();
    double gbps = 0;
    double kops = 0;
    if (total_us > 0) {
        kops = static_cast<double>(samples.us.size()) * batch * 1000.0 / total_us;
        gbps = payload_bytes * 8.0 / total_us / 1000.0;
    }
    std::printf(
        "RESULT kind=%s op=%s system=%s bytes=%zu batch=%d trial=%d n=%zu "
        "p25_us=%.3f p50_us=%.3f p75_us=%.3f p99_us=%.3f mean_us=%.3f kops=%.3f gbps=%.4f\n",
        kind, op, system, bytes, batch, trial, samples.us.size(), samples.pct(0.25), samples.pct(0.50),
        samples.pct(0.75), samples.pct(0.99), samples.mean(), kops, gbps);
    std::fflush(stdout);
}

void run_repeat(const char *kind, const char *op, const char *system, size_t bytes, int batch, int warmup, int iters,
                double payload_per_iter, Chain chain, Ends *ends, bool raid_mode, int trial) {
    link_chain(&chain);
    for (int i = 0; i < warmup; i++) {
        int rc = raid_mode ? post_raid(ends, &chain) : post_native(ends, &chain);
        if (rc != 0) die("warmup post failed");
    }
    Samples samples;
    samples.us.reserve(static_cast<size_t>(iters));
    for (int i = 0; i < iters; i++) {
        double t0 = now_us();
        int rc = raid_mode ? post_raid(ends, &chain) : post_native(ends, &chain);
        double t1 = now_us();
        if (rc != 0) die("measured post failed");
        samples.add(t1 - t0);
    }
    emit(kind, op, system, bytes, batch, trial, samples, payload_per_iter * iters);
}

std::unique_ptr<Ends> connect_all(const char *local_cfg, const char *remote_cfg) {
    raid::core::EnableMlx5DcBridgePlugin();
    raid::core::NodeConfig cfg{};
    if (!raid::core::LoadNodeConfigFromZqpJson(local_cfg, &cfg).ok()) {
        die("LoadNodeConfigFromZqpJson(client) failed");
    }
    validate_node_cfg(cfg);
    cfg.dc_bridge.mode = raid::core::DcBridgeMode::kAlways;

    std::string target_ip;
    uint16_t target_port = 0;
    if (!parse_target_json(remote_cfg, &target_ip, &target_port) || !is_allowed_data_ip(target_ip)) {
        die("invalid or forbidden target.json");
    }

    auto ends = std::make_unique<Ends>();
    if (posix_memalign(&ends->local, 4096, kAlloc) != 0 || ends->local == nullptr) {
        die("posix_memalign(client)");
    }
    std::memset(ends->local, 0, kAlloc);

    if (!raid::core::Node::Create(cfg, &ends->raid_node).ok()) {
        die("Node::Create(client) failed");
    }
    ends->raid_node->UseEphemeralControlPorts();
    if (!ends->raid_node->RegisterMemory(ends->local, kAlloc, &ends->raid_mr).ok() ||
        !ends->raid_node->Start().ok()) {
        die("Node::Start(client) failed");
    }

    raid::core::NodeId peer_id = 0;
    uint64_t raid_remote_addr = 0;
    uint32_t raid_remote_rkey = 0;
    if (!ends->raid_node->ConnectPeer(target_ip, target_port, &peer_id).ok() ||
        !ends->raid_node->GetPeerDefaultRegion(peer_id, &raid_remote_addr, &raid_remote_rkey) ||
        !ends->raid_node->OpenQueue(peer_id, &ends->raid_q).ok()) {
        die("raid ConnectPeer/OpenQueue failed");
    }

    ends->native_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (ends->native_fd < 0) die("client native socket");
    int one = 1;
    setsockopt(ends->native_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    sockaddr_in saddr{};
    saddr.sin_family = AF_INET;
    saddr.sin_port = htons(static_cast<uint16_t>(target_port + kNativePortOffset));
    inet_pton(AF_INET, target_ip.c_str(), &saddr.sin_addr);
    if (::connect(ends->native_fd, reinterpret_cast<sockaddr *>(&saddr), sizeof(saddr)) != 0) {
        die("client native connect");
    }

    NativeExchWire cli_wire{};
    ends->native_rc = create_native_rc(cfg.nics[0], ends->local, kAlloc, 0x54321u, &cli_wire);
    io_exact(ends->native_fd, &cli_wire, sizeof(cli_wire), true);
    NativeExchWire srv_wire{};
    io_exact(ends->native_fd, &srv_wire, sizeof(srv_wire), false);
    connect_native_rc(ends->native_rc.get(), cli_wire, srv_wire);

    ends->remote = srv_wire.addr;
    ends->rkey = srv_wire.rkey;
    return ends;
}

void cell(Ends *ends, int trial, const char *kind, const char *op, size_t bytes, int batch, int warmup, int iters,
          double payload_per_iter, Chain chain) {
    run_repeat(kind, op, "native", bytes, batch, warmup, iters, payload_per_iter, chain, ends, false, trial);
    run_repeat(kind, op, "raid", bytes, batch, warmup, iters, payload_per_iter, chain, ends, true, trial);
}

void measure(Ends *ends, int trial) {
    void *local = ends->local;
    uint32_t lkey = ends->native_rc->mr->lkey;
    uint64_t remote = ends->remote;
    uint32_t rkey = ends->rkey;

    cell(ends, trial, "pingpong", "READ", 8, 1, 200, 3000, 8, make_rw(false, local, lkey, remote, rkey, 1, 8));
    cell(ends, trial, "pingpong", "WRITE", 8, 1, 200, 3000, 8, make_rw(true, local, lkey, remote, rkey, 1, 8));
    cell(ends, trial, "pingpong", "CAS", 8, 1, 200, 3000, 8, make_cas(local, lkey, remote, rkey));
    cell(ends, trial, "pingpong", "FAA", 8, 1, 200, 3000, 8, make_faa(local, lkey, remote + 64, rkey));

    const size_t lat_sizes[] = {8, 64, 256, 1024, 4096, 16384, 65536};
    for (size_t size : lat_sizes) {
        int iters = size >= 16384 ? 500 : 1000;
        double payload = static_cast<double>(size);
        cell(ends, trial, "latency", "READ", size, 1, 50, iters, payload,
             make_rw(false, local, lkey, remote, rkey, 1, size));
        cell(ends, trial, "latency", "WRITE", size, 1, 50, iters, payload,
             make_rw(true, local, lkey, remote, rkey, 1, size));
    }

    const size_t bw_sizes[] = {64, 256, 1024, 4096, 16384, 65536, 262144, 1048576};
    for (size_t size : bw_sizes) {
        int iters = size >= 262144 ? 24 : size >= 16384 ? 48 : 80;
        double payload = static_cast<double>(size) * 16.0;
        cell(ends, trial, "bandwidth", "READ", size, 16, 8, iters, payload,
             make_rw(false, local, lkey, remote, rkey, 16, size));
        cell(ends, trial, "bandwidth", "WRITE", size, 16, 8, iters, payload,
             make_rw(true, local, lkey, remote, rkey, 16, size));
    }

    const int depths[] = {1, 4, 16, 64};
    for (int depth : depths) {
        int iters = depth >= 64 ? 60 : 80;
        double payload = 4096.0 * static_cast<double>(depth);
        cell(ends, trial, "depth", "READ", 4096, depth, 8, iters, payload,
             make_rw(false, local, lkey, remote, rkey, depth, 4096));
        cell(ends, trial, "depth", "WRITE", 4096, depth, 8, iters, payload,
             make_rw(true, local, lkey, remote, rkey, depth, 4096));
    }

    cell(ends, trial, "pattern", "NCCL", 8, 1, 100, 3000, 8, make_rw(true, local, lkey, remote, rkey, 1, 8));
    cell(ends, trial, "pattern", "batch", 64ull * 4096, 64, 20, 120, 64.0 * 4096,
         make_rw(true, local, lkey, remote, rkey, 64, 4096));
    cell(ends, trial, "pattern", "transaction", 8 + 3 * 64, 4, 50, 1500, static_cast<double>(8 + 3 * 64),
         make_txn(local, lkey, remote + (1ull << 20), rkey));
    cell(ends, trial, "pattern", "RPC", 64, 1, 100, 3000, 64, make_rw(true, local, lkey, remote, rkey, 1, 64));
}

}  // namespace

int main(int argc, char **argv) {
    if (argc >= 3 && std::strcmp(argv[1], "--server") == 0) {
        return run_server(argv[2]);
    }
    if (argc < 3) {
        std::fprintf(stderr, "Usage: %s <local.json> <target.json> [trials]\n"
                             "       %s --server <server.json>\n",
                     argv[0], argv[0]);
        return 1;
    }
    int trials = 10;
    if (argc >= 4) {
        trials = std::atoi(argv[3]);
        if (trials < 1) {
            std::fprintf(stderr, "trials must be >= 1\n");
            return 1;
        }
    }
    auto ends = connect_all(argv[1], argv[2]);
    std::printf("CONNECTED runtime=raid_core remote=0x%lx rkey=%u trials=%d\n",
                static_cast<unsigned long>(ends->remote), ends->rkey, trials);
    std::fflush(stdout);
    for (int trial = 1; trial <= trials; ++trial) {
        std::printf("TRIAL %d/%d\n", trial, trials);
        std::fflush(stdout);
        measure(ends.get(), trial);
    }
    std::printf("DONE\n");
    return 0;
}
