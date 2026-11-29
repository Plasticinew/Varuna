// R-AID 4-Node Cluster & Dual-NIC RoutingPolicy Evaluation
//
// Strictly binds all RDMA and TcpBond traffic to 10.10.1.0/24 experimental NICs
// (`ens1f0`/`mlx5_2` and `ens1f1`/`mlx5_3`). Never uses cluster management NICs.
//
// Modes:
//   agg_server <policy:hash|prefer|strict> <ip0> <port0> <ip1> <port1> <duration_ms>
//   agg_client <policy:hash|prefer|strict> <ip0> <port0> <ip1> <port1> <srv_ip0> <srv_port0> <qps> <duration_ms>
//   fanin_server <dc_mode:disabled|auto|always> <push:1|0> <rc_to> <ip0> <port0> <ip1> <port1> <duration_ms>
//   fanin_client <client_id> <dc_mode:disabled|auto|always> <push:1|0> <rc_to> <ip0> <port0> <ip1> <port1> <srv_ip0> <srv_port0> <qps> <duration_ms>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "raid/core/node.h"
#include "raid/raid.h"

namespace {

using Clock = std::chrono::steady_clock;

uint64_t NowUs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            Clock::now().time_since_epoch())
            .count());
}

void EnforceExperimentalIp(const std::string& ip) {
    if (ip.rfind("128.110.", 0) == 0 ||
        (ip.rfind("10.10.1.", 0) != 0 && ip != "127.0.0.1")) {
        std::fprintf(stderr, "FATAL: forbidden non-experimental IP '%s'\n", ip.c_str());
        std::exit(2);
    }
}

raid::RoutingStrategy ParsePolicy(const std::string& s) {
    if (s == "hash" || s == "hash_preemptive") return raid::RoutingStrategy::kHashSpread;
    if (s == "strict") return raid::RoutingStrategy::kStrictRail;
    return raid::RoutingStrategy::kPreferSameRail;
}

raid::DcBridgePolicy ParseDcMode(const std::string& s) {
    if (s == "disabled") return raid::DcBridgePolicy::kDisabled;
    if (s == "always") return raid::DcBridgePolicy::kAlways;
    return raid::DcBridgePolicy::kAutoByThreshold;
}

double Percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const double idx = (p / 100.0) * static_cast<double>(v.size() - 1);
    const size_t lo = static_cast<size_t>(std::floor(idx));
    const size_t hi = std::min(v.size() - 1, lo + 1);
    const double frac = idx - static_cast<double>(lo);
    return v[lo] * (1.0 - frac) + v[hi] * frac;
}

raid::EngineConfig MakeTwoNicConfig(uint32_t node_id,
                                    const std::string& ip0,
                                    uint16_t port0,
                                    const std::string& ip1,
                                    uint16_t port1,
                                    raid::RoutingStrategy policy,
                                    raid::DcBridgePolicy dc_mode,
                                    bool bilateral_push,
                                    uint8_t rc_ack_timeout) {
    EnforceExperimentalIp(ip0);
    EnforceExperimentalIp(ip1);
    raid::EngineConfig cfg;
    cfg.node_id = node_id;
    cfg.enable_rdma = true;
    cfg.enable_tcp = true;
    cfg.default_policy = raid::TransportPolicy::kAuto;
    cfg.routing_strategy = policy;
    cfg.dc_policy = dc_mode;
    cfg.dc_qp_threshold = 16;
    cfg.dc_pool_size = 8;
    cfg.dc_enable_bg_rc_rebuild = true;
    cfg.nic_poll_ms = 2;
    cfg.rc_ack_timeout = rc_ack_timeout;
    cfg.disable_bilateral_push = !bilateral_push;
    cfg.health.initial_cooldown_ms = 300;
    cfg.health.max_cooldown_ms = 500;
    cfg.health.probe_interval_ms = 250;
    cfg.health.upgrade_success_threshold = 2;
    cfg.health.enable_auto_upgrade = true;
    cfg.rdma_devices = {
        {"ens1f0", "mlx5_2", ip0, port0, 0, 1},
        {"ens1f1", "mlx5_3", ip1, port1, 1, 1},
    };
    return cfg;
}

