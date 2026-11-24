#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "raid/raid.h"

using namespace raid;

namespace {

int g_tests_passed = 0;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " (" #cond ")\n";      \
            std::abort();                                                                   \
        }                                                                                   \
    } while (0)

#define RUN_TEST(fn)                                     \
    do {                                                 \
        std::cout << "[RUN ] " << #fn << std::endl;      \
        fn();                                            \
        ++g_tests_passed;                                \
        std::cout << "[PASS] " << #fn << std::endl;      \
    } while (0)

// Deterministic fault-injecting RDMA mock backend that executes directly against a
// shared ServerRegionTable (exactly like a real RDMA NIC accessing responder host memory
// while TcpRmaServer serves the same memory over TCP).
class FaultInjectingRdmaBackend : public TransportBackend {
public:
    enum class FaultMode {
        kHealthy,
        kPreFailureDrop,   // Fail BEFORE executing on responder (lost request).
        kPostFailureDrop,  // Execute on responder (and log!), then drop ACK (lost reply).
        kHighLatency,      // Succeed, but report inflated RTT (simulating PFC storm).
    };

    explicit FaultInjectingRdmaBackend(std::shared_ptr<ServerRegionTable> server_regions)
        : server_regions_(std::move(server_regions)) {}

    TransportKind Kind() const override { return TransportKind::kRdmaRc; }
    bool IsConnected() const override { return connected_.load(); }

    Status Connect() override {
        if (!connect_allowed_.load()) {
            return Status::TransportError("injected RDMA connect failure");
        }
        connected_.store(true);
        return Status::Ok();
    }

    void Disconnect() override { connected_.store(false); }

    Status GetRemoteRegion(uint32_t region_id, RemoteRegion* out) override {
        return region_id == 0 ? server_regions_->GetDefaultRegion(out)
                              : server_regions_->LookupRegion(region_id, out);
    }

    Status Execute(const OpDesc& op,
                   uint64_t channel_id,
                   uint32_t imm_tag,
                   uint64_t* atomic_old_out) override {
        if (!connected_.load()) {
            return Status::NotConnected("mock RDMA disconnected");
        }

        const FaultMode mode = fault_mode_.load();
        if (mode == FaultMode::kPreFailureDrop) {
            return Status::TransportError("injected RDMA pre-failure link drop");
        }

        Status st;
        uint64_t old_val = 0;
        switch (op.op) {
            case OpType::kRead:
                st = server_regions_->Read(op.region_id, op.remote_offset, op.local_buf, op.length);
                break;
            case OpType::kWrite:
                st = server_regions_->Write(op.region_id, op.remote_offset, op.local_buf, op.length,
                                            channel_id, imm_tag);
                break;
            case OpType::kCas:
                st = server_regions_->CompareAndSwap(op.region_id, op.remote_offset,
                                                     op.compare_val, op.swap_or_add, &old_val,
                                                     channel_id, imm_tag);
                break;
            case OpType::kFaa:
                st = server_regions_->FetchAndAdd(op.region_id, op.remote_offset, op.swap_or_add,
                                                  &old_val, channel_id, imm_tag);
                break;
        }
        if (!st.ok()) {
            return st;
        }

        if (mode == FaultMode::kPostFailureDrop) {
            // Responder executed AND logged completion, but the RDMA ACK was lost!
            return Status::Timeout("injected RDMA post-failure ACK timeout");
        }

        if (mode == FaultMode::kHighLatency) {
            std::this_thread::sleep_for(std::chrono::milliseconds(injected_delay_ms_.load()));
        }

        if (op.op == OpType::kCas || op.op == OpType::kFaa) {
            if (atomic_old_out != nullptr) {
                *atomic_old_out = old_val;
            }
            if (op.local_buf != nullptr) {
                std::memcpy(op.local_buf, &old_val, sizeof(uint64_t));
            }
        }
        return Status::Ok();
    }

    Status ReadCompletionLog(uint64_t channel_id,
                             CompletionLogSlot* out_slots,
                             size_t slot_count) override {
        if (!connected_.load()) {
            return Status::NotConnected("mock RDMA disconnected");
        }
        return server_regions_->ReadCompletionLog(channel_id, out_slots, slot_count);
    }

