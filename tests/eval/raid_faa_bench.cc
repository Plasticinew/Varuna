// Performance benchmark comparing Native RDMA FAA against R-AID's FAA implementations:
//   1. native_rdma_faa      : Raw libibverbs RC QP `IBV_WR_ATOMIC_FETCH_AND_ADD`
//   2. raid_faa_blind_chain : R-AID `LogicalQueue::PostSendChain` (`FaaMode::kBlindRetransmit`)
//   3. raid_faa_blind_api   : R-AID `LogicalQueue::FetchAndAddBlind` (`FaaMode::kBlindRetransmit`)
//   4. raid_faa_cas         : R-AID `LogicalQueue::FetchAndAddCas` (`FaaMode::kCasExactlyOnce`)
//   5. raid_faa_tcp         : R-AID Two-Sided TCP FAA (`TransportPolicy::kForceTcp`, old baseline)
//
// All benchmark traffic runs strictly on the experimental data-plane NICs (`10.10.1.0/24` or
// `127.0.0.1`), NEVER on cluster management NICs (`enp1s0f0`, `128.110.x.x`).
//
// Usage:
//   Server (node-1): raid_faa_bench --server <ip> <raid_port> <mlx_dev> <eth_name>
//   Client (node-0): raid_faa_bench --client <local_ip> <local_mlx> <local_eth>
//                                   <remote_ip> <remote_raid_port> [--trials 3] [--csv out.csv]

#include <arpa/inet.h>
#include <csignal>
#include <infiniband/verbs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "raid/core/dc_bridge_mlx5.h"
#include "raid/core/node.h"
#include "raid/core/verbs_rc.h"

namespace {

constexpr size_t kAllocBytes = 32ull << 20;  // 32 MiB shared remote MR
constexpr int kMaxThreads = 8;
constexpr int kMaxPipelineDepth = 32;
constexpr uint16_t kNativePortOffset = 200;

std::atomic<bool> g_stop{false};
void HandleSignal(int) { g_stop.store(true, std::memory_order_release); }

[[noreturn]] void Die(const char* msg) {
    std::fprintf(stderr, "raid_faa_bench FATAL: %s\n", msg);
    std::exit(1);
}

bool IsAllowedDataIp(const std::string& ip) {
    return ip == "127.0.0.1" || ip.rfind("10.10.1.", 0) == 0;
}

void ValidateEndpoint(const std::string& ip, const std::string& eth) {
    if (!IsAllowedDataIp(ip) || eth == "enp1s0f0") {
        std::fprintf(stderr,
                     "raid_faa_bench: FORBIDDEN management NIC/IP (%s / %s). "
                     "Use experimental 10.10.1.x or 127.0.0.1 only.\n",
                     eth.c_str(), ip.c_str());
        std::exit(1);
    }
}

double NowUs() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::micro>(clock::now().time_since_epoch()).count();
}

void IoExact(int fd, void* buf, size_t n, bool write_mode) {
    auto* p = static_cast<uint8_t*>(buf);
    size_t off = 0;
    while (off < n) {
        ssize_t r = write_mode ? ::send(fd, p + off, n - off, MSG_NOSIGNAL)
                               : ::recv(fd, p + off, n - off, 0);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            Die("native handshake socket IO failed");
        }
        off += static_cast<size_t>(r);
    }
}

struct NativeExchWire {
    raid::core::QpEndpointInfo ep;
    uint64_t addr = 0;
    uint32_t rkey = 0;
};

struct NativeSharedDevice {
    raid::core::LocalDeviceHandle dev;
    ibv_mr* mr = nullptr;
    void* buf = nullptr;
    size_t len = 0;

    ~NativeSharedDevice() {
        if (mr != nullptr) ibv_dereg_mr(mr);
        raid::core::CloseLocalDevice(&dev);
    }
};

struct NativeRcQp {
    ibv_cq* cq = nullptr;
    ibv_qp* qp = nullptr;
    int ctrl_fd = -1;
    uint64_t remote_addr = 0;
    uint32_t remote_rkey = 0;

    ~NativeRcQp() {
        if (qp != nullptr) ibv_destroy_qp(qp);
        if (cq != nullptr) ibv_destroy_cq(cq);
        if (ctrl_fd >= 0) ::close(ctrl_fd);
    }
};

std::unique_ptr<NativeSharedDevice> OpenNativeSharedDevice(const raid::core::LocalNicConfig& nic,
                                                           void* buf,
                                                           size_t len) {
    auto d = std::make_unique<NativeSharedDevice>();
    if (!raid::core::OpenLocalDevice(nic, &d->dev).ok()) {
        Die("OpenLocalDevice failed for native RDMA");
    }
    d->buf = buf;
    d->len = len;
    const int access = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ |
                       IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_ATOMIC;
    d->mr = ibv_reg_mr(d->dev.pd, buf, len, access);
    if (d->mr == nullptr) {
        Die("ibv_reg_mr failed for native RDMA");
    }
    return d;
}