// ============================================================================
// Mode 1: Dual-NIC RoutingPolicy Bandwidth Aggregation & Graceful Degradation
// ============================================================================
int RunAggServer(const std::string& policy_str,
                 const std::string& ip0,
                 uint16_t port0,
                 const std::string& ip1,
                 uint16_t port1,
                 uint64_t duration_ms) {
    auto cfg = MakeTwoNicConfig(100, ip0, port0, ip1, port1,
                                ParsePolicy(policy_str),
                                raid::DcBridgePolicy::kDisabled,
                                true, 14);
    std::unique_ptr<raid::Engine> eng;
    auto st = raid::Engine::Create(cfg, &eng);
    if (!st.ok()) {
        std::fprintf(stderr, "agg_server Engine::Create failed: %s\n", st.ToString().c_str());
        return 1;
    }
    constexpr size_t kBufBytes = 64ULL * 1024ULL * 1024ULL;
    void* buf = nullptr;
    if (posix_memalign(&buf, 4096, kBufBytes) != 0) return 1;
    std::memset(buf, 0x5A, kBufBytes);
    raid::MemRegion mr{};
    st = eng->RegisterMemory(buf, kBufBytes, &mr);
    if (!st.ok()) {
        std::fprintf(stderr, "agg_server RegisterMemory failed: %s\n", st.ToString().c_str());
        return 1;
    }
    st = eng->Start();
    if (!st.ok()) {
        std::fprintf(stderr, "agg_server Start failed: %s\n", st.ToString().c_str());
        return 1;
    }
    std::printf("AGG_SERVER_READY policy=%s ip0=%s:%u ip1=%s:%u\n",
                policy_str.c_str(), ip0.c_str(), port0, ip1.c_str(), port1);
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(duration_ms));
    eng->Stop();
    free(buf);
    return 0;
}