    Status Probe(uint64_t* rtt_us) override {
        if (!connected_.load() || !probe_healthy_.load()) {
            return Status::TransportError("injected RDMA probe failure");
        }
        if (rtt_us != nullptr) {
            *rtt_us = probe_rtt_us_.load();
        }
        return Status::Ok();
    }

    void SetFaultMode(FaultMode m) { fault_mode_.store(m); }
    void SetConnectAllowed(bool v) { connect_allowed_.store(v); }
    void SetProbeHealthy(bool v) { probe_healthy_.store(v); }
    void SetProbeRttUs(uint64_t us) { probe_rtt_us_.store(us); }
    void SetInjectedDelayMs(uint32_t ms) { injected_delay_ms_.store(ms); }

private:
    std::shared_ptr<ServerRegionTable> server_regions_;
    std::atomic<bool> connected_{false};
    std::atomic<bool> connect_allowed_{true};
    std::atomic<bool> probe_healthy_{true};
    std::atomic<uint64_t> probe_rtt_us_{10};
    std::atomic<uint32_t> injected_delay_ms_{25};
    std::atomic<FaultMode> fault_mode_{FaultMode::kHealthy};
};

// ==================== Test 1: PathHealthMonitor State Machine ====================
void TestHealthMonitorStateMachine() {
    auto now = PathHealthMonitor::Clock::now();
    auto clock = [&]() { return now; };

    HealthConfig cfg{};
    cfg.error_threshold = 3;
    cfg.error_window_ms = 1000;
    cfg.initial_cooldown_ms = 1000;
    cfg.max_cooldown_ms = 4000;
    cfg.probe_interval_ms = 300;
    cfg.upgrade_success_threshold = 3;
    cfg.downgrade_rtt_us = 500;

    PathHealthMonitor mon(cfg, clock);
    CHECK(mon.IsHealthy());
    CHECK(mon.State() == PathState::kHealthy);

    // 2 errors within window should NOT trip yet.
    CHECK(!mon.RecordFailure());
    CHECK(!mon.RecordFailure());
    CHECK(mon.IsHealthy());

    // 3rd error trips circuit breaker -> kCooldown (1000 ms).
    CHECK(mon.RecordFailure());
    CHECK(!mon.IsHealthy());
    CHECK(mon.State() == PathState::kCooldown);
    CHECK(mon.CurrentCooldownMs() == 1000);

    // Burst failures while already in Cooldown must NOT escalate cooldown.
    CHECK(!mon.RecordFailure());
    CHECK(!mon.TripImmediately());
    CHECK(mon.CurrentCooldownMs() == 1000);

    // No probe admitted immediately.
    CHECK(mon.TryAdmitProbe() == 0);

    // Advance 300 ms -> exploratory probe admitted; failure during cooldown must NOT escalate.
    now += std::chrono::milliseconds(300);
    uint64_t tok1 = mon.TryAdmitProbe();
    CHECK(tok1 != 0);
    CHECK(mon.TryAdmitProbe() == 0);  // Single probe in flight at a time.
    mon.RecordProbeFailure(tok1);
    CHECK(mon.State() == PathState::kCooldown);
    CHECK(mon.CurrentCooldownMs() == 1000);

    // Advance past cooldown (total 1100 ms) -> Half-Open trial admitted; failure MUST double cooldown!
    now += std::chrono::milliseconds(800);
    uint64_t tok2 = mon.TryAdmitProbe();
    CHECK(tok2 != 0);
    CHECK(mon.State() == PathState::kProbing);
    mon.RecordProbeFailure(tok2);
    CHECK(mon.State() == PathState::kCooldown);
    CHECK(mon.CurrentCooldownMs() == 2000);

    // Hysteresis upgrade: requires 3 consecutive clean probes.
    now += std::chrono::milliseconds(2100);
    uint64_t t1 = mon.TryAdmitProbe();
    CHECK(t1 != 0);
    CHECK(!mon.RecordProbeSuccess(t1, 15));
    CHECK(mon.State() == PathState::kProbing);
    CHECK(mon.ConsecutiveProbeSuccesses() == 1);

    now += std::chrono::milliseconds(300);
    uint64_t t2 = mon.TryAdmitProbe();
    CHECK(t2 != 0);
    CHECK(!mon.RecordProbeSuccess(t2, 15));
    CHECK(mon.ConsecutiveProbeSuccesses() == 2);

    // Flapping check: if 3rd probe reports degraded RTT (> 500 us), must NOT upgrade and must re-arm!
    now += std::chrono::milliseconds(300);
    uint64_t t_bad = mon.TryAdmitProbe();
    CHECK(t_bad != 0);
    CHECK(!mon.RecordProbeSuccess(t_bad, 1200));
    CHECK(mon.State() == PathState::kCooldown);
    CHECK(mon.CurrentCooldownMs() == 4000);  // Capped at max_cooldown_ms.

    // Now pass 3 consecutive healthy probes -> transition back to kHealthy!
    now += std::chrono::milliseconds(4100);
    for (int i = 0; i < 3; ++i) {
        if (i > 0) {
            now += std::chrono::milliseconds(300);
        }
        uint64_t tok = mon.TryAdmitProbe();
        CHECK(tok != 0);
        bool upgraded = mon.RecordProbeSuccess(tok, 12);
        CHECK(upgraded == (i == 2));
    }
    CHECK(mon.IsHealthy());
    CHECK(mon.CurrentCooldownMs() == 0);
}

