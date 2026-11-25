#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <numeric>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "raid/raid.h"

namespace {

using Clock = std::chrono::steady_clock;

std::atomic<bool> g_stop{false};

void HandleSignal(int) { g_stop.store(true); }

double ElapsedUs(Clock::time_point t0, Clock::time_point t1) {
    return std::chrono::duration<double, std::micro>(t1 - t0).count();
}

double ElapsedMs(Clock::time_point t0, Clock::time_point t1) {
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

struct LatencySummary {
    double p50_us = 0;
    double p95_us = 0;
    double p99_us = 0;
    double mean_us = 0;
    double kops = 0;
    double mbps = 0;
};

LatencySummary Summarize(std::vector<double>& samples, double total_us, uint32_t bytes) {
    LatencySummary s{};
    if (samples.empty()) {
        return s;
    }
    std::sort(samples.begin(), samples.end());
    auto pct = [&](double p) {
        size_t idx = static_cast<size_t>(p * static_cast<double>(samples.size() - 1));
        return samples[idx];
    };
    s.p50_us = pct(0.50);
    s.p95_us = pct(0.95);
    s.p99_us = pct(0.99);
    s.mean_us = std::accumulate(samples.begin(), samples.end(), 0.0) /
                static_cast<double>(samples.size());
    if (total_us > 0) {
        s.kops = (static_cast<double>(samples.size()) / total_us) * 1000.0;
        s.mbps = (static_cast<double>(samples.size()) * static_cast<double>(bytes)) / total_us;
    }
    return s;
}

int SetLink(const std::string& ifname, bool up) {
    if (ifname.empty() || ifname == "-") {
        return 0;
    }
    if (ifname == "enp1s0f0") {
        std::cerr << "[Error] Refusing to toggle management NIC " << ifname << "\n";
        return -1;
    }
    std::string cmd = "sudo -n ip link set " + ifname + (up ? " up" : " down");
    int rc = std::system(cmd.c_str());
    if (up) {
        if (ifname == "ens1f0") {
            if (std::system("sudo -n ip route replace 10.10.1.3/32 dev ens1f0 src 10.10.1.1 >/dev/null 2>&1") != 0) {}
        } else if (ifname == "ens1f1") {
            if (std::system("sudo -n ip route replace 10.10.1.4/32 dev ens1f1 src 10.10.1.2 >/dev/null 2>&1") != 0) {}
        }
    }
    return rc;
}

// ==================== Mode 1: Server ====================
int RunServer(int argc, char** argv) {
    if (argc < 5) {
        std::cerr << "Usage: " << argv[0]
                  << " server <bind_ip> <tcp_port> <rdma_config_json>\n";
        return 1;
    }
    const std::string bind_ip = argv[2];
    const uint16_t tcp_port = static_cast<uint16_t>(std::stoi(argv[3]));
    const std::string rdma_cfg = argv[4];

    raid::EngineConfig cfg{};
    cfg.enable_tcp = true;
    cfg.enable_rdma = !rdma_cfg.empty() && rdma_cfg != "none";
    if (cfg.enable_rdma) {
        cfg.rdma_config_file = rdma_cfg;
    }
    if (argc >= 6 && std::string(argv[5]) == "--hold-dc") {
        cfg.dc_policy = raid::DcBridgePolicy::kAlways;
        cfg.dc_enable_bg_rc_rebuild = false;
    }

    std::unique_ptr<raid::Engine> engine;
    raid::Status st = raid::Engine::Create(cfg, &engine);
    if (!st.ok()) {
        std::cerr << "[Server] Engine::Create failed: " << st.ToString() << "\n";
        return 1;
    }

    constexpr size_t kRegionBytes = 16u * 1024u * 1024u;  // 16 MiB shared RDMA/TCP region
    void* raw_mem = nullptr;
    if (posix_memalign(&raw_mem, 4096, kRegionBytes) != 0 || raw_mem == nullptr) {
        std::cerr << "[Server] posix_memalign failed\n";
        return 1;
    }
    std::memset(raw_mem, 0, kRegionBytes);

    raid::MemRegion mr{};
    st = engine->RegisterMemory(raw_mem, kRegionBytes, &mr);
    if (!st.ok()) {
        std::cerr << "[Server] RegisterMemory failed: " << st.ToString() << "\n";
        free(raw_mem);
        return 1;
    }

    raid::EndpointAddr addr{};
    addr.host = bind_ip;
    addr.tcp_port = tcp_port;
    st = engine->Listen(addr);
    if (!st.ok()) {
        std::cerr << "[Server] Listen failed: " << st.ToString() << "\n";
        free(raw_mem);
        return 1;
    }

    std::cout << "[R-AID Eval Server] listening tcp://" << bind_ip << ":"
              << engine->ListeningTcpPort()
              << " rdma_ready=" << (engine->RdmaAvailable() ? "yes" : "no")
              << " region_id=" << mr.region_id << " bytes=" << mr.size << std::endl;

    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    engine->Stop();
    free(raw_mem);
    return 0;
}

// ==================== Mode 2: Steady-State RDMA vs TCP Benchmark ====================
int RunSteady(int argc, char** argv) {
    if (argc < 9) {
        std::cerr << "Usage: " << argv[0]
                  << " steady <rdma_ip> <rdma_port> <tcp_primary_ip> <tcp_secondary_ip> <tcp_port>"
                     " <rdma_config_json> <out_csv>\n";
        return 1;
    }
    const std::string rdma_ip = argv[2];
    const uint16_t rdma_port = static_cast<uint16_t>(std::stoi(argv[3]));
    const std::string tcp_fast_ip = argv[4];
    const std::string tcp_fallback_ip = argv[5];
    const uint16_t tcp_port = static_cast<uint16_t>(std::stoi(argv[6]));
    const std::string rdma_cfg = argv[7];
    const std::string out_csv = argv[8];

    raid::EngineConfig cfg{};
    cfg.enable_tcp = true;
    cfg.enable_rdma = true;
    cfg.rdma_config_file = rdma_cfg;
    cfg.health.enable_auto_upgrade = false;

    std::unique_ptr<raid::Engine> engine;
    raid::Status st = raid::Engine::Create(cfg, &engine);
    if (!st.ok()) {
        std::cerr << "[Steady] Engine::Create failed: " << st.ToString() << "\n";
        return 1;
    }

    constexpr size_t kBufBytes = 512u * 1024u;
    void* local_buf = nullptr;
    if (posix_memalign(&local_buf, 4096, kBufBytes) != 0 || local_buf == nullptr) {
        std::cerr << "[Steady] posix_memalign failed\n";
        return 1;
    }
    std::memset(local_buf, 0x5A, kBufBytes);
    raid::MemRegion local_mr{};
    st = engine->RegisterMemory(local_buf, kBufBytes, &local_mr);
    if (!st.ok()) {
        std::cerr << "[Steady] RegisterMemory failed: " << st.ToString() << "\n";
        free(local_buf);
        return 1;
    }

    std::ofstream csv(out_csv);
    csv << "transport,op,bytes,iters,p50_us,p95_us,p99_us,mean_us,kops,mbps\n";

    auto bench_channel = [&](const std::string& label, raid::Channel& ch) {
        const std::vector<uint32_t> sizes = {8, 64, 256, 1024, 4096, 16384, 65536};
        for (const std::string& op : {"read", "write"}) {
            for (uint32_t sz : sizes) {
                const int warmup = (sz <= 4096) ? 100 : 20;
                const int iters = (sz <= 4096) ? 2000 : (sz <= 16384 ? 800 : 300);

                for (int i = 0; i < warmup; ++i) {
                    raid::Status s = (op == "read")
                                         ? ch.Read(local_buf, 4096, sz)
                                         : ch.Write(local_buf, 4096, sz,
                                                    raid::OpSemantics::kExactlyOnce);
                    if (!s.ok()) {
                        std::cerr << "[Steady] warmup failed (" << label << " " << op << " " << sz
                                  << "): " << s.ToString() << "\n";
                        return;
                    }
                }

                std::vector<double> samples;
                samples.reserve(static_cast<size_t>(iters));
                const auto wall0 = Clock::now();
                for (int i = 0; i < iters; ++i) {
                    const auto t0 = Clock::now();
                    raid::Status s = (op == "read")
                                         ? ch.Read(local_buf, 4096, sz)
                                         : ch.Write(local_buf, 4096, sz,
                                                    raid::OpSemantics::kExactlyOnce);
                    const auto t1 = Clock::now();
                    if (!s.ok()) {
                        std::cerr << "[Steady] op failed (" << label << " " << op << " " << sz
                                  << "): " << s.ToString() << "\n";
                        return;
                    }
                    samples.push_back(ElapsedUs(t0, t1));
                }
                const auto wall1 = Clock::now();
                const auto sum = Summarize(samples, ElapsedUs(wall0, wall1), sz);
                csv << label << "," << op << "," << sz << "," << iters << ","
                    << std::fixed << std::setprecision(3) << sum.p50_us << "," << sum.p95_us << ","
                    << sum.p99_us << "," << sum.mean_us << "," << sum.kops << "," << sum.mbps
                    << "\n";
                std::cout << "[Steady] " << std::setw(10) << label << " " << std::setw(5) << op
                          << " " << std::setw(6) << sz << "B  p50=" << std::fixed
                          << std::setprecision(2) << sum.p50_us << "us  p99=" << sum.p99_us
                          << "us  kops=" << sum.kops << "  MB/s=" << sum.mbps << std::endl;
            }
        }

        // CAS benchmark (8 bytes).
        {
            uint64_t cur = 0;
            (void)ch.Write(&cur, 0, sizeof(cur));
            const int iters = 1500;
            std::vector<double> samples;
            samples.reserve(iters);
            const auto wall0 = Clock::now();
            for (int i = 0; i < iters; ++i) {
                uint64_t expected = static_cast<uint64_t>(i);
                uint64_t desired = expected + 1;
                uint64_t old_val = 0;
                const auto t0 = Clock::now();
                raid::Status s = ch.CompareAndSwap(&old_val, 0, expected, desired);
                const auto t1 = Clock::now();
                if (!s.ok() || old_val != expected) {
                    std::cerr << "[Steady] CAS mismatch (" << label << "): status=" << s.ToString()
                              << " expected=" << expected << " got=" << old_val << "\n";
                    return;
                }
                samples.push_back(ElapsedUs(t0, t1));
            }
            const auto wall1 = Clock::now();
            const auto sum = Summarize(samples, ElapsedUs(wall0, wall1), 8);
            csv << label << ",cas,8," << iters << "," << std::fixed << std::setprecision(3)
                << sum.p50_us << "," << sum.p95_us << "," << sum.p99_us << "," << sum.mean_us
                << "," << sum.kops << "," << sum.mbps << "\n";
            std::cout << "[Steady] " << std::setw(10) << label << "   cas      8B  p50="
                      << std::fixed << std::setprecision(2) << sum.p50_us
                      << "us  p99=" << sum.p99_us << "us  kops=" << sum.kops << std::endl;
        }
    };

    // 1) RDMA_RC via R-AID unified Channel
    {
        raid::EndpointAddr peer{};
        peer.host = rdma_ip;
        peer.rdma_port = rdma_port;
        peer.tcp_host = tcp_fast_ip;
        peer.tcp_port = tcp_port;
        std::unique_ptr<raid::Channel> ch;
        st = engine->Connect(peer, &ch);
        if (!st.ok()) {
            std::cerr << "[Steady] Connect RDMA failed: " << st.ToString() << "\n";
            free(local_buf);
            return 1;
        }
        (void)ch->SetPolicy(raid::TransportPolicy::kForceRdma);
        bench_channel("rdma_rc", *ch);
        // 2) TCP on 100GbE NIC (same fabric)
        (void)ch->SetPolicy(raid::TransportPolicy::kForceTcp);
        bench_channel("tcp_100g", *ch);
        ch->Close();
    }

    // 3) TCP on secondary experimental data NIC (e.g. ens1f1 10.10.1.4)
    if (!tcp_fallback_ip.empty() && tcp_fallback_ip != tcp_fast_ip) {
        raid::EndpointAddr peer{};
        peer.host = tcp_fallback_ip;
        peer.tcp_host = tcp_fallback_ip;
        peer.tcp_port = tcp_port;
        peer.rdma_port = 0;
        std::unique_ptr<raid::Channel> ch;
        st = engine->Connect(peer, &ch);
        if (st.ok()) {
            bench_channel("tcp_nic1", *ch);
            ch->Close();
        } else {
            std::cerr << "[Steady] Warning: Connect TCP secondary NIC failed: " << st.ToString() << "\n";
        }
    }

    csv.close();
    free(local_buf);
    std::cout << "[Steady] wrote " << out_csv << std::endl;
    return 0;
}

// ==================== Mode 3: Real Hardware Downgrade & Upgrade Timeline ====================
int RunTimeline(int argc, char** argv) {
    if (argc < 11) {
        std::cerr << "Usage: " << argv[0]
                  << " timeline <rdma_ip> <rdma_port> <tcp_fallback_ip> <tcp_port>"
                     " <rdma_config_json> <if0> <if1> <out_timeline_csv> <out_events_csv>\n";
        return 1;
    }

    const std::string rdma_ip = argv[2];
    const uint16_t rdma_port = static_cast<uint16_t>(std::stoi(argv[3]));
    const std::string tcp_fallback_ip = argv[4];
    const uint16_t tcp_port = static_cast<uint16_t>(std::stoi(argv[5]));
    const std::string rdma_cfg = argv[6];
    const std::string if0 = argv[7];
    const std::string if1 = argv[8];
    const std::string out_timeline = argv[9];
    const std::string out_events = argv[10];

    raid::EngineConfig cfg{};
    cfg.enable_tcp = true;
    cfg.enable_rdma = true;
    cfg.rdma_config_file = rdma_cfg;
    cfg.default_policy = raid::TransportPolicy::kAuto;
    cfg.health.initial_cooldown_ms = 500;
    cfg.health.max_cooldown_ms = 2000;
    cfg.health.probe_interval_ms = 250;
    cfg.health.upgrade_success_threshold = 3;
    cfg.health.op_timeout_ms = 2000;
    cfg.health.enable_auto_upgrade = true;

    std::unique_ptr<raid::Engine> engine;
    raid::Status st = raid::Engine::Create(cfg, &engine);
    if (!st.ok()) {
        std::cerr << "[Timeline] Engine::Create failed: " << st.ToString() << "\n";
        return 1;
    }

    constexpr uint32_t kPayloadBytes = 4096;
    void* write_buf = nullptr;
    void* read_buf = nullptr;
    if (posix_memalign(&write_buf, 4096, kPayloadBytes) != 0 ||
        posix_memalign(&read_buf, 4096, kPayloadBytes) != 0) {
        std::cerr << "[Timeline] posix_memalign failed\n";
        return 1;
    }
    raid::MemRegion mr_w{}, mr_r{};
    (void)engine->RegisterMemory(write_buf, kPayloadBytes, &mr_w);
    (void)engine->RegisterMemory(read_buf, kPayloadBytes, &mr_r);

    const auto start_wall = Clock::now();

    struct LoggedEvent {
        double t_ms;
        std::string kind;
        std::string from;
        std::string to;
        uint64_t epoch;
        std::string detail;
    };
    std::mutex ev_mu;
    std::vector<LoggedEvent> events;
    auto record_event = [&](const std::string& kind, const std::string& from,
                            const std::string& to, uint64_t epoch, const std::string& detail) {
        const double t_ms = ElapsedMs(start_wall, Clock::now());
        std::lock_guard<std::mutex> lock(ev_mu);
        events.push_back({t_ms, kind, from, to, epoch, detail});
        std::cout << "[EVENT t=" << std::fixed << std::setprecision(1) << t_ms << "ms] " << kind
                  << " " << from << " -> " << to << " epoch=" << epoch << " (" << detail << ")"
                  << std::endl;
    };

    engine->SetTransportSwitchCallback([&](const raid::TransportSwitchEvent& ev) {
        record_event("transport_switch", raid::TransportKindName(ev.from),
                     raid::TransportKindName(ev.to), ev.epoch, ev.reason);
    });

    raid::EndpointAddr peer{};
    peer.host = rdma_ip;
    peer.rdma_port = rdma_port;
    peer.tcp_host = tcp_fallback_ip;
    peer.tcp_port = tcp_port;

    std::unique_ptr<raid::Channel> ch;
    st = engine->Connect(peer, &ch);
    if (!st.ok()) {
        std::cerr << "[Timeline] Connect failed: " << st.ToString() << "\n";
        free(write_buf);
        free(read_buf);
        return 1;
    }

    std::cout << "[Timeline] Connected! Initial transport="
              << raid::TransportKindName(ch->CurrentTransport()) << std::endl;

    struct SampleRow {
        double t_ms;
        std::string transport;
        uint64_t ops_in_bucket;
        double kops;
        double mbps;
        double p50_us;
        uint64_t errors;
    };
    std::vector<SampleRow> rows;
    std::mutex sample_mu;
    std::vector<double> bucket_lats;
    uint64_t bucket_ops = 0;
    uint64_t total_ops = 0;
    uint64_t total_errors = 0;
    uint64_t verify_mismatches = 0;

    std::atomic<bool> done{false};
    std::atomic<bool> upgraded_observed{false};

    const std::string if_label = if1.empty() ? if0 : (if0 + "+" + if1);
    const std::string down_detail = if1.empty() ? "rdma_nic_down" : "both_rdma_nics_down";
    const std::string up_detail = if1.empty() ? "rdma_nic_up" : "both_rdma_nics_up";

    // Fault injector thread:
    //   t = 2.0s: bring RDMA interface(s) DOWN -> forces RDMA -> TCP downgrade (experimental NICs only)
    //   wait until TCP fallback runs for ~4s, then restore RDMA interface(s) UP -> triggers TCP -> RDMA upgrade
    //   wait until upgraded + 2.5s post-upgrade steady state (max 25s total)
    std::thread fault_thread([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
        record_event("fault_inject", if_label, "DOWN", ch->GetStats().epoch, down_detail);
        SetLink(if0, false);
        SetLink(if1, false);

        std::this_thread::sleep_for(std::chrono::milliseconds(7000));
        record_event("link_restore", if_label, "UP", ch->GetStats().epoch, up_detail);
        SetLink(if0, true);
        SetLink(if1, true);

        const auto restore_t = Clock::now();
        while (!done.load() && ElapsedMs(restore_t, Clock::now()) < 15000.0) {
            if (ch->CurrentTransport() != raid::TransportKind::kTcp &&
                ch->GetStats().upgrades > 0) {
                upgraded_observed.store(true);
                std::this_thread::sleep_for(std::chrono::milliseconds(2500));
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        done.store(true);
    });

    // Sampler thread: emits 100 ms buckets.
    std::thread sampler_thread([&]() {
        auto prev_t = Clock::now();
        while (!done.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const auto now = Clock::now();
            const double dt_ms = ElapsedMs(prev_t, now);
            prev_t = now;

            std::vector<double> lats;
            uint64_t ops = 0;
            uint64_t errs = 0;
            {
                std::lock_guard<std::mutex> lock(sample_mu);
                lats.swap(bucket_lats);
                ops = bucket_ops;
                bucket_ops = 0;
                errs = total_errors;
            }
            double p50 = 0.0;
            if (!lats.empty()) {
                std::sort(lats.begin(), lats.end());
                p50 = lats[lats.size() / 2];
            }
            const double kops = (dt_ms > 0) ? (static_cast<double>(ops) / dt_ms) : 0.0;
            const double mbps = (dt_ms > 0)
                                    ? (static_cast<double>(ops) * kPayloadBytes / (dt_ms * 1000.0))
                                    : 0.0;
            rows.push_back({ElapsedMs(start_wall, now),
                            raid::TransportKindName(ch->CurrentTransport()),
                            ops,
                            kops,
                            mbps,
                            p50,
                            errs});
        }
    });

    // Main workload loop: write unique sequence pattern every op, verify periodically.
    uint64_t seq = 1;
    while (!done.load()) {
        std::memset(write_buf, static_cast<int>(seq & 0xFF), kPayloadBytes);
        std::memcpy(write_buf, &seq, sizeof(seq));
        const uint64_t offset = 4096 + ((seq % 64) * kPayloadBytes);

        const auto t0 = Clock::now();
        raid::Status s = ch->Write(write_buf, offset, kPayloadBytes, raid::OpSemantics::kExactlyOnce);
        const auto t1 = Clock::now();

        if (!s.ok()) {
            std::lock_guard<std::mutex> lock(sample_mu);
            ++total_errors;
            std::cerr << "[Timeline] Op error at seq=" << seq << ": " << s.ToString() << "\n";
        } else {
            // Every 50th op, read back and verify exact bytes across whichever transport is active.
            if ((seq % 50) == 0) {
                raid::Status rs = ch->Read(read_buf, offset, kPayloadBytes);
                if (!rs.ok() || std::memcmp(read_buf, write_buf, kPayloadBytes) != 0) {
                    ++verify_mismatches;
                }
            }
            std::lock_guard<std::mutex> lock(sample_mu);
            ++bucket_ops;
            ++total_ops;
            bucket_lats.push_back(ElapsedUs(t0, t1));
        }
        ++seq;
    }

    fault_thread.join();
    sampler_thread.join();

    // Ensure links are restored UP before exit.
    SetLink(if0, true);
    SetLink(if1, true);

    const auto stats = ch->GetStats();
    std::cout << "[Timeline Summary] total_ops=" << total_ops << " errors=" << total_errors
              << " verify_mismatches=" << verify_mismatches
              << " ops_rdma_rc=" << stats.ops_rdma_rc << " ops_rdma_dc=" << stats.ops_rdma_dc
              << " ops_tcp=" << stats.ops_tcp << " downgrades=" << stats.downgrades
              << " upgrades=" << stats.upgrades << " probes_sent=" << stats.probes_sent
              << " probes_ok=" << stats.probes_succeeded
              << " final_transport=" << raid::TransportKindName(stats.active_transport)
              << std::endl;

    std::ofstream tcsv(out_timeline);
    tcsv << "t_ms,transport,ops,kops,mbps,p50_us,errors\n";
    for (const auto& r : rows) {
        tcsv << std::fixed << std::setprecision(2) << r.t_ms << "," << r.transport << "," << r.ops_in_bucket
             << "," << r.kops << "," << r.mbps << "," << r.p50_us << "," << r.errors << "\n";
    }
    tcsv.close();

    std::ofstream ecsv(out_events);
    ecsv << "t_ms,kind,from,to,epoch,detail\n";
    for (const auto& e : events) {
        ecsv << std::fixed << std::setprecision(2) << e.t_ms << "," << e.kind << "," << e.from
             << "," << e.to << "," << e.epoch << "," << e.detail << "\n";
    }
    ecsv.close();

    ch->Close();
    free(write_buf);
    free(read_buf);
    return (total_errors == 0 && verify_mismatches == 0 && stats.downgrades >= 1 &&
            stats.upgrades >= 1)
               ? 0
               : 1;
}

// ==================== Mode 4: Multi-Cycle Reliability Stress ====================
int RunCycles(int argc, char** argv) {
    if (argc < 10) {
        std::cerr << "Usage: " << argv[0]
                  << " cycles <rdma_ip> <rdma_port> <tcp_fallback_ip> <tcp_port>"
                     " <rdma_config_json> <if0> <if1> <num_cycles>\n";
        return 1;
    }
    const std::string rdma_ip = argv[2];
    const uint16_t rdma_port = static_cast<uint16_t>(std::stoi(argv[3]));
    const std::string tcp_fallback_ip = argv[4];
    const uint16_t tcp_port = static_cast<uint16_t>(std::stoi(argv[5]));
    const std::string rdma_cfg = argv[6];
    const std::string if0 = argv[7];
    const std::string if1 = argv[8];
    const int num_cycles = std::stoi(argv[9]);

    raid::EngineConfig cfg{};
    cfg.enable_tcp = true;
    cfg.enable_rdma = true;
    cfg.rdma_config_file = rdma_cfg;
    cfg.default_policy = raid::TransportPolicy::kAuto;
    cfg.health.initial_cooldown_ms = 400;
    cfg.health.max_cooldown_ms = 2000;
    cfg.health.probe_interval_ms = 250;
    cfg.health.upgrade_success_threshold = 3;
    cfg.health.enable_auto_upgrade = true;

    std::unique_ptr<raid::Engine> engine;
    if (!raid::Engine::Create(cfg, &engine).ok()) {
        return 1;
    }

    raid::EndpointAddr peer{};
    peer.host = rdma_ip;
    peer.rdma_port = rdma_port;
    peer.tcp_host = tcp_fallback_ip;
    peer.tcp_port = tcp_port;

    std::unique_ptr<raid::Channel> ch;
    if (!engine->Connect(peer, &ch).ok()) {
        std::cerr << "[Cycles] Connect failed\n";
        return 1;
    }

    uint64_t expected = 0;
    if (!ch->Write(&expected, 0, sizeof(expected)).ok()) {
        return 1;
    }

    for (int c = 1; c <= num_cycles; ++c) {
        // 1. Run 20 verified CAS increments on RDMA.
        for (int i = 0; i < 20; ++i) {
            uint64_t old_v = 0;
            if (!ch->CompareAndSwap(&old_v, 0, expected, expected + 1).ok() || old_v != expected) {
                std::cerr << "[Cycles] Pre-fault CAS mismatch at cycle " << c << "\n";
                return 1;
            }
            ++expected;
        }

        // 2. Kill both RDMA links and run 20 verified CAS increments -> must downgrade to TCP.
        const auto t_down = Clock::now();
        SetLink(if0, false);
        SetLink(if1, false);
        double downgrade_ms = -1;
        for (int i = 0; i < 20; ++i) {
            uint64_t old_v = 0;
            raid::Status s = ch->CompareAndSwap(&old_v, 0, expected, expected + 1);
            if (!s.ok() || old_v != expected) {
                std::cerr << "[Cycles] During-fault CAS mismatch at cycle " << c
                          << " err=" << s.ToString() << " exp=" << expected << " got=" << old_v
                          << "\n";
                SetLink(if0, true);
                SetLink(if1, true);
                return 1;
            }
            ++expected;
            if (downgrade_ms < 0 && ch->CurrentTransport() == raid::TransportKind::kTcp) {
                downgrade_ms = ElapsedMs(t_down, Clock::now());
            }
        }

        // 3. Restore both RDMA links and wait for auto-upgrade while continuing verified CAS ops.
        const auto t_up = Clock::now();
        SetLink(if0, true);
        SetLink(if1, true);
        double upgrade_ms = -1;
        while (ElapsedMs(t_up, Clock::now()) < 15000.0) {
            uint64_t old_v = 0;
            raid::Status s = ch->CompareAndSwap(&old_v, 0, expected, expected + 1);
            if (!s.ok() || old_v != expected) {
                std::cerr << "[Cycles] Post-restore CAS mismatch at cycle " << c << "\n";
                return 1;
            }
            ++expected;
            if (ch->CurrentTransport() != raid::TransportKind::kTcp) {
                upgrade_ms = ElapsedMs(t_up, Clock::now());
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        uint64_t read_val = 0;
        if (!ch->Read(&read_val, 0, sizeof(read_val)).ok() || read_val != expected) {
            std::cerr << "[Cycles] Final verify mismatch at cycle " << c << "\n";
            return 1;
        }
        std::cout << "[Cycle " << c << "/" << num_cycles << "] PASS  expected=" << expected
                  << " downgrade_ms=" << std::fixed << std::setprecision(1) << downgrade_ms
                  << " upgrade_ms=" << upgrade_ms
                  << " transport=" << raid::TransportKindName(ch->CurrentTransport()) << std::endl;
        if (upgrade_ms < 0) {
            std::cerr << "[Cycles] Did not upgrade back to RDMA within 15s on cycle " << c << "\n";
            return 1;
        }
    }

    auto stats = ch->GetStats();
    std::cout << "[Cycles Summary] cycles=" << num_cycles << " total_verified_cas=" << expected
              << " downgrades=" << stats.downgrades << " upgrades=" << stats.upgrades
              << " ops_rdma_rc=" << stats.ops_rdma_rc << " ops_tcp=" << stats.ops_tcp << std::endl;
    ch->Close();
    return 0;
}

// ==================== Mode 5: 3-Tier Experimental-NIC Timeline (RC -> DC -> TCP -> RC) ====================
int RunTimeline3(int argc, char** argv) {
    if (argc < 11) {
        std::cerr << "Usage: " << argv[0]
                  << " timeline3 <rdma_ip> <rdma_port> <tcp_fallback_ip> <tcp_port>"
                     " <rdma_config_json> <if0> <if1> <out_timeline_csv> <out_events_csv>\n";
        return 1;
    }

    const std::string rdma_ip = argv[2];
    const uint16_t rdma_port = static_cast<uint16_t>(std::stoi(argv[3]));
    const std::string tcp_fallback_ip = argv[4];
    const uint16_t tcp_port = static_cast<uint16_t>(std::stoi(argv[5]));
    const std::string rdma_cfg = argv[6];
    const std::string if0 = argv[7];
    const std::string if1 = argv[8];
    const std::string out_timeline = argv[9];
    const std::string out_events = argv[10];

    raid::EngineConfig cfg{};
    cfg.enable_rdma = true;
    cfg.enable_tcp = true;
    cfg.rdma_config_file = rdma_cfg;
    cfg.default_policy = raid::TransportPolicy::kAuto;
    cfg.dc_policy = raid::DcBridgePolicy::kAlways;
    cfg.dc_enable_bg_rc_rebuild = false;  // Hold L1 RDMA_DC plateau until Phase 2 fault!
    cfg.health.initial_cooldown_ms = 200;
    cfg.health.max_cooldown_ms = 1000;
    cfg.health.probe_interval_ms = 250;
    cfg.health.upgrade_success_threshold = 3;
    cfg.health.op_timeout_ms = 2000;
    cfg.health.enable_auto_upgrade = true;

    std::unique_ptr<raid::Engine> engine;
    raid::Status st = raid::Engine::Create(cfg, &engine);
    if (!st.ok()) {
        std::cerr << "[Timeline3] Engine::Create failed: " << st.ToString() << "\n";
        return 1;
    }

    constexpr size_t kBufBytes = 64u * 1024u;
    void* local_buf = nullptr;
    if (posix_memalign(&local_buf, 4096, kBufBytes) != 0) {
        return 1;
    }
    std::memset(local_buf, 0, kBufBytes);
    raid::MemRegion local_mr{};
    st = engine->RegisterMemory(local_buf, kBufBytes, &local_mr);
    if (!st.ok()) {
        free(local_buf);
        return 1;
    }

    struct EventRow {
        double t_ms;
        std::string kind;
        std::string from;
        std::string to;
        uint64_t epoch;
        std::string detail;
    };
    std::mutex ev_mu;
    std::vector<EventRow> events;
    const auto start_tp = Clock::now();
    auto record_event = [&](const std::string& kind, const std::string& from,
                            const std::string& to, uint64_t epoch, const std::string& detail) {
        const double t_ms = ElapsedMs(start_tp, Clock::now());
        std::lock_guard<std::mutex> lock(ev_mu);
        events.push_back({t_ms, kind, from, to, epoch, detail});
        std::cout << "[EVENT t=" << std::fixed << std::setprecision(1) << t_ms << "ms] "
                  << kind << " " << from << " -> " << to << " epoch=" << epoch
                  << " (" << detail << ")" << std::endl;
    };

    raid::EndpointAddr peer{};
    peer.host = rdma_ip;
    peer.rdma_port = rdma_port;
    peer.tcp_host = tcp_fallback_ip;
    peer.tcp_port = tcp_port;

    std::unique_ptr<raid::Channel> ch;
    st = engine->Connect(peer, &ch);
    if (!st.ok()) {
        std::cerr << "[Timeline3] Connect failed: " << st.ToString() << "\n";
        free(local_buf);
        return 1;
    }
    ch->SetSwitchCallback([&](const raid::TransportSwitchEvent& ev) {
        record_event("transport_switch", raid::TransportKindName(ev.from),
                     raid::TransportKindName(ev.to), ev.epoch, ev.reason);
    });
    std::cout << "[Timeline3] Connected! Initial transport="
              << raid::TransportKindName(ch->CurrentTransport()) << std::endl;

    std::atomic<bool> done{false};
    std::thread fault_thread([&]() {
        // Phase 1 (t=2.0s): bring ens1f0 DOWN -> Tier 0 (RDMA_RC) fails over to Tier 1 (RDMA_DC on ens1f1).
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
        record_event("fault_inject", if0, "DOWN", ch->GetStats().epoch, "nic0_down_expect_dcqp");
        SetLink(if0, false);

        // Phase 2 (t=6.0s): delete ens1f1's RoCEv2 IP (10.10.1.2/24) while keeping ens1f1 UP and
        // secondary IP 10.10.2.2/24 alive -> RoCEv2 GID vanishes on mlx5_3 -> Tier 1 (RDMA_DC)
        // downgrades to Tier 2 (TCP over ens1f1 10.10.2.4)!
        std::this_thread::sleep_for(std::chrono::milliseconds(4000));
        record_event("fault_inject", if1 + "_roce", "DOWN", ch->GetStats().epoch,
                     "nic1_roce_gid_removed_expect_tcp");
        (void)std::system(("sudo -n ip addr del 10.10.1.2/24 dev " + if1).c_str());

        // Phase 3 (t=14.0s): restore ens1f1 RoCEv2 IP + bring ens1f0 UP -> auto-upgrade TCP -> RDMA_RC.
        std::this_thread::sleep_for(std::chrono::milliseconds(8000));
        record_event("link_restore", if0 + "+" + if1, "UP", ch->GetStats().epoch,
                     "rdma_restored_expect_upgrade");
        (void)std::system(("sudo -n ip addr replace 10.10.1.2/24 dev " + if1).c_str());
        SetLink(if0, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        (void)std::system(("sudo -n ip route replace 10.10.1.3/32 dev " + if0 + " src 10.10.1.1").c_str());
        (void)std::system(("sudo -n ip route replace 10.10.1.4/32 dev " + if1 + " src 10.10.1.2").c_str());

        const auto restore_t = Clock::now();
        while (!done.load() && ElapsedMs(restore_t, Clock::now()) < 15000.0) {
            if (ch->CurrentTransport() == raid::TransportKind::kRdmaRc &&
                ch->GetStats().upgrades > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2500));
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        done.store(true);
    });

    struct BucketRow {
        double t_ms;
        std::string transport;
        uint64_t ops;
        double kops;
        double mbps;
        double p50_us;
        uint64_t errors;
    };
    std::vector<BucketRow> buckets;
    buckets.reserve(400);

    constexpr size_t kPayloadBytes = 4096;
    uint64_t seq = 1;
    uint64_t total_ops = 0;
    uint64_t total_errors = 0;
    uint64_t verify_mismatches = 0;

    std::atomic<uint64_t> bucket_ops{0};
    std::atomic<uint64_t> bucket_errs{0};
    std::mutex lat_mu;
    std::vector<double> bucket_lats;
    bucket_lats.reserve(40000);

    std::thread sampler([&]() {
        auto last_tp = Clock::now();
        while (!done.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const auto now = Clock::now();
            const double dt_s = ElapsedUs(last_tp, now) / 1e6;
            last_tp = now;
            const uint64_t ops = bucket_ops.exchange(0);
            const uint64_t errs = bucket_errs.exchange(0);
            std::vector<double> lats;
            {
                std::lock_guard<std::mutex> lock(lat_mu);
                lats.swap(bucket_lats);
            }
            double p50 = 0.0;
            if (!lats.empty()) {
                std::sort(lats.begin(), lats.end());
                p50 = lats[lats.size() / 2];
            }
            const double kops = dt_s > 0 ? (static_cast<double>(ops) / dt_s) / 1e3 : 0.0;
            const double mbps =
                dt_s > 0 ? (static_cast<double>(ops) * kPayloadBytes / dt_s) / 1e6 : 0.0;
            buckets.push_back({ElapsedMs(start_tp, now),
                               raid::TransportKindName(ch->CurrentTransport()),
                               ops, kops, mbps, p50, errs});
        }
    });

    auto* wbuf = static_cast<uint64_t*>(local_buf);
    auto* rbuf = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(local_buf) + kPayloadBytes);
    while (!done.load() && !g_stop.load()) {
        wbuf[0] = seq;
        wbuf[(kPayloadBytes / sizeof(uint64_t)) - 1] = seq ^ 0xA5A55A5AA5A55A5AULL;
        const uint64_t offset = ((seq % 256) * kPayloadBytes);

        const auto t0 = Clock::now();
        raid::Status s = ch->Write(wbuf, offset, kPayloadBytes);
        const double lat_us = ElapsedUs(t0, Clock::now());
        if (s.ok()) {
            ++total_ops;
            bucket_ops.fetch_add(1);
            {
                std::lock_guard<std::mutex> lock(lat_mu);
                bucket_lats.push_back(lat_us);
            }
            if ((seq % 64) == 0) {
                raid::Status rs = ch->Read(rbuf, offset, kPayloadBytes);
                if (!rs.ok() || rbuf[0] != seq ||
                    rbuf[(kPayloadBytes / sizeof(uint64_t)) - 1] !=
                        (seq ^ 0xA5A55A5AA5A55A5AULL)) {
                    ++verify_mismatches;
                }
            }
        } else {
            ++total_errors;
            bucket_errs.fetch_add(1);
            std::cerr << "[Timeline3] Op error at seq=" << seq << ": " << s.ToString() << "\n";
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ++seq;
    }

    if (fault_thread.joinable()) fault_thread.join();
    if (sampler.joinable()) sampler.join();

    // Always restore ens1f0 and ens1f1 IP.
    (void)std::system(("sudo -n ip addr replace 10.10.1.2/24 dev " + if1).c_str());
    SetLink(if0, true);

    const auto stats = ch->GetStats();
    std::cout << "[Timeline3 Summary] total_ops=" << total_ops << " errors=" << total_errors
              << " verify_mismatches=" << verify_mismatches
              << " ops_rdma_rc=" << stats.ops_rdma_rc
              << " ops_rdma_dc=" << stats.ops_rdma_dc
              << " ops_tcp=" << stats.ops_tcp
              << " downgrades=" << stats.downgrades << " upgrades=" << stats.upgrades
              << " probes_sent=" << stats.probes_sent << " probes_ok=" << stats.probes_succeeded
              << " final_transport=" << raid::TransportKindName(ch->CurrentTransport()) << std::endl;

    std::ofstream tf(out_timeline);
    tf << "t_ms,transport,ops,kops,mbps,p50_us,errors\n";
    for (const auto& b : buckets) {
        tf << std::fixed << std::setprecision(2) << b.t_ms << "," << b.transport << "," << b.ops
           << "," << b.kops << "," << b.mbps << "," << b.p50_us << "," << b.errors << "\n";
    }
    std::ofstream ef(out_events);
    ef << "t_ms,kind,from,to,epoch,detail\n";
    for (const auto& e : events) {
        ef << std::fixed << std::setprecision(2) << e.t_ms << "," << e.kind << "," << e.from
           << "," << e.to << "," << e.epoch << "," << e.detail << "\n";
    }
    ch->Close();
    free(local_buf);
    return (total_errors == 0 && verify_mismatches == 0 && stats.downgrades >= 2 &&
            stats.upgrades >= 1)
               ? 0
               : 1;
}

// ==================== Mode 6: Blind Full Retransmit vs. R-AID Log Recovery Error-Rate Eval ====================
int RunRetransmitEval(int argc, char** argv) {
    if (argc < 9) {
        std::cerr << "Usage: " << argv[0]
                  << " retransmit_eval <rdma_ip> <rdma_port> <tcp_fallback_ip> <tcp_port>"
                     " <rdma_config_json> <if0> <trials_per_mode> <out_csv>\n";
        return 1;
    }

    const std::string rdma_ip = argv[2];
    const uint16_t rdma_port = static_cast<uint16_t>(std::stoi(argv[3]));
    const std::string tcp_fallback_ip = argv[4];
    const uint16_t tcp_port = static_cast<uint16_t>(std::stoi(argv[5]));
    const std::string rdma_cfg = argv[6];
    const std::string if0 = argv[7];
    const int trials = std::stoi(argv[8]);
    const std::string out_csv = (argc >= 10) ? argv[9] : "/tmp/retransmit_eval.csv";

    std::ofstream csv(out_csv);
    csv << "workload,mode,trial,pre_failure,post_failure,mid_2phase_uid,error,error_kind,downgrade_ms\n";

    std::mt19937 rng(20261124);
    std::uniform_int_distribution<int> delay_ms_dist(150, 420);

    // Helper: wait until if0 has carrier & RDMA port is ready.
    auto restore_if0 = [&]() {
        SetLink(if0, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(3500));
        (void)std::system(("sudo -n ip route replace 10.10.1.3/32 dev " + if0 + " src 10.10.1.1").c_str());
    };

    // Dedicated TCP observer engine on ens1f1 (never touches ens1f0 or management NIC).
    raid::EngineConfig tcp_cfg{};
    tcp_cfg.enable_rdma = false;
    tcp_cfg.enable_tcp = true;
    tcp_cfg.default_policy = raid::TransportPolicy::kForceTcp;
    std::unique_ptr<raid::Engine> obs_engine;
    if (!raid::Engine::Create(tcp_cfg, &obs_engine).ok()) {
        std::cerr << "[RetransmitEval] Observer engine create failed\n";
        return 1;
    }
    raid::EndpointAddr obs_peer{};
    obs_peer.host = tcp_fallback_ip;
    obs_peer.tcp_host = tcp_fallback_ip;
    obs_peer.tcp_port = tcp_port;
    std::unique_ptr<raid::Channel> obs_ch;
    if (!obs_engine->Connect(obs_peer, &obs_ch).ok()) {
        std::cerr << "[RetransmitEval] Observer TCP connect failed\n";
        return 1;
    }

    // Single persistent R-AID engine + channel reused across all trials via fast auto-upgrade.
    raid::EngineConfig cfg{};
    cfg.enable_rdma = true;
    cfg.enable_tcp = true;
    cfg.rdma_config_file = rdma_cfg;
    cfg.default_policy = raid::TransportPolicy::kAuto;
    cfg.health.initial_cooldown_ms = 200;
    cfg.health.max_cooldown_ms = 1000;
    cfg.health.probe_interval_ms = 200;
    cfg.health.upgrade_success_threshold = 2;
    cfg.health.op_timeout_ms = 2000;
    cfg.health.enable_auto_upgrade = true;

    std::unique_ptr<raid::Engine> engine;
    if (!raid::Engine::Create(cfg, &engine).ok()) {
        std::cerr << "[RetransmitEval] R-AID engine create failed\n";
        return 1;
    }
    raid::EndpointAddr peer{};
    peer.host = rdma_ip;
    peer.rdma_port = rdma_port;
    peer.tcp_host = tcp_fallback_ip;
    peer.tcp_port = tcp_port;
    std::unique_ptr<raid::Channel> ch;
    if (!engine->Connect(peer, &ch).ok() || ch->CurrentTransport() != raid::TransportKind::kRdmaRc) {
        std::cerr << "[RetransmitEval] Initial RDMA connect failed\n";
        return 1;
    }

    auto restore_and_upgrade = [&]() -> bool {
        SetLink(if0, true);
        const auto t0 = Clock::now();
        while (ElapsedMs(t0, Clock::now()) < 15000.0) {
            if (ch->CurrentTransport() == raid::TransportKind::kRdmaRc) {
                (void)std::system(("sudo -n ip route replace 10.10.1.3/32 dev " + if0 + " src 10.10.1.1").c_str());
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return ch->CurrentTransport() == raid::TransportKind::kRdmaRc;
    };

    auto run_cas_trials = [&](bool blind) {
        const std::string mode_name = blind ? "blind_retransmit" : "raid_selective";
        ch->SetBlindRetransmit(blind);
        int err_cnt = 0, pre_cnt = 0, post_cnt = 0, uid_cnt = 0, ok_cnt = 0;

        for (int t = 1; t <= trials; ++t) {
            if (ch->CurrentTransport() != raid::TransportKind::kRdmaRc && !restore_and_upgrade()) {
                std::cerr << "[RetransmitEval] CAS trial " << t << " failed to upgrade back to RDMA\n";
                continue;
            }
            uint64_t expected = 1000000ULL * static_cast<uint64_t>(t);
            const uint64_t cas_offset = 0;
            (void)obs_ch->Write(&expected, cas_offset, sizeof(expected));
            const uint64_t post_skip_before = ch->GetStats().post_failure_skipped;

            std::atomic<bool> stop_cut{false};
            const int cut_delay = delay_ms_dist(rng);
            std::chrono::steady_clock::time_point cut_tp;
            std::thread cutter([&]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(cut_delay));
                if (!stop_cut.load()) {
                    cut_tp = Clock::now();
                    SetLink(if0, false);
                }
            });

            bool downgraded = false;
            bool trial_err = false;
            std::string err_kind = "none";
            int is_pre = 0, is_post = 0, is_uid = 0;
            double dg_ms = 0.0;

            while (!downgraded) {
                uint64_t old_v = 0;
                raid::Status s = ch->CompareAndSwap(&old_v, cas_offset, expected, expected + 1);
                if (ch->CurrentTransport() == raid::TransportKind::kTcp) {
                    downgraded = true;
                    dg_ms = ElapsedMs(cut_tp, Clock::now());
                    uint64_t final_mem = 0;
                    (void)obs_ch->Read(&final_mem, cas_offset, sizeof(final_mem));
                    const uint64_t post_skip_after = ch->GetStats().post_failure_skipped;

                    if (!s.ok()) {
                        trial_err = true;
                        err_kind = "op_error";
                    } else if (old_v != expected) {
                        trial_err = true;
                        if (final_mem != expected && final_mem != expected + 1) {
                            is_uid = 1;
                            err_kind = "stuck_uid_corruption";
                        } else {
                            is_post = 1;
                            err_kind = "post_failure_false_failure";
                        }
                    } else if (final_mem != expected + 1) {
                        trial_err = true;
                        err_kind = "mem_mismatch";
                    } else {
                        if (post_skip_after > post_skip_before) {
                            is_post = 1;
                        } else {
                            is_pre = 1;
                        }
                    }
                    break;
                }
                if (!s.ok() || old_v != expected) {
                    trial_err = true;
                    err_kind = "pre_downgrade_err";
                    break;
                }
                ++expected;
            }

            stop_cut.store(true);
            if (cutter.joinable()) cutter.join();

            if (trial_err) ++err_cnt; else ++ok_cnt;
            pre_cnt += is_pre;
            post_cnt += is_post;
            uid_cnt += is_uid;

            csv << "cas," << mode_name << "," << t << "," << is_pre << "," << is_post << ","
                << is_uid << "," << (trial_err ? 1 : 0) << "," << err_kind << ","
                << std::fixed << std::setprecision(1) << dg_ms << "\n";
            csv.flush();
            std::cout << "[RetransmitEval CAS " << mode_name << " " << t << "/" << trials
                      << "] pre=" << is_pre << " post=" << is_post << " uid=" << is_uid
                      << " err=" << (trial_err ? 1 : 0) << " (" << err_kind << ")" << std::endl;

            (void)restore_and_upgrade();
        }
        std::cout << "[RetransmitEval Summary] workload=cas mode=" << mode_name
                  << " trials=" << trials << " ok=" << ok_cnt << " errors=" << err_cnt
                  << " error_rate=" << std::fixed << std::setprecision(1)
                  << (100.0 * err_cnt / std::max(1, trials)) << "%"
                  << " (pre=" << pre_cnt << " post=" << post_cnt << " uid=" << uid_cnt << ")"
                  << std::endl;
    };

    auto run_write_concurrent_trials = [&](bool blind) {
        const std::string mode_name = blind ? "blind_retransmit" : "raid_selective";
        ch->SetBlindRetransmit(blind);
        int err_cnt = 0, pre_cnt = 0, post_cnt = 0, ok_cnt = 0;

        for (int t = 1; t <= trials; ++t) {
            if (ch->CurrentTransport() != raid::TransportKind::kRdmaRc && !restore_and_upgrade()) {
                std::cerr << "[RetransmitEval] Write trial " << t << " failed to upgrade back to RDMA\n";
                continue;
            }
            constexpr uint64_t kPeerFlag = 1ULL << 63;
            const uint64_t write_offset = 64;  // Separate cache line from CAS.
            uint64_t zero = 0;
            (void)obs_ch->Write(&zero, write_offset, sizeof(zero));
            const uint64_t post_skip_before = ch->GetStats().post_failure_skipped;

            // Peer Client B (over ens1f1 TCP): watches write_offset; the moment Client A's
            // RDMA write v_A lands in server memory, Client B causally supersedes it ONCE
            // with v_B = v_A | kPeerFlag. (It does NOT re-flip the same v_A a second time,
            // so if Client A's blind replay clobbers v_B back to v_A, final_mem stays v_A!)
            std::atomic<bool> stop_peer{false};
            std::atomic<uint64_t> last_peer_committed{0};
            std::thread peer_writer([&]() {
                uint64_t last_handled_va = 0;
                while (!stop_peer.load()) {
                    uint64_t cur = 0;
                    if (obs_ch->Read(&cur, write_offset, sizeof(cur)).ok()) {
                        if (cur != 0 && (cur & kPeerFlag) == 0 && cur != last_handled_va) {
                            uint64_t v_b = cur | kPeerFlag;
                            uint64_t old_cas = 0;
                            if (obs_ch->CompareAndSwap(&old_cas, write_offset, cur, v_b).ok() &&
                                old_cas == cur) {
                                last_handled_va = cur;
                                last_peer_committed.store(v_b);
                            }
                        }
                    }
                }
            });

            std::atomic<bool> stop_cut{false};
            const int cut_delay = delay_ms_dist(rng);
            std::chrono::steady_clock::time_point cut_tp;
            std::thread cutter([&]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(cut_delay));
                if (!stop_cut.load()) {
                    cut_tp = Clock::now();
                    SetLink(if0, false);
                }
            });

            uint64_t seq = static_cast<uint64_t>(t) * 1000000ULL + 1;
            bool trial_err = false;
            std::string err_kind = "none";
            int is_pre = 0, is_post = 0;
            double dg_ms = 0.0;

            while (true) {
                uint64_t v_a = seq;
                raid::Status s = ch->Write(&v_a, write_offset, sizeof(v_a));
                if (ch->CurrentTransport() == raid::TransportKind::kTcp) {
                    dg_ms = ElapsedMs(cut_tp, Clock::now());
                    stop_peer.store(true);
                    if (peer_writer.joinable()) peer_writer.join();

                    uint64_t final_mem = 0;
                    (void)obs_ch->Read(&final_mem, write_offset, sizeof(final_mem));
                    const uint64_t peer_v = last_peer_committed.load();
                    const uint64_t post_skip_after = ch->GetStats().post_failure_skipped;

                    if (!s.ok()) {
                        trial_err = true;
                        err_kind = "op_error";
                    } else if (peer_v == (v_a | kPeerFlag)) {
                        is_post = 1;
                        if (final_mem == v_a) {
                            trial_err = true;
                            err_kind = "stale_write_overwrite";
                        }
                    } else if (post_skip_after > post_skip_before) {
                        is_post = 1;
                    } else {
                        is_pre = 1;
                    }
                    break;
                }
                ++seq;
            }

            stop_cut.store(true);
            stop_peer.store(true);
            if (cutter.joinable()) cutter.join();
            if (peer_writer.joinable()) peer_writer.join();

            if (trial_err) ++err_cnt; else ++ok_cnt;
            pre_cnt += is_pre;
            post_cnt += is_post;

            csv << "write_concurrent," << mode_name << "," << t << "," << is_pre << "," << is_post
                << ",0," << (trial_err ? 1 : 0) << "," << err_kind << ","
                << std::fixed << std::setprecision(1) << dg_ms << "\n";
            csv.flush();
            std::cout << "[RetransmitEval WRITE " << mode_name << " " << t << "/" << trials
                      << "] pre=" << is_pre << " post=" << is_post
                      << " err=" << (trial_err ? 1 : 0) << " (" << err_kind << ")" << std::endl;

            (void)restore_and_upgrade();
        }
        std::cout << "[RetransmitEval Summary] workload=write_concurrent mode=" << mode_name
                  << " trials=" << trials << " ok=" << ok_cnt << " errors=" << err_cnt
                  << " error_rate=" << std::fixed << std::setprecision(1)
                  << (100.0 * err_cnt / std::max(1, trials)) << "%"
                  << " (pre=" << pre_cnt << " post=" << post_cnt << ")" << std::endl;
    };

    const std::string filter = (argc >= 11) ? argv[10] : "all";
    if (filter == "all" || filter == "cas") {
        run_cas_trials(/*blind=*/true);
        run_cas_trials(/*blind=*/false);
    }
    if (filter == "all" || filter == "write") {
        run_write_concurrent_trials(/*blind=*/true);
        run_write_concurrent_trials(/*blind=*/false);
    }

    ch->Close();
    obs_ch->Close();
    csv.close();
    std::cout << "[RetransmitEval] wrote " << out_csv << std::endl;
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: " << argv[0]
                  << " <server|steady|timeline|timeline3|cycles|retransmit_eval> ...\n";
        return 1;
    }
    std::signal(SIGINT, HandleSignal);
    std::signal(SIGTERM, HandleSignal);

    const std::string mode = argv[1];
    if (mode == "server") {
        return RunServer(argc, argv);
    }
    if (mode == "steady") {
        return RunSteady(argc, argv);
    }
    if (mode == "timeline") {
        return RunTimeline(argc, argv);
    }
    if (mode == "timeline3") {
        return RunTimeline3(argc, argv);
    }
    if (mode == "cycles") {
        return RunCycles(argc, argv);
    }
    if (mode == "retransmit_eval") {
        return RunRetransmitEval(argc, argv);
    }
    std::cerr << "Unknown mode: " << mode << "\n";
    return 1;
}