std::unique_ptr<NativeRcQp> CreateNativeRcQp(NativeSharedDevice* sdev,
                                             uint32_t psn,
                                             NativeExchWire* local_wire_out) {
    auto q = std::make_unique<NativeRcQp>();
    q->cq = ibv_create_cq(sdev->dev.ctx, 512, nullptr, nullptr, 0);
    if (q->cq == nullptr) Die("ibv_create_cq failed");

    raid::core::RcQpCreateAttrs cattrs{};
    cattrs.max_send_wr = 512;
    cattrs.max_recv_wr = 64;
    if (!raid::core::CreateFullDuplexRcQp(sdev->dev.pd, q->cq, q->cq, cattrs, &q->qp).ok() ||
        !raid::core::TransitionRcQpToInit(q->qp, sdev->dev.desc.port_num).ok()) {
        Die("CreateFullDuplexRcQp/Init failed");
    }

    local_wire_out->ep.qpn = q->qp->qp_num;
    local_wire_out->ep.psn = psn & 0xFFFFFFu;
    local_wire_out->ep.lid = sdev->dev.desc.lid;
    local_wire_out->ep.port_num = sdev->dev.desc.port_num;
    local_wire_out->ep.gid_index = sdev->dev.desc.gid_index;
    local_wire_out->ep.mtu = sdev->dev.desc.mtu;
    local_wire_out->ep.gid = sdev->dev.desc.gid;
    local_wire_out->addr = reinterpret_cast<uint64_t>(sdev->buf);
    local_wire_out->rkey = sdev->mr->rkey;
    return q;
}

void ConnectNativeRcQp(NativeRcQp* q,
                       const NativeExchWire& local_wire,
                       const NativeExchWire& remote_wire) {
    if (!raid::core::TransitionRcQpToRtr(q->qp, local_wire.ep, remote_wire.ep).ok()) {
        Die("TransitionRcQpToRtr failed");
    }
    raid::core::RcQpRtsAttrs rts{};
    rts.sq_psn = local_wire.ep.psn;
    rts.timeout = 14;
    rts.retry_cnt = 7;
    rts.rnr_retry = 7;
    if (!raid::core::TransitionRcQpToRts(q->qp, rts).ok()) {
        Die("TransitionRcQpToRts failed");
    }
    q->remote_addr = remote_wire.addr;
    q->remote_rkey = remote_wire.rkey;
}

int PollOneCq(ibv_cq* cq) {
    ibv_wc wc{};
    while (true) {
        int n = ibv_poll_cq(cq, 1, &wc);
        if (n < 0) return -1;
        if (n > 0) return wc.status == IBV_WC_SUCCESS ? 0 : -1;
    }
}

struct LatencyStats {
    double mean_us = 0.0;
    double p50_us = 0.0;
    double p90_us = 0.0;
    double p99_us = 0.0;
    double p999_us = 0.0;
};

LatencyStats ComputeStats(std::vector<double> samples) {
    LatencyStats s{};
    if (samples.empty()) return s;
    double sum = 0.0;
    for (double v : samples) sum += v;
    s.mean_us = sum / static_cast<double>(samples.size());
    std::sort(samples.begin(), samples.end());
    auto pct = [&](double p) {
        size_t idx = static_cast<size_t>((samples.size() - 1) * p);
        return samples[idx];
    };
    s.p50_us = pct(0.50);
    s.p90_us = pct(0.90);
    s.p99_us = pct(0.99);
    s.p999_us = pct(0.999);
    return s;
}

int RunServer(const std::string& ip,
              uint16_t raid_port,
              const std::string& mlx_name,
              const std::string& eth_name) {
    ValidateEndpoint(ip, eth_name);
    std::signal(SIGINT, HandleSignal);
    std::signal(SIGTERM, HandleSignal);

    raid::core::EnableMlx5DcBridgePlugin();

    raid::core::LocalNicConfig nic{};
    nic.nic_id = 0;
    nic.rail_id = 0;
    nic.mlx_name = mlx_name;
    nic.eth_name = eth_name;
    nic.ip = ip;
    nic.ctrl_port = raid_port;
    nic.port_num = 1;
    nic.require_ipv4_gid = true;

    raid::core::NodeConfig cfg{};
    cfg.node_id = 9001;
    cfg.nics.push_back(nic);
    cfg.dc_bridge.mode = raid::core::DcBridgeMode::kDisabled;
    cfg.enable_tcp_fallback = true;

    void* shared_buf = nullptr;
    if (posix_memalign(&shared_buf, 4096, kAllocBytes) != 0 || shared_buf == nullptr) {
        Die("posix_memalign(server) failed");
    }
    std::memset(shared_buf, 0, kAllocBytes);

    std::unique_ptr<raid::core::Node> node;
    if (!raid::core::Node::Create(cfg, &node).ok()) {
        Die("Node::Create(server) failed");
    }
    raid::MemRegion mr{};
    if (!node->RegisterMemory(shared_buf, kAllocBytes, &mr).ok() || !node->Start().ok()) {
        Die("Node::Start(server) failed");
    }

    auto native_dev = OpenNativeSharedDevice(nic, shared_buf, kAllocBytes);

    const uint16_t native_port = static_cast<uint16_t>(raid_port + kNativePortOffset);
    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) Die("server socket failed");
    int one = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(native_port);
    inet_pton(AF_INET, ip.c_str(), &addr.sin_addr);
    if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd, 64) != 0) {
        Die("server bind/listen failed");
    }

    std::printf("RAID_FAA_BENCH_SERVER_READY ip=%s mlx=%s eth=%s raid_port=%u native_port=%u\n",
                ip.c_str(), mlx_name.c_str(), eth_name.c_str(),
                static_cast<unsigned>(raid_port), static_cast<unsigned>(native_port));
    std::fflush(stdout);

    std::mutex mu;
    std::vector<std::thread> handlers;
    std::atomic<uint32_t> psn_seq{0x10000u};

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

        std::lock_guard<std::mutex> lk(mu);
        handlers.emplace_back([cfd, &native_dev, &psn_seq]() {
            NativeExchWire srv_wire{};
            auto rc_qp = CreateNativeRcQp(native_dev.get(), psn_seq.fetch_add(1), &srv_wire);
            NativeExchWire cli_wire{};
            IoExact(cfd, &cli_wire, sizeof(cli_wire), false);
            ConnectNativeRcQp(rc_qp.get(), srv_wire, cli_wire);
            IoExact(cfd, &srv_wire, sizeof(srv_wire), true);

            // Keep QP alive until client closes this control socket.
            char b = 0;
            while (!g_stop.load(std::memory_order_acquire)) {
                ssize_t r = ::recv(cfd, &b, 1, 0);
                if (r <= 0) break;
            }
            ::close(cfd);
        });
    }

    ::close(listen_fd);
    for (auto& t : handlers) {
        if (t.joinable()) t.join();
    }
    native_dev.reset();
    (void)node->UnregisterMemory(mr);
    node->Stop();
    node.reset();
    std::free(shared_buf);
    return 0;
}