// ==================== Test 2: Pure TCP Engine + Channel End-to-End ====================
void TestPureTcpEngineEndToEnd() {
    EngineConfig server_cfg{};
    server_cfg.enable_rdma = false;
    server_cfg.enable_tcp = true;
    server_cfg.default_policy = TransportPolicy::kForceTcp;

    std::unique_ptr<Engine> server;
    CHECK(Engine::Create(server_cfg, &server).ok());

    alignas(64) std::vector<uint8_t> server_mem(64 * 1024, 0);
    MemRegion server_mr{};
    CHECK(server->RegisterMemory(server_mem.data(), server_mem.size(), &server_mr).ok());
    CHECK(server_mr.valid());

    EndpointAddr bind_addr{};
    bind_addr.host = "127.0.0.1";
    bind_addr.tcp_port = 0;  // Ephemeral port.
    CHECK(server->Listen(bind_addr).ok());
    const uint16_t tcp_port = server->ListeningTcpPort();
    CHECK(tcp_port != 0);

    EngineConfig client_cfg{};
    client_cfg.enable_rdma = false;
    client_cfg.enable_tcp = true;
    client_cfg.default_policy = TransportPolicy::kAuto;

    std::unique_ptr<Engine> client;
    CHECK(Engine::Create(client_cfg, &client).ok());

    EndpointAddr peer{};
    peer.host = "127.0.0.1";
    peer.tcp_port = tcp_port;

    std::unique_ptr<Channel> ch;
    CHECK(client->Connect(peer, &ch).ok());
    CHECK(ch->CurrentTransport() == TransportKind::kTcp);

    // Query remote region metadata.
    RemoteRegion rreg{};
    CHECK(ch->GetRemoteRegion(0, &rreg).ok());
    CHECK(rreg.size == server_mem.size());
    CHECK(rreg.region_id == server_mr.region_id);

    // Sync Write + Read verification.
    const std::string payload = "Hello R-AID unified RDMA/TCP RMA!";
    CHECK(ch->Write(payload.data(), 128, static_cast<uint32_t>(payload.size())).ok());

    std::vector<char> read_buf(payload.size(), 0);
    CHECK(ch->Read(read_buf.data(), 128, static_cast<uint32_t>(read_buf.size())).ok());
    CHECK(std::memcmp(read_buf.data(), payload.data(), payload.size()) == 0);

    // Sync CAS verification.
    uint64_t initial_val = 42;
    CHECK(ch->Write(&initial_val, 0, sizeof(uint64_t)).ok());

    uint64_t old_val = 0;
    CHECK(ch->CompareAndSwap(&old_val, 0, 42, 100).ok());
    CHECK(old_val == 42);

    // CAS mismatch leaves value untouched and returns current value (100).
    CHECK(ch->CompareAndSwap(&old_val, 0, 42, 999).ok());
    CHECK(old_val == 100);

    // Sync FAA verification.
    CHECK(ch->FetchAndAdd(&old_val, 0, 5).ok());
    CHECK(old_val == 100);
    uint64_t after_faa = 0;
    CHECK(ch->Read(&after_faa, 0, sizeof(uint64_t)).ok());
    CHECK(after_faa == 105);

    // Zero-alloc async SubmitBatch + Poll + Wait.
    uint64_t w1 = 0x1122334455667788ull;
    uint64_t r1 = 0;
    OpDesc ops[2]{};
    ops[0].op = OpType::kWrite;
    ops[0].local_buf = &w1;
    ops[0].remote_offset = 256;
    ops[0].length = sizeof(uint64_t);
    ops[0].user_tag = 101;

    ops[1].op = OpType::kRead;
    ops[1].local_buf = &r1;
    ops[1].remote_offset = 256;
    ops[1].length = sizeof(uint64_t);
    ops[1].user_tag = 102;

    CHECK(ch->SubmitBatch(ops, 2).ok());
    Completion c1{};
    CHECK(ch->Poll(&c1, 1) == 1);
    CHECK(c1.user_tag == 101 && c1.status == StatusCode::kOk &&
          c1.executed_on == TransportKind::kTcp);

    Completion c2{};
    CHECK(ch->Wait(102, &c2, 1000).ok());
    CHECK(c2.user_tag == 102 && r1 == w1);

    // Out-of-bounds protection.
    CHECK(ch->Read(read_buf.data(), server_mem.size() - 4, 16).code() == StatusCode::kOutOfBounds);

    // Concurrent multi-thread FAA stress (4 threads x 100 increments = +400).
    uint64_t zero = 0;
    CHECK(ch->Write(&zero, 512, sizeof(uint64_t)).ok());
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&]() {
            for (int i = 0; i < 100; ++i) {
                uint64_t prev = 0;
                CHECK(ch->FetchAndAdd(&prev, 512, 1).ok());
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    uint64_t final_counter = 0;
    CHECK(ch->Read(&final_counter, 512, sizeof(uint64_t)).ok());
    CHECK(final_counter == 400);

    ch->Close();
    server->Stop();
}

// ==================== Test 3: Auto Downgrade RDMA->TCP (Pre-Failure Replay) ====================
void TestAutoDowngradePreFailure() {
    auto regions = std::make_shared<ServerRegionTable>();
    alignas(64) std::vector<uint8_t> server_mem(4096, 0);
    uint32_t region_id = 0;
    CHECK(regions->RegisterRegion(server_mem.data(), server_mem.size(), &region_id).ok());

    TcpRmaServer tcp_server(regions);
    CHECK(tcp_server.Start("127.0.0.1", 0).ok());

    auto rdma = std::make_unique<FaultInjectingRdmaBackend>(regions);
    FaultInjectingRdmaBackend* rdma_raw = rdma.get();
    auto tcp = std::make_unique<TcpRmaClientBackend>("127.0.0.1", tcp_server.bound_port(), 1000);

    std::vector<TransportSwitchEvent> events;
    std::mutex ev_mu;
    HealthConfig hcfg{};
    hcfg.enable_auto_upgrade = false;

    Channel ch(/*channel_id=*/7, std::move(rdma), std::move(tcp), TransportPolicy::kAuto, hcfg,
               [&](const TransportSwitchEvent& ev) {
                   std::lock_guard<std::mutex> lock(ev_mu);
                   events.push_back(ev);
               });
    CHECK(ch.Connect().ok());
    CHECK(ch.CurrentTransport() == TransportKind::kRdmaRc);

    // Steady-state write over RDMA.
    uint64_t v0 = 10;
    CHECK(ch.Write(&v0, 0, sizeof(uint64_t)).ok());
    CHECK(ch.GetStats().ops_rdma_rc == 1);

    // Inject PRE-FAILURE drop: RDMA fails before touching server memory.
    rdma_raw->SetFaultMode(FaultInjectingRdmaBackend::FaultMode::kPreFailureDrop);

    uint64_t v1 = 777;
    CHECK(ch.Write(&v1, 0, sizeof(uint64_t), OpSemantics::kExactlyOnce).ok());

    // Channel must have transparently downgraded to TCP and replayed the pre-failure write!
    CHECK(ch.CurrentTransport() == TransportKind::kTcp);
    uint64_t observed = 0;
    std::memcpy(&observed, server_mem.data(), sizeof(uint64_t));
    CHECK(observed == 777);

    ChannelStats stats = ch.GetStats();
    CHECK(stats.downgrades == 1);
    CHECK(stats.pre_failure_retransmits == 1);
    CHECK(stats.post_failure_skipped == 0);
    CHECK(events.size() == 1);
    CHECK(events[0].from == TransportKind::kRdmaRc && events[0].to == TransportKind::kTcp);

    ch.Close();
    tcp_server.Stop();
}

// ==================== Test 4: Auto Downgrade RDMA->TCP (Post-Failure Dedup + CAS Recovery) ====================
void TestAutoDowngradePostFailureExactlyOnce() {
    auto regions = std::make_shared<ServerRegionTable>();
    alignas(64) std::vector<uint8_t> server_mem(4096, 0);
    uint32_t region_id = 0;
    CHECK(regions->RegisterRegion(server_mem.data(), server_mem.size(), &region_id).ok());

    TcpRmaServer tcp_server(regions);
    CHECK(tcp_server.Start("127.0.0.1", 0).ok());

    auto rdma = std::make_unique<FaultInjectingRdmaBackend>(regions);
    FaultInjectingRdmaBackend* rdma_raw = rdma.get();
    auto tcp = std::make_unique<TcpRmaClientBackend>("127.0.0.1", tcp_server.bound_port(), 1000);

    HealthConfig hcfg{};
    hcfg.enable_auto_upgrade = false;

    Channel ch(/*channel_id=*/99, std::move(rdma), std::move(tcp), TransportPolicy::kAuto, hcfg);
    CHECK(ch.Connect().ok());

    // Initialize counter at offset 0 to 100 and CAS target at offset 64 to 500.
    uint64_t init_cnt = 100;
    uint64_t init_cas = 500;
    CHECK(ch.Write(&init_cnt, 0, sizeof(uint64_t)).ok());
    CHECK(ch.Write(&init_cas, 64, sizeof(uint64_t)).ok());

    // 4a. Non-idempotent FAA with POST-FAILURE ACK drop:
    // Responder executes +10 (100 -> 110) and writes completion log, then RDMA ACK is lost.
    // A naive retry would double-increment to 120! R-AID MUST read log over TCP, see
    // post-failure, SKIP replay, and recover old_val == 100!
    rdma_raw->SetFaultMode(FaultInjectingRdmaBackend::FaultMode::kPostFailureDrop);
    uint64_t faa_old = 0;
    CHECK(ch.FetchAndAdd(&faa_old, 0, 10).ok());
    CHECK(ch.CurrentTransport() == TransportKind::kTcp);
    CHECK(faa_old == 100);

    uint64_t actual_cnt = 0;
    std::memcpy(&actual_cnt, server_mem.data(), sizeof(uint64_t));
    CHECK(actual_cnt == 110);  // Executed EXACTLY ONCE!
    CHECK(ch.GetStats().post_failure_skipped == 1);
    CHECK(ch.GetStats().pre_failure_retransmits == 0);

    // 4b. Re-enable RDMA via SetPolicy to test CAS post-failure recovery too!
    rdma_raw->SetFaultMode(FaultInjectingRdmaBackend::FaultMode::kHealthy);
    CHECK(ch.SetPolicy(TransportPolicy::kForceRdma).ok());
    CHECK(ch.SetPolicy(TransportPolicy::kAuto).ok());
    CHECK(ch.CurrentTransport() == TransportKind::kRdmaRc);

    rdma_raw->SetFaultMode(FaultInjectingRdmaBackend::FaultMode::kPostFailureDrop);
    uint64_t cas_old = 0;
    CHECK(ch.CompareAndSwap(&cas_old, 64, 500, 999).ok());
    CHECK(ch.CurrentTransport() == TransportKind::kTcp);
    CHECK(cas_old == 500);  // Exact CAS previous value recovered from completion log over TCP!

    uint64_t actual_cas = 0;
    std::memcpy(&actual_cas, server_mem.data() + 64, sizeof(uint64_t));
    CHECK(actual_cas == 999);
    CHECK(ch.GetStats().post_failure_skipped == 2);

    ch.Close();
    tcp_server.Stop();
}

// ==================== Test 5: Auto Downgrade + Auto Upgrade with Quiesce Barrier ====================
void TestAutoUpgradeWithQuiesceBarrier() {
    auto regions = std::make_shared<ServerRegionTable>();
    alignas(64) std::vector<uint8_t> server_mem(8192, 0);
    uint32_t region_id = 0;
    CHECK(regions->RegisterRegion(server_mem.data(), server_mem.size(), &region_id).ok());

    TcpRmaServer tcp_server(regions);
    CHECK(tcp_server.Start("127.0.0.1", 0).ok());

    auto rdma = std::make_unique<FaultInjectingRdmaBackend>(regions);
    FaultInjectingRdmaBackend* rdma_raw = rdma.get();
    auto tcp = std::make_unique<TcpRmaClientBackend>("127.0.0.1", tcp_server.bound_port(), 1000);

    HealthConfig hcfg{};
    hcfg.initial_cooldown_ms = 80;
    hcfg.max_cooldown_ms = 320;
    hcfg.probe_interval_ms = 30;
    hcfg.upgrade_success_threshold = 3;
    hcfg.enable_auto_upgrade = true;

    std::vector<TransportSwitchEvent> events;
    std::mutex ev_mu;

    Channel ch(/*channel_id=*/42, std::move(rdma), std::move(tcp), TransportPolicy::kAuto, hcfg,
               [&](const TransportSwitchEvent& ev) {
                   std::lock_guard<std::mutex> lock(ev_mu);
                   events.push_back(ev);
               });
    CHECK(ch.Connect().ok());
    CHECK(ch.CurrentTransport() == TransportKind::kRdmaRc);

    // Phase 1: Break RDMA completely (data + reconnect + probe).
    rdma_raw->SetFaultMode(FaultInjectingRdmaBackend::FaultMode::kPreFailureDrop);
    rdma_raw->SetConnectAllowed(false);
    rdma_raw->SetProbeHealthy(false);

    // Start continuous background client workload across downgrade -> TCP -> upgrade -> RDMA.
    std::atomic<bool> stop_load{false};
    std::atomic<uint64_t> total_increments{0};
    std::thread load_thread([&]() {
        while (!stop_load.load()) {
            uint64_t old_v = 0;
            CHECK(ch.FetchAndAdd(&old_v, 0, 1).ok());
            total_increments.fetch_add(1);
        }
    });

    // Wait until downgraded to TCP.
    auto wait_start = std::chrono::steady_clock::now();
    while (ch.CurrentTransport() != TransportKind::kTcp) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(std::chrono::steady_clock::now() - wait_start < std::chrono::seconds(3));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(ch.CurrentTransport() == TransportKind::kTcp);  // Still down, must stay on TCP.

    // Phase 2: Restore RDMA link; background monitor should probe 3x and auto-upgrade via Quiesce Barrier!
    rdma_raw->SetFaultMode(FaultInjectingRdmaBackend::FaultMode::kHealthy);
    rdma_raw->SetConnectAllowed(true);
    rdma_raw->SetProbeHealthy(true);

    wait_start = std::chrono::steady_clock::now();
    while (ch.CurrentTransport() != TransportKind::kRdmaRc) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(std::chrono::steady_clock::now() - wait_start < std::chrono::seconds(5));
    }

    // Run a bit longer on upgraded RDMA.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop_load.store(true);
    load_thread.join();

    // Exact consistency check: server counter MUST equal total_increments!
    uint64_t server_counter = 0;
    std::memcpy(&server_counter, server_mem.data(), sizeof(uint64_t));
    CHECK(server_counter == total_increments.load());
    CHECK(server_counter > 0);

    ChannelStats stats = ch.GetStats();
    CHECK(stats.downgrades >= 1);
    CHECK(stats.upgrades >= 1);
    CHECK(stats.ops_tcp > 0);
    CHECK(stats.ops_rdma_rc > 0);
    CHECK(stats.epoch >= 3);  // 1 (init) -> 2 (downgrade) -> 3 (upgrade)

    {
        std::lock_guard<std::mutex> lock(ev_mu);
        CHECK(events.size() >= 2);
        CHECK(events[0].from == TransportKind::kRdmaRc && events[0].to == TransportKind::kTcp);
        CHECK(events[1].from == TransportKind::kTcp && events[1].to == TransportKind::kRdmaRc);
    }

    ch.Close();
    tcp_server.Stop();
}