int RunAggClient(const std::string& policy_str,
                 const std::string& ip0,
                 uint16_t port0,
                 const std::string& ip1,
                 uint16_t port1,
                 const std::string& srv_ip0,
                 uint16_t srv_port0,
                 size_t num_qps,
                 uint64_t duration_ms) {
    auto cfg = MakeTwoNicConfig(1, ip0, port0, ip1, port1,
                                ParsePolicy(policy_str),
                                raid::DcBridgePolicy::kDisabled,
                                true, 14);
    std::unique_ptr<raid::Engine> eng;
    auto st = raid::Engine::Create(cfg, &eng);
    if (!st.ok()) {
        std::fprintf(stderr, "agg_client Engine::Create failed: %s\n", st.ToString().c_str());
        return 1;
    }
    constexpr size_t kBufBytes = 64ULL * 1024ULL * 1024ULL;
    void* buf = nullptr;
    if (posix_memalign(&buf, 4096, kBufBytes) != 0) return 1;
    std::memset(buf, 0xA5, kBufBytes);
    raid::MemRegion mr{};
    st = eng->RegisterMemory(buf, kBufBytes, &mr);
    if (!st.ok()) return 1;

    std::mutex sw_mu;
    std::vector<double> sw_lats_us;
    std::atomic<uint64_t> sw_failover_cnt{0};
    std::atomic<uint64_t> sw_rebalance_cnt{0};
    eng->SetTransportSwitchCallback([&](const raid::TransportSwitchEvent& ev) {
        std::lock_guard<std::mutex> lk(sw_mu);
        if (ev.reason.find("sticky") != std::string::npos ||
            ev.reason.find("upgrade") != std::string::npos ||
            ev.reason.find("rebalance") != std::string::npos) {
            sw_rebalance_cnt.fetch_add(1, std::memory_order_relaxed);
        } else {
            sw_failover_cnt.fetch_add(1, std::memory_order_relaxed);
            sw_lats_us.push_back(static_cast<double>(ev.switch_latency_us));
        }
    });

    st = eng->Start();
    if (!st.ok()) return 1;
    if (policy_str == "hash_preemptive" && eng->CoreNode()) {
        eng->CoreNode()->SetRoutingPolicy(
            raid::core::HashSpreadPolicy(true, raid::core::RebalanceMode::kPreemptive));
    }

    uint32_t peer_id = 0;
    st = eng->ConnectPeer(srv_ip0, srv_port0, &peer_id);
    if (!st.ok()) {
        std::fprintf(stderr, "agg_client ConnectPeer failed: %s\n", st.ToString().c_str());
        return 1;
    }

    std::vector<std::unique_ptr<raid::Channel>> chs;
    st = eng->OpenChannelBatch(peer_id, num_qps, &chs);
    if (!st.ok() || chs.size() != num_qps) {
        std::fprintf(stderr, "agg_client OpenChannelBatch failed: %s\n", st.ToString().c_str());
        return 1;
    }

    // Count initial per-NIC distribution
    size_t nic0_chs = 0, nic1_chs = 0;
    for (const auto& ch : chs) {
        auto stats = ch->GetStats();
        (void)stats;
    }
    (void)nic0_chs;
    (void)nic1_chs;

    constexpr size_t kChunkBytes = 65536;  // 64 KiB write payload
    constexpr uint64_t kBucketMs = 20;
    const size_t num_buckets = static_cast<size_t>(duration_ms / kBucketMs + 50);
    std::vector<std::atomic<uint64_t>> bucket_bytes(num_buckets);
    for (auto& b : bucket_bytes) b.store(0, std::memory_order_relaxed);

    std::atomic<bool> start_go{false};
    std::atomic<bool> stop_flag{false};
    std::atomic<uint64_t> total_ops{0};
    std::atomic<uint64_t> total_errors{0};

    const uint64_t t0_ref = NowUs();
    std::atomic<uint64_t> run_t0_us{t0_ref};

    std::vector<std::thread> workers;
    workers.reserve(num_qps);
    for (size_t q = 0; q < num_qps; ++q) {
        workers.emplace_back([&, q]() {
            uint8_t* src = static_cast<uint8_t*>(buf) + (q * 2ULL * 1024ULL * 1024ULL);
            const uint64_t base_off = q * 2ULL * 1024ULL * 1024ULL;
            while (!start_go.load(std::memory_order_acquire)) {
            }
            const uint64_t t0 = run_t0_us.load(std::memory_order_acquire);
            uint64_t iter = 0;
            while (!stop_flag.load(std::memory_order_relaxed)) {
                const uint64_t off = base_off + ((iter & 15u) * kChunkBytes);
                raid::Status ost = chs[q]->Write(src, off, kChunkBytes,
                                                 raid::OpSemantics::kIdempotent, 0);
                if (ost.ok()) {
                    total_ops.fetch_add(1, std::memory_order_relaxed);
                    const uint64_t now = NowUs();
                    if (now >= t0) {
                        const size_t b = static_cast<size_t>((now - t0) / (kBucketMs * 1000ULL));
                        if (b < num_buckets) {
                            bucket_bytes[b].fetch_add(kChunkBytes, std::memory_order_relaxed);
                        }
                    }
                } else {
                    total_errors.fetch_add(1, std::memory_order_relaxed);
                }
                ++iter;
            }
        });
    }

    run_t0_us.store(NowUs(), std::memory_order_release);
    std::printf("AGG_CLIENT_STARTED policy=%s qps=%zu\n", policy_str.c_str(), num_qps);
    std::fflush(stdout);
    start_go.store(true, std::memory_order_release);

    std::this_thread::sleep_for(std::chrono::milliseconds(duration_ms));
    stop_flag.store(true, std::memory_order_release);
    for (auto& w : workers) w.join();

    // Compute steady [200..1300ms], degraded [1800..3300ms], recovered [4200..5700ms]
    auto avg_gbps = [&](uint64_t ms_lo, uint64_t ms_hi) -> double {
        double sum = 0.0;
        size_t cnt = 0;
        const size_t b0 = ms_lo / kBucketMs;
        const size_t b1 = std::min(num_buckets, static_cast<size_t>(ms_hi / kBucketMs));
        for (size_t b = b0; b < b1; ++b) {
            const double g = (static_cast<double>(bucket_bytes[b].load()) * 8.0) /
                             (static_cast<double>(kBucketMs) * 1e6);
            sum += g;
            ++cnt;
        }
        return cnt ? (sum / static_cast<double>(cnt)) : 0.0;
    };

    const size_t report_buckets = std::min(num_buckets, static_cast<size_t>(duration_ms / kBucketMs));
    for (size_t b = 0; b < report_buckets; ++b) {
        const double gbps = (static_cast<double>(bucket_bytes[b].load()) * 8.0) /
                            (static_cast<double>(kBucketMs) * 1e6);
        std::printf("TIMELINE_AGG policy=%s t_ms=%zu gbps=%.3f\n",
                    policy_str.c_str(), b * kBucketMs, gbps);
    }

    const double steady_gbps = avg_gbps(200, 1300);
    const double degraded_gbps = avg_gbps(1800, 3300);
    const double recovered_gbps = avg_gbps(duration_ms > 2000 ? duration_ms - 1500 : 4200,
                                           duration_ms > 300 ? duration_ms - 200 : 5700);
    const double sw_p50 = Percentile(sw_lats_us, 50.0);
    const double sw_max = Percentile(sw_lats_us, 100.0);

    std::printf(
        "AGG_SUMMARY policy=%s qps=%zu steady_gbps=%.3f degraded_gbps=%.3f "
        "recovered_gbps=%.3f sw_failover=%" PRIu64 " sw_rebalance=%" PRIu64
        " sw_p50_us=%.2f sw_max_us=%.2f total_ops=%" PRIu64 " errors=%" PRIu64 "\n",
        policy_str.c_str(), num_qps, steady_gbps, degraded_gbps, recovered_gbps,
        sw_failover_cnt.load(), sw_rebalance_cnt.load(), sw_p50, sw_max,
        total_ops.load(), total_errors.load());
    std::fflush(stdout);

    chs.clear();
    eng->Stop();
    free(buf);
    return (total_errors.load() == 0) ? 0 : 1;
}