struct ClientContext {
    void* local_buf = nullptr;
    raid::MemRegion raid_mr{};
    std::unique_ptr<raid::core::Node> raid_node;
    raid::core::NodeId peer_id = 0;
    uint64_t raid_remote_addr = 0;
    uint32_t raid_remote_rkey = 0;

    // Separate Node for the pure-TCP baseline (`raid_faa_tcp`) so its `kForceTcp`
    // queues do NOT activate `peer_->tcp_mode_active` on the RDMA benchmark Node.
    raid::MemRegion raid_tcp_mr{};
    std::unique_ptr<raid::core::Node> raid_tcp_node;
    raid::core::NodeId tcp_peer_id = 0;

    std::unique_ptr<NativeSharedDevice> native_dev;
    std::vector<std::unique_ptr<NativeRcQp>> native_qps;
    std::vector<std::shared_ptr<raid::core::LogicalQueue>> rdma_queues;
    std::vector<std::shared_ptr<raid::core::LogicalQueue>> tcp_queues;

    ~ClientContext() {
        rdma_queues.clear();
        tcp_queues.clear();
        native_qps.clear();
        native_dev.reset();
        if (raid_tcp_node) {
            (void)raid_tcp_node->UnregisterMemory(raid_tcp_mr);
            raid_tcp_node->Stop();
            raid_tcp_node.reset();
        }
        if (raid_node) {
            (void)raid_node->UnregisterMemory(raid_mr);
            raid_node->Stop();
            raid_node.reset();
        }
        if (local_buf != nullptr) std::free(local_buf);
    }
};