// ==================== Test 6: Soft-Fault RTT Degradation Downgrade ====================
void TestSoftFaultRttDowngrade() {
    auto regions = std::make_shared<ServerRegionTable>();
    alignas(64) std::vector<uint8_t> server_mem(4096, 0);
    uint32_t region_id = 0;
    CHECK(regions->RegisterRegion(server_mem.data(), server_mem.size(), &region_id).ok());

    TcpRmaServer tcp_server(regions);
    CHECK(tcp_server.Start("127.0.0.1", 0).ok());

    auto rdma = std::make_unique<FaultInjectingRdmaBackend>(regions);
    FaultInjectingRdmaBackend* rdma_raw = rdma.get();
    auto tcp = std::make_unique<TcpRmaClientBackend>("127.0.0.1", tcp_server.bound_port(), 1000);

    HealthConfig hcfg{};
    hcfg.error_threshold = 2;
    hcfg.downgrade_rtt_us = 5000;  // 5 ms soft-fault threshold.
    hcfg.enable_auto_upgrade = false;

    Channel ch(/*channel_id=*/55, std::move(rdma), std::move(tcp), TransportPolicy::kAuto, hcfg);
    CHECK(ch.Connect().ok());
    CHECK(ch.CurrentTransport() == TransportKind::kRdmaRc);

    // Inject 15 ms latency (simulating PFC storm) -> 2 slow ops trigger automatic downgrade to TCP.
    rdma_raw->SetFaultMode(FaultInjectingRdmaBackend::FaultMode::kHighLatency);
    rdma_raw->SetInjectedDelayMs(15);

    uint64_t val = 1;
    CHECK(ch.Write(&val, 0, sizeof(uint64_t)).ok());
    CHECK(ch.CurrentTransport() == TransportKind::kRdmaRc);  // 1st slow op, not tripped yet.

    CHECK(ch.Write(&val, 0, sizeof(uint64_t)).ok());
    CHECK(ch.CurrentTransport() == TransportKind::kTcp);  // 2nd slow op -> downgraded to TCP!
    CHECK(ch.GetStats().downgrades == 1);

    ch.Close();
    tcp_server.Stop();
}