// ============================================================================
// Mode 2: 4-Node 3-to-1 Bilateral Broadcast Fan-in (node-1,2,3 -> node-0)
// ============================================================================
int RunFaninServer(const std::string& dc_str,
                   bool bilateral_push,
                   uint8_t rc_to,
                   const std::string& ip0,
                   uint16_t port0,
                   const std::string& ip1,
                   uint16_t port1,
                   uint64_t duration_ms) {
    auto cfg = MakeTwoNicConfig(100, ip0, port0, ip1, port1,
                                raid::RoutingStrategy::kPreferSameRail,
                                ParseDcMode(dc_str), bilateral_push, rc_to);
    std::unique_ptr<raid::Engine> eng;
    auto st = raid::Engine::Create(cfg, &eng);
    if (!st.ok()) {
        std::fprintf(stderr, "fanin_server Create failed: %s\n", st.ToString().c_str());
        return 1;
    }
    constexpr size_t kBufBytes = 128ULL * 1024ULL * 1024ULL;
    void* buf = nullptr;
    if (posix_memalign(&buf, 4096, kBufBytes) != 0) return 1;
    std::memset(buf, 0, kBufBytes);
    raid::MemRegion mr{};
    st = eng->RegisterMemory(buf, kBufBytes, &mr);
    if (!st.ok()) return 1;
    st = eng->Start();
    if (!st.ok()) return 1;
    std::printf("FANIN_SERVER_READY dc=%s push=%d rc_to=%u ip0=%s:%u ip1=%s:%u\n",
                dc_str.c_str(), bilateral_push ? 1 : 0, rc_to,
                ip0.c_str(), port0, ip1.c_str(), port1);
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(duration_ms));
    eng->Stop();
    free(buf);
    return 0;
}