std::unique_ptr<ClientContext> ConnectClient(const std::string& local_ip,
                                             const std::string& local_mlx,
                                             const std::string& local_eth,
                                             const std::string& remote_ip,
                                             uint16_t remote_raid_port) {
    ValidateEndpoint(local_ip, local_eth);
    ValidateEndpoint(remote_ip, "remote_data_nic");

    raid::core::EnableMlx5DcBridgePlugin();
    auto ctx = std::make_unique<ClientContext>();
    if (posix_memalign(&ctx->local_buf, 4096, kAllocBytes) != 0 || ctx->local_buf == nullptr) {
        Die("posix_memalign(client) failed");
    }
    std::memset(ctx->local_buf, 0, kAllocBytes);

    raid::core::LocalNicConfig nic{};
    nic.nic_id = 0;
    nic.rail_id = 0;
    nic.mlx_name = local_mlx;
    nic.eth_name = local_eth;
    nic.ip = local_ip;
    nic.ctrl_port = 0;
    nic.port_num = 1;
    nic.require_ipv4_gid = true;

    raid::core::NodeConfig cfg{};
    cfg.node_id = 9002;
    cfg.nics.push_back(nic);
    cfg.dc_bridge.mode = raid::core::DcBridgeMode::kDisabled;
    cfg.enable_tcp_fallback = true;

    if (!raid::core::Node::Create(cfg, &ctx->raid_node).ok()) {
        Die("Node::Create(client) failed");
    }
    ctx->raid_node->UseEphemeralControlPorts();
    if (!ctx->raid_node->RegisterMemory(ctx->local_buf, kAllocBytes, &ctx->raid_mr).ok() ||
        !ctx->raid_node->Start().ok()) {
        Die("Node::Start(client) failed");
    }

    if (!ctx->raid_node->ConnectPeer(remote_ip, remote_raid_port, &ctx->peer_id).ok() ||
        !ctx->raid_node->GetPeerDefaultRegion(ctx->peer_id, &ctx->raid_remote_addr,
                                              &ctx->raid_remote_rkey)) {
        Die("ConnectPeer/GetPeerDefaultRegion failed");
    }

    raid::core::NodeConfig tcp_cfg = cfg;
    tcp_cfg.node_id = 9003;
    if (!raid::core::Node::Create(tcp_cfg, &ctx->raid_tcp_node).ok()) {
        Die("Node::Create(client_tcp) failed");
    }
    ctx->raid_tcp_node->UseEphemeralControlPorts();
    if (!ctx->raid_tcp_node->RegisterMemory(ctx->local_buf, kAllocBytes, &ctx->raid_tcp_mr).ok() ||
        !ctx->raid_tcp_node->Start().ok() ||
        !ctx->raid_tcp_node->ConnectPeer(remote_ip, remote_raid_port, &ctx->tcp_peer_id).ok()) {
        Die("Start/ConnectPeer(client_tcp) failed");
    }

    ctx->native_dev = OpenNativeSharedDevice(nic, ctx->local_buf, kAllocBytes);

    const uint16_t native_port = static_cast<uint16_t>(remote_raid_port + kNativePortOffset);
    for (int i = 0; i < kMaxThreads; ++i) {
        std::shared_ptr<raid::core::LogicalQueue> rq;
        if (!ctx->raid_node->OpenQueue(ctx->peer_id, &rq).ok()) {
            Die("OpenQueue(RDMA) failed");
        }
        if (!rq->SetTransportPolicy(raid::TransportPolicy::kForceRdma).ok()) {
            Die("SetTransportPolicy(kForceRdma) failed");
        }
        ctx->rdma_queues.push_back(std::move(rq));

        std::shared_ptr<raid::core::LogicalQueue> tq;
        if (!ctx->raid_tcp_node->OpenQueue(ctx->tcp_peer_id, &tq).ok()) {
            Die("OpenQueue(TCP) failed");
        }
        if (!tq->SetTransportPolicy(raid::TransportPolicy::kForceTcp).ok()) {
            Die("SetTransportPolicy(kForceTcp) failed");
        }
        ctx->tcp_queues.push_back(std::move(tq));

        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) Die("client native socket failed");
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        sockaddr_in saddr{};
        saddr.sin_family = AF_INET;
        saddr.sin_port = htons(native_port);
        inet_pton(AF_INET, remote_ip.c_str(), &saddr.sin_addr);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&saddr), sizeof(saddr)) != 0) {
            Die("client native connect failed");
        }
        NativeExchWire cli_wire{};
        auto nqp = CreateNativeRcQp(ctx->native_dev.get(), 0x50000u + static_cast<uint32_t>(i),
                                    &cli_wire);
        nqp->ctrl_fd = fd;
        IoExact(fd, &cli_wire, sizeof(cli_wire), true);
        NativeExchWire srv_wire{};
        IoExact(fd, &srv_wire, sizeof(srv_wire), false);
        ConnectNativeRcQp(nqp.get(), cli_wire, srv_wire);
        ctx->native_qps.push_back(std::move(nqp));
    }
    return ctx;
}

uint64_t ReadRemoteU64(ClientContext* ctx, uint64_t remote_offset) {
    uint64_t val = 0;
    if (!ctx->rdma_queues[0]->Read(&val, remote_offset, sizeof(uint64_t)).ok()) {
        Die("ReadRemoteU64 failed");
    }
    return val;
}

void WriteRemoteU64(ClientContext* ctx, uint64_t remote_offset, uint64_t val) {
    if (!ctx->rdma_queues[0]->Write(&val, remote_offset, sizeof(uint64_t)).ok()) {
        Die("WriteRemoteU64 failed");
    }
}

struct CsvLogger {
    std::ofstream ofs;
    void Open(const std::string& path) {
        if (path.empty()) return;
        ofs.open(path);
        if (!ofs.is_open()) {
            std::fprintf(stderr, "Failed to open CSV path: %s\n", path.c_str());
            std::exit(1);
        }
        ofs << "bench,variant,threads,depth,trial,ops,elapsed_s,kops,mean_us,p50_us,p90_us,p99_us,"
               "p999_us,verified,ops_tcp\n";
    }
    void Log(const char* bench,
             const char* variant,
             int threads,
             int depth,
             int trial,
             uint64_t ops,
             double elapsed_s,
             double kops,
             const LatencyStats& lat,
             bool verified,
             uint64_t ops_tcp) {
        std::printf(
            "RESULT bench=%-15s variant=%-21s threads=%d depth=%2d trial=%d ops=%7lu "
            "kops=%9.2f mean_us=%6.3f p50_us=%6.3f p99_us=%6.3f p999_us=%6.3f ok=%d tcp=%lu\n",
            bench, variant, threads, depth, trial, static_cast<unsigned long>(ops), kops,
            lat.mean_us, lat.p50_us, lat.p99_us, lat.p999_us, verified ? 1 : 0,
            static_cast<unsigned long>(ops_tcp));
        std::fflush(stdout);
        if (ofs.is_open()) {
            ofs << bench << "," << variant << "," << threads << "," << depth << "," << trial << ","
                << ops << "," << elapsed_s << "," << kops << "," << lat.mean_us << "," << lat.p50_us
                << "," << lat.p90_us << "," << lat.p99_us << "," << lat.p999_us << ","
                << (verified ? 1 : 0) << "," << ops_tcp << "\n";
            ofs.flush();
        }
    }
};