// ==================== Test 7: TransportPolicy Enforcement ====================
void TestTransportPolicyEnforcement() {
    auto regions = std::make_shared<ServerRegionTable>();
    alignas(64) std::vector<uint8_t> server_mem(4096, 0);
    uint32_t region_id = 0;
    CHECK(regions->RegisterRegion(server_mem.data(), server_mem.size(), &region_id).ok());

    TcpRmaServer tcp_server(regions);
    CHECK(tcp_server.Start("127.0.0.1", 0).ok());

    auto rdma = std::make_unique<FaultInjectingRdmaBackend>(regions);
    FaultInjectingRdmaBackend* rdma_raw = rdma.get();
    auto tcp = std::make_unique<TcpRmaClientBackend>("127.0.0.1", tcp_server.bound_port(), 1000);

    HealthConfig hcfg{};
    hcfg.enable_auto_upgrade = false;

    Channel ch(/*channel_id=*/88, std::move(rdma), std::move(tcp), TransportPolicy::kForceRdma,
               hcfg);
    CHECK(ch.Connect().ok());
    CHECK(ch.CurrentTransport() == TransportKind::kRdmaRc);

    // Under kForceRdma, RDMA failure must NOT downgrade to TCP.
    rdma_raw->SetFaultMode(FaultInjectingRdmaBackend::FaultMode::kPreFailureDrop);
    uint64_t val = 9;
    Status st = ch.Write(&val, 0, sizeof(uint64_t));
    CHECK(!st.ok());
    CHECK(st.code() == StatusCode::kAllPathsFailed);
    CHECK(ch.CurrentTransport() == TransportKind::kRdmaRc);

    // Switching policy to kForceTcp allows immediate execution over TCP.
    CHECK(ch.SetPolicy(TransportPolicy::kForceTcp).ok());
    CHECK(ch.CurrentTransport() == TransportKind::kTcp);
    CHECK(ch.Write(&val, 0, sizeof(uint64_t)).ok());

    ch.Close();
    tcp_server.Stop();
}

}  // namespace

int main() {
    RUN_TEST(TestHealthMonitorStateMachine);
    RUN_TEST(TestPureTcpEngineEndToEnd);
    RUN_TEST(TestAutoDowngradePreFailure);
    RUN_TEST(TestAutoDowngradePostFailureExactlyOnce);
    RUN_TEST(TestAutoUpgradeWithQuiesceBarrier);
    RUN_TEST(TestSoftFaultRttDowngrade);
    RUN_TEST(TestTransportPolicyEnforcement);

    std::cout << "\nAll " << g_tests_passed << " R-AID RDMA/TCP transport tests passed!\n";
    return 0;
}