int RunFaninClient(uint32_t client_id,
                   const std::string& dc_str,
                   bool bilateral_push,
                   uint8_t rc_to,
                   const std::string& ip0,
                   uint16_t port0,
                   const std::string& ip1,
                   uint16_t port1,
                   const std::string& srv_ip0,
                   uint16_t srv_port0,
                   size_t num_qps,
                   uint64_t duration_ms) {
    auto cfg = MakeTwoNicConfig(client_id, ip0, port0, ip1, port1,
                                raid::RoutingStrategy::kPreferSameRail,
                                ParseDcMode(dc_str), bilateral_push, rc_to);
    std::unique_ptr<raid::Engine> eng;
    auto st = raid::Engine::Create(cfg, &eng);
    if (!st.ok()) return 1;

    constexpr size_t kBufBytes = 16ULL * 1024ULL * 1024ULL;
    void* buf = nullptr;
    if (posix_memalign(&buf, 4096, kBufBytes) != 0) return 1;
    std::memset(buf, 0x3C, kBufBytes);
    raid::MemRegion mr{};
    st = eng->RegisterMemory(buf, kBufBytes, &mr);
    if (!st.ok()) return 1;

    std::mutex sw_mu;
    std::vector<double> sw_lats_us;
    uint64_t first_sw_ts = 0;
    eng->SetTransportSwitchCallback([&](const raid::TransportSwitchEvent& ev) {
        if (ev.reason.find("sticky") != std::string::npos ||
            ev.reason.find("upgrade") != std::string::npos ||
            ev.reason.find("bg_rc") != std::string::npos) {
            return;
        }
        std::lock_guard<std::mutex> lk(sw_mu);
        if (first_sw_ts == 0) first_sw_ts = NowUs();
        sw_lats_us.push_back(static_cast<double>(ev.switch_latency_us));
    });

    st = eng->Start();
    if (!st.ok()) return 1;

    uint32_t peer_id = 0;
    st = eng->ConnectPeer(srv_ip0, srv_port0, &peer_id);
    if (!st.ok()) {
        std::fprintf(stderr, "fanin_client %u ConnectPeer failed: %s\n",
                     client_id, st.ToString().c_str());
        return 1;
    }

    std::vector<std::unique_ptr<raid::Channel>> chs;
    st = eng->OpenChannelBatch(peer_id, num_qps, &chs);
    if (!st.ok() || chs.size() != num_qps) {
        std::fprintf(stderr, "fanin_client %u OpenChannelBatch failed: %s\n",
                     client_id, st.ToString().c_str());
        return 1;
    }

    // Disjoint 32 MiB slice per client on server
    const uint64_t client_remote_base = static_cast<uint64_t>(client_id) * 32ULL * 1024ULL * 1024ULL;
    const size_t num_workers = std::min<size_t>(num_qps, 8);
    constexpr uint64_t kBucketMs = 20;
    const size_t num_buckets = static_cast<size_t>(duration_ms / kBucketMs + 50);
    std::vector<std::atomic<uint64_t>> bucket_ops(num_buckets);
    for (auto& b : bucket_ops) b.store(0, std::memory_order_relaxed);

    std::atomic<bool> go{false};
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> errors{0};
    std::atomic<uint64_t> t0_us{NowUs()};
    std::vector<std::vector<double>> worker_lats(num_workers);

    std::vector<std::thread> workers;
    for (size_t w = 0; w < num_workers; ++w) {
        worker_lats[w].reserve(200000);
        workers.emplace_back([&, w]() {
            uint64_t* local_val = reinterpret_cast<uint64_t*>(
                static_cast<uint8_t*>(buf) + w * 4096);
            *local_val = 0x11223344ULL + client_id;
            std::vector<uint64_t> cas_exp(num_qps, 0);
            while (!go.load(std::memory_order_acquire)) {
            }
            const uint64_t t0 = t0_us.load(std::memory_order_acquire);
            uint64_t iter = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                const size_t q = w + (iter % ((num_qps - w + num_workers - 1) / num_workers)) * num_workers;
                const uint64_t off_write = client_remote_base + q * 4096;
                const uint64_t off_cas = client_remote_base + 16ULL * 1024ULL * 1024ULL + q * 64;
                const uint64_t op0 = NowUs();
                raid::Status ost;
                if ((iter & 3u) == 0) {
                    uint64_t old_v = 0;
                    const uint64_t want = cas_exp[q] + 1;
                    ost = chs[q]->CompareAndSwap(&old_v, off_cas, cas_exp[q], want, 0);
                    if (ost.ok() && old_v == cas_exp[q]) {
                        cas_exp[q] = want;
                    } else if (ost.ok()) {
                        ost = raid::Status::TransportError("CAS mismatch");
                    }
                } else {
                    ost = chs[q]->Write(local_val, off_write, 64,
                                        raid::OpSemantics::kExactlyOnce, 0);
                }
                const uint64_t op1 = NowUs();
                if (ost.ok()) {
                    if (worker_lats[w].size() < 400000) {
                        worker_lats[w].push_back(static_cast<double>(op1 - op0));
                    }
                    if (op1 >= t0) {
                        const size_t b = static_cast<size_t>((op1 - t0) / (kBucketMs * 1000ULL));
                        if (b < num_buckets) {
                            bucket_ops[b].fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                } else {
                    errors.fetch_add(1, std::memory_order_relaxed);
                }
                ++iter;
            }
        });
    }

    t0_us.store(NowUs(), std::memory_order_release);
    std::printf("FANIN_CLIENT_READY client=%u qps=%zu\n", client_id, num_qps);
    std::fflush(stdout);
    go.store(true, std::memory_order_release);

    std::this_thread::sleep_for(std::chrono::milliseconds(duration_ms));
    stop.store(true, std::memory_order_release);
    for (auto& w : workers) w.join();

    uint64_t ops_rc = 0, ops_dc = 0, ops_tcp = 0;
    for (const auto& ch : chs) {
        auto s = ch->GetStats();
        ops_rc += s.ops_rdma_rc;
        ops_dc += s.ops_rdma_dc;
        ops_tcp += s.ops_tcp;
    }

    std::vector<double> all_lats;
    for (const auto& vl : worker_lats) {
        all_lats.insert(all_lats.end(), vl.begin(), vl.end());
    }

    const size_t report_buckets = std::min(num_buckets, static_cast<size_t>(duration_ms / kBucketMs));
    for (size_t b = 0; b < report_buckets; ++b) {
        const double kops = static_cast<double>(bucket_ops[b].load()) /
                            static_cast<double>(kBucketMs);
        std::printf("FANIN_TL client=%u t_ms=%zu kops_s=%.2f\n",
                    client_id, b * kBucketMs, kops);
    }

    std::printf(
        "FANIN_SUMMARY client=%u dc=%s push=%d rc_to=%u qps=%zu sw_count=%zu "
        "sw_p50_us=%.2f sw_p99_us=%.2f sw_max_us=%.2f op_p50_us=%.2f "
        "op_p99_us=%.2f op_max_us=%.2f ops_rc=%" PRIu64 " ops_dc=%" PRIu64
        " ops_tcp=%" PRIu64 " errors=%" PRIu64 "\n",
        client_id, dc_str.c_str(), bilateral_push ? 1 : 0, rc_to, num_qps,
        sw_lats_us.size(), Percentile(sw_lats_us, 50.0), Percentile(sw_lats_us, 99.0),
        Percentile(sw_lats_us, 100.0), Percentile(all_lats, 50.0),
        Percentile(all_lats, 99.0), Percentile(all_lats, 100.0),
        ops_rc, ops_dc, ops_tcp, errors.load());
    std::fflush(stdout);

    chs.clear();
    eng->Stop();
    free(buf);
    return (errors.load() == 0) ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s <agg_server|agg_client|fanin_server|fanin_client> ...\n",
                     argv[0]);
        return 1;
    }
    const std::string mode = argv[1];
    if (mode == "agg_server" && argc >= 8) {
        return RunAggServer(argv[2], argv[3], static_cast<uint16_t>(std::stoi(argv[4])),
                            argv[5], static_cast<uint16_t>(std::stoi(argv[6])),
                            std::stoull(argv[7]));
    }
    if (mode == "agg_client" && argc >= 11) {
        return RunAggClient(argv[2], argv[3], static_cast<uint16_t>(std::stoi(argv[4])),
                            argv[5], static_cast<uint16_t>(std::stoi(argv[6])),
                            argv[7], static_cast<uint16_t>(std::stoi(argv[8])),
                            std::stoull(argv[9]), std::stoull(argv[10]));
    }
    if (mode == "fanin_server" && argc >= 10) {
        return RunFaninServer(argv[2], std::stoi(argv[3]) != 0,
                              static_cast<uint8_t>(std::stoi(argv[4])),
                              argv[5], static_cast<uint16_t>(std::stoi(argv[6])),
                              argv[7], static_cast<uint16_t>(std::stoi(argv[8])),
                              std::stoull(argv[9]));
    }
    if (mode == "fanin_client" && argc >= 14) {
        return RunFaninClient(static_cast<uint32_t>(std::stoul(argv[2])),
                              argv[3], std::stoi(argv[4]) != 0,
                              static_cast<uint8_t>(std::stoi(argv[5])),
                              argv[6], static_cast<uint16_t>(std::stoi(argv[7])),
                              argv[8], static_cast<uint16_t>(std::stoi(argv[9])),
                              argv[10], static_cast<uint16_t>(std::stoi(argv[11])),
                              std::stoull(argv[12]), std::stoull(argv[13]));
    }
    std::fprintf(stderr, "Invalid args for mode '%s' (argc=%d)\n", mode.c_str(), argc);
    return 1;
}