enum class Variant {
    kNativeRdmaFaa,
    kRaidFaaBlindChain,
    kRaidFaaBlindApi,
    kRaidFaaCas,
    kRaidFaaTcp,
};

const char* VariantName(Variant v) {
    switch (v) {
        case Variant::kNativeRdmaFaa: return "native_rdma_faa";
        case Variant::kRaidFaaBlindChain: return "raid_faa_blind_chain";
        case Variant::kRaidFaaBlindApi: return "raid_faa_blind_api";
        case Variant::kRaidFaaCas: return "raid_faa_cas";
        case Variant::kRaidFaaTcp: return "raid_faa_tcp";
    }
    return "unknown";
}

// Execute a single depth-1 FAA op on worker `tid` at `remote_offset`.
inline void ExecOneOp(ClientContext* ctx,
                      Variant variant,
                      int tid,
                      uint64_t remote_offset,
                      uint64_t* local_slot_ptr,
                      uint32_t local_lkey) {
    switch (variant) {
        case Variant::kNativeRdmaFaa: {
            auto* nqp = ctx->native_qps[tid].get();
            ibv_sge sge{};
            sge.addr = reinterpret_cast<uintptr_t>(local_slot_ptr);
            sge.length = sizeof(uint64_t);
            sge.lkey = local_lkey;
            ibv_send_wr wr{};
            wr.wr_id = 1;
            wr.sg_list = &sge;
            wr.num_sge = 1;
            wr.opcode = IBV_WR_ATOMIC_FETCH_AND_ADD;
            wr.send_flags = IBV_SEND_SIGNALED;
            wr.wr.atomic.remote_addr = nqp->remote_addr + remote_offset;
            wr.wr.atomic.rkey = nqp->remote_rkey;
            wr.wr.atomic.compare_add = 1;
            ibv_send_wr* bad = nullptr;
            if (ibv_post_send(nqp->qp, &wr, &bad) != 0 || PollOneCq(nqp->cq) != 0) {
                Die("native_rdma_faa post/poll failed");
            }
            return;
        }
        case Variant::kRaidFaaBlindChain: {
            auto* q = ctx->rdma_queues[tid].get();
            ibv_sge sge{};
            sge.addr = reinterpret_cast<uintptr_t>(local_slot_ptr);
            sge.length = sizeof(uint64_t);
            sge.lkey = local_lkey;
            ibv_send_wr wr{};
            wr.wr_id = 1;
            wr.sg_list = &sge;
            wr.num_sge = 1;
            wr.opcode = IBV_WR_ATOMIC_FETCH_AND_ADD;
            wr.send_flags = IBV_SEND_SIGNALED;
            wr.wr.atomic.remote_addr = ctx->raid_remote_addr + remote_offset;
            wr.wr.atomic.rkey = ctx->raid_remote_rkey;
            wr.wr.atomic.compare_add = 1;
            ibv_send_wr* bad = nullptr;
            ibv_wc wc{};
            if (!q->PostSendChain(&wr, &bad).ok() || !q->PollTillCompletion(&wc).ok()) {
                Die("raid_faa_blind_chain post/poll failed");
            }
            return;
        }
        case Variant::kRaidFaaBlindApi: {
            uint64_t old_v = 0;
            raid::Status st = ctx->rdma_queues[tid]->FetchAndAddBlind(&old_v, remote_offset, 1);
            if (!st.ok()) {
                std::fprintf(stderr, "FetchAndAddBlind failed: %s\n", st.ToString().c_str());
                Die("raid_faa_blind_api failed");
            }
            return;
        }
        case Variant::kRaidFaaCas: {
            uint64_t old_v = 0;
            raid::Status st = ctx->rdma_queues[tid]->FetchAndAddCas(&old_v, remote_offset, 1);
            if (!st.ok()) {
                std::fprintf(stderr, "FetchAndAddCas failed: %s\n", st.ToString().c_str());
                Die("raid_faa_cas failed");
            }
            return;
        }
        case Variant::kRaidFaaTcp: {
            uint64_t old_v = 0;
            raid::Status st = ctx->tcp_queues[tid]->FetchAndAddCas(&old_v, remote_offset, 1);
            if (!st.ok()) {
                std::fprintf(stderr, "FetchAndAdd(TCP) failed: %s\n", st.ToString().c_str());
                Die("raid_faa_tcp failed");
            }
            return;
        }
    }
}

void RunLatency1T(ClientContext* ctx, CsvLogger* csv, int trials, uint64_t* next_off) {
    const Variant variants[] = {
        Variant::kNativeRdmaFaa,
        Variant::kRaidFaaBlindChain,
        Variant::kRaidFaaBlindApi,
        Variant::kRaidFaaCas,
        Variant::kRaidFaaTcp,
    };
    const uint32_t lkey = ctx->native_dev->mr->lkey;
    auto* local_slot = reinterpret_cast<uint64_t*>(ctx->local_buf);

    for (int trial = 1; trial <= trials; ++trial) {
        for (Variant v : variants) {
            const uint64_t off = *next_off;
            *next_off += 4096;
            WriteRemoteU64(ctx, off, 0);

            if (v == Variant::kRaidFaaBlindChain) {
                ctx->rdma_queues[0]->SetFaaMode(raid::FaaMode::kBlindRetransmit);
            } else if (v == Variant::kRaidFaaCas) {
                ctx->rdma_queues[0]->SetFaaMode(raid::FaaMode::kCasExactlyOnce);
            }

            const int warmup = (v == Variant::kRaidFaaTcp) ? 200 : 3000;
            const int iters = (v == Variant::kRaidFaaTcp) ? 5000 : 30000;
            for (int i = 0; i < warmup; ++i) {
                ExecOneOp(ctx, v, 0, off, local_slot, lkey);
            }
            const uint64_t before = ReadRemoteU64(ctx, off);
            const uint64_t tcp_before = ctx->rdma_queues[0]->GetStats().ops_tcp;

            std::vector<double> samples;
            samples.reserve(static_cast<size_t>(iters));
            const double wall0 = NowUs();
            for (int i = 0; i < iters; ++i) {
                const double t0 = NowUs();
                ExecOneOp(ctx, v, 0, off, local_slot, lkey);
                const double t1 = NowUs();
                samples.push_back(t1 - t0);
            }
            const double wall1 = NowUs();
            const uint64_t after = ReadRemoteU64(ctx, off);
            const uint64_t tcp_after = (v == Variant::kRaidFaaTcp)
                                           ? static_cast<uint64_t>(iters)
                                           : (ctx->rdma_queues[0]->GetStats().ops_tcp - tcp_before);

            const double elapsed_s = (wall1 - wall0) / 1e6;
            const double kops = (static_cast<double>(iters) / 1000.0) / elapsed_s;
            const bool verified = (after - before == static_cast<uint64_t>(iters));
            if (!verified) {
                std::fprintf(stderr, "MISMATCH latency_1t %s: delta=%lu expected=%d\n",
                             VariantName(v), static_cast<unsigned long>(after - before), iters);
                Die("Verification failed in latency_1t");
            }
            csv->Log("latency_1t", VariantName(v), 1, 1, trial, static_cast<uint64_t>(iters),
                     elapsed_s, kops, ComputeStats(std::move(samples)), verified, tcp_after);
        }
    }
}

void RunPipeline1T(ClientContext* ctx, CsvLogger* csv, int trials, uint64_t* next_off) {
    const int depths[] = {1, 2, 4, 8, 16, 32};
    const uint32_t lkey = ctx->native_dev->mr->lkey;
    auto* local_base = reinterpret_cast<uint8_t*>(ctx->local_buf);

    for (int trial = 1; trial <= trials; ++trial) {
        for (int depth : depths) {
            for (int mode = 0; mode < 2; ++mode) {
                const bool is_raid = (mode == 1);
                const Variant v =
                    is_raid ? Variant::kRaidFaaBlindChain : Variant::kNativeRdmaFaa;
                const uint64_t off = *next_off;
                *next_off += 4096;
                WriteRemoteU64(ctx, off, 0);

                if (is_raid) {
                    ctx->rdma_queues[0]->SetFaaMode(raid::FaaMode::kBlindRetransmit);
                }

                ibv_send_wr wrs[kMaxPipelineDepth]{};
                ibv_sge sges[kMaxPipelineDepth]{};
                const uint64_t rbase =
                    is_raid ? ctx->raid_remote_addr : ctx->native_qps[0]->remote_addr;
                const uint32_t rkey =
                    is_raid ? ctx->raid_remote_rkey : ctx->native_qps[0]->remote_rkey;
                for (int i = 0; i < depth; ++i) {
                    sges[i].addr =
                        reinterpret_cast<uintptr_t>(local_base + static_cast<size_t>(i) * 64u);
                    sges[i].length = sizeof(uint64_t);
                    sges[i].lkey = lkey;
                    wrs[i].wr_id = static_cast<uint64_t>(i + 1);
                    wrs[i].sg_list = &sges[i];
                    wrs[i].num_sge = 1;
                    wrs[i].opcode = IBV_WR_ATOMIC_FETCH_AND_ADD;
                    wrs[i].send_flags = (i + 1 == depth) ? IBV_SEND_SIGNALED : 0;
                    wrs[i].wr.atomic.remote_addr = rbase + off;
                    wrs[i].wr.atomic.rkey = rkey;
                    wrs[i].wr.atomic.compare_add = 1;
                    wrs[i].next = (i + 1 < depth) ? &wrs[i + 1] : nullptr;
                }

                auto post_batch = [&]() {
                    ibv_send_wr* bad = nullptr;
                    if (!is_raid) {
                        if (ibv_post_send(ctx->native_qps[0]->qp, &wrs[0], &bad) != 0 ||
                            PollOneCq(ctx->native_qps[0]->cq) != 0) {
                            Die("native pipeline post/poll failed");
                        }
                    } else {
                        ibv_wc wc{};
                        if (!ctx->rdma_queues[0]->PostSendChain(&wrs[0], &bad).ok() ||
                            !ctx->rdma_queues[0]->PollTillCompletion(&wc).ok()) {
                            Die("raid pipeline post/poll failed");
                        }
                    }
                };

                const int warmup_batches = 200;
                const int batches = std::max(600, 24000 / depth);
                for (int b = 0; b < warmup_batches; ++b) post_batch();

                const uint64_t before = ReadRemoteU64(ctx, off);
                const uint64_t tcp_before = ctx->rdma_queues[0]->GetStats().ops_tcp;
                std::vector<double> batch_lat;
                batch_lat.reserve(static_cast<size_t>(batches));
                const double wall0 = NowUs();
                for (int b = 0; b < batches; ++b) {
                    const double t0 = NowUs();
                    post_batch();
                    const double t1 = NowUs();
                    batch_lat.push_back(t1 - t0);
                }
                const double wall1 = NowUs();
                const uint64_t after = ReadRemoteU64(ctx, off);
                const uint64_t tcp_delta = ctx->rdma_queues[0]->GetStats().ops_tcp - tcp_before;
                const uint64_t total_ops = static_cast<uint64_t>(batches) * depth;
                const double elapsed_s = (wall1 - wall0) / 1e6;
                const double kops = (static_cast<double>(total_ops) / 1000.0) / elapsed_s;
                const bool verified = (after - before == total_ops);
                if (!verified) {
                    Die("Verification failed in pipeline_1t");
                }
                csv->Log("pipeline_1t", VariantName(v), 1, depth, trial, total_ops, elapsed_s, kops,
                         ComputeStats(std::move(batch_lat)), verified, tcp_delta);
            }
        }
    }
}

void RunMultiThreadScale(ClientContext* ctx,
                         CsvLogger* csv,
                         bool contended,
                         int trials,
                         uint64_t* next_off) {
    const char* bench_name = contended ? "scale_contended" : "scale_disjoint";
    const int thread_counts[] = {1, 2, 4, 8};
    const Variant variants[] = {
        Variant::kNativeRdmaFaa,
        Variant::kRaidFaaBlindChain,
        Variant::kRaidFaaBlindApi,
        Variant::kRaidFaaCas,
        Variant::kRaidFaaTcp,
    };
    const uint32_t lkey = ctx->native_dev->mr->lkey;
    auto* local_base = reinterpret_cast<uint8_t*>(ctx->local_buf);

    constexpr double kWarmupUs = 200000.0;   // 200 ms warmup
    constexpr double kMeasureUs = 1500000.0; // 1.5 s measurement window

    for (int trial = 1; trial <= trials; ++trial) {
        for (int nthreads : thread_counts) {
            for (Variant v : variants) {
                const uint64_t base_off = *next_off;
                *next_off += 4096;
                if (contended) {
                    WriteRemoteU64(ctx, base_off, 0);
                } else {
                    for (int t = 0; t < nthreads; ++t) {
                        WriteRemoteU64(ctx, base_off + static_cast<uint64_t>(t) * 64u, 0);
                    }
                }

                for (int t = 0; t < nthreads; ++t) {
                    if (v == Variant::kRaidFaaBlindChain) {
                        ctx->rdma_queues[t]->SetFaaMode(raid::FaaMode::kBlindRetransmit);
                    } else if (v == Variant::kRaidFaaCas) {
                        ctx->rdma_queues[t]->SetFaaMode(raid::FaaMode::kCasExactlyOnce);
                    }
                }

                std::atomic<int> ready{0};
                std::atomic<bool> go{false};
                std::atomic<bool> measuring{false};
                std::atomic<bool> stop{false};

                std::vector<uint64_t> warmup_ops(static_cast<size_t>(nthreads), 0);
                std::vector<uint64_t> meas_ops(static_cast<size_t>(nthreads), 0);
                std::vector<std::vector<double>> lat_samples(static_cast<size_t>(nthreads));
                std::vector<uint64_t> tcp_before(static_cast<size_t>(nthreads), 0);
                for (int t = 0; t < nthreads; ++t) {
                    tcp_before[t] = ctx->rdma_queues[t]->GetStats().ops_tcp;
                }

                std::vector<std::thread> workers;
                workers.reserve(static_cast<size_t>(nthreads));
                for (int t = 0; t < nthreads; ++t) {
                    workers.emplace_back([&, t]() {
                        const uint64_t off =
                            contended ? base_off : (base_off + static_cast<uint64_t>(t) * 64u);
                        auto* lslot = reinterpret_cast<uint64_t*>(
                            local_base + static_cast<size_t>(t) * 4096u);
                        auto& samples = lat_samples[t];
                        samples.reserve(8192);

                        ready.fetch_add(1, std::memory_order_release);
                        while (!go.load(std::memory_order_acquire)) {
                            std::this_thread::yield();
                        }

                        uint64_t w_cnt = 0;
                        uint64_t m_cnt = 0;
                        uint32_t sample_mask = (v == Variant::kRaidFaaTcp) ? 3u : 15u;
                        while (!stop.load(std::memory_order_acquire)) {
                            const bool in_meas = measuring.load(std::memory_order_relaxed);
                            const bool take_sample = in_meas && ((m_cnt & sample_mask) == 0u);
                            double t0 = take_sample ? NowUs() : 0.0;
                            ExecOneOp(ctx, v, t, off, lslot, lkey);
                            if (take_sample) {
                                samples.push_back(NowUs() - t0);
                            }
                            if (in_meas) {
                                ++m_cnt;
                            } else {
                                ++w_cnt;
                            }
                        }
                        warmup_ops[t] = w_cnt;
                        meas_ops[t] = m_cnt;
                    });
                }

                while (ready.load(std::memory_order_acquire) < nthreads) {
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                }
                go.store(true, std::memory_order_release);
                std::this_thread::sleep_for(
                    std::chrono::microseconds(static_cast<int64_t>(kWarmupUs)));

                const double t_start = NowUs();
                measuring.store(true, std::memory_order_release);
                std::this_thread::sleep_for(
                    std::chrono::microseconds(static_cast<int64_t>(kMeasureUs)));
                stop.store(true, std::memory_order_release);
                const double t_end = NowUs();

                for (auto& w : workers) w.join();

                uint64_t total_warmup = 0;
                uint64_t total_meas = 0;
                uint64_t total_tcp = 0;
                std::vector<double> merged_lat;
                for (int t = 0; t < nthreads; ++t) {
                    total_warmup += warmup_ops[t];
                    total_meas += meas_ops[t];
                    if (v == Variant::kRaidFaaTcp) {
                        total_tcp += meas_ops[t];
                    } else {
                        total_tcp += (ctx->rdma_queues[t]->GetStats().ops_tcp - tcp_before[t]);
                    }
                    merged_lat.insert(merged_lat.end(), lat_samples[t].begin(),
                                      lat_samples[t].end());
                }

                uint64_t remote_sum = 0;
                if (contended) {
                    remote_sum = ReadRemoteU64(ctx, base_off);
                } else {
                    for (int t = 0; t < nthreads; ++t) {
                        remote_sum += ReadRemoteU64(ctx, base_off + static_cast<uint64_t>(t) * 64u);
                    }
                }
                const bool verified = (remote_sum == total_warmup + total_meas);
                if (!verified) {
                    std::fprintf(stderr,
                                 "MISMATCH %s %s threads=%d: remote_sum=%lu expected=%lu\n",
                                 bench_name, VariantName(v), nthreads,
                                 static_cast<unsigned long>(remote_sum),
                                 static_cast<unsigned long>(total_warmup + total_meas));
                    Die("Verification failed in multi-thread scale test");
                }

                const double elapsed_s = (t_end - t_start) / 1e6;
                const double kops = (static_cast<double>(total_meas) / 1000.0) / elapsed_s;
                csv->Log(bench_name, VariantName(v), nthreads, 1, trial, total_meas, elapsed_s,
                         kops, ComputeStats(std::move(merged_lat)), verified, total_tcp);
            }
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 6 && std::strcmp(argv[1], "--server") == 0) {
        const std::string ip = argv[2];
        const uint16_t port = static_cast<uint16_t>(std::strtoul(argv[3], nullptr, 10));
        const std::string mlx = argv[4];
        const std::string eth = argv[5];
        return RunServer(ip, port, mlx, eth);
    }

    if (argc >= 7 && std::strcmp(argv[1], "--client") == 0) {
        const std::string local_ip = argv[2];
        const std::string local_mlx = argv[3];
        const std::string local_eth = argv[4];
        const std::string remote_ip = argv[5];
        const uint16_t remote_port = static_cast<uint16_t>(std::strtoul(argv[6], nullptr, 10));
        int trials = 3;
        std::string csv_path;
        for (int i = 7; i < argc; ++i) {
            if (std::strcmp(argv[i], "--trials") == 0 && i + 1 < argc) {
                trials = std::atoi(argv[++i]);
            } else if (std::strcmp(argv[i], "--csv") == 0 && i + 1 < argc) {
                csv_path = argv[++i];
            }
        }

        auto ctx = ConnectClient(local_ip, local_mlx, local_eth, remote_ip, remote_port);
        CsvLogger csv;
        csv.Open(csv_path);
        std::printf("RAID_FAA_BENCH_CLIENT_CONNECTED local=%s(%s) remote=%s:%u trials=%d\n",
                    local_ip.c_str(), local_mlx.c_str(), remote_ip.c_str(),
                    static_cast<unsigned>(remote_port), trials);
        std::fflush(stdout);

        uint64_t next_off = 4096;
        RunLatency1T(ctx.get(), &csv, trials, &next_off);
        RunPipeline1T(ctx.get(), &csv, trials, &next_off);
        RunMultiThreadScale(ctx.get(), &csv, /*contended=*/false, trials, &next_off);
        RunMultiThreadScale(ctx.get(), &csv, /*contended=*/true, trials, &next_off);
        std::printf("RAID_FAA_BENCH_DONE\n");
        return 0;
    }

    std::fprintf(stderr,
                 "Usage:\n"
                 "  %s --server <ip> <raid_port> <mlx_dev> <eth_name>\n"
                 "  %s --client <local_ip> <local_mlx> <local_eth> <remote_ip> <remote_port> "
                 "[--trials 3] [--csv out.csv]\n",
                 argv[0], argv[0]);
    return 1;
}
