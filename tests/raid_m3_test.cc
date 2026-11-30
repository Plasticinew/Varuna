#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

#include "raid/core/dc_bridge.h"
#include "raid/core/node.h"
#include "raid/raid.h"

using namespace raid;

namespace {

using Clock = std::chrono::steady_clock;

uint64_t SteadyUs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            Clock::now().time_since_epoch())
            .count());
}

double Percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t idx = static_cast<size_t>(p * static_cast<double>(v.size() - 1));
    return v[idx];
}

#define CHECK_TRUE(cond, msg)                                                      \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " " << (msg)  \
                      << std::endl;                                                \
            std::exit(1);                                                          \
        }                                                                          \
    } while (0)

#define CHECK_OK(st, msg)                                                          \
    do {                                                                           \
        Status _s = (st);                                                          \
        if (!_s.ok()) {                                                            \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " " << (msg)  \
                      << " -> " << _s.ToString() << std::endl;                     \
            std::exit(1);                                                          \
        }                                                                          \
    } while (0)

RoutingStrategy ParseRoutingStrategy(const std::string& s) {
    if (s == "strict") return RoutingStrategy::kStrictRail;
    if (s == "spread") return RoutingStrategy::kHashSpread;
    return RoutingStrategy::kPreferSameRail;
}

DcBridgePolicy ParseDcPolicy(const std::string& s) {
    if (s == "disabled" || s == "off") return DcBridgePolicy::kDisabled;
    if (s == "always" || s == "on") return DcBridgePolicy::kAlways;
    return DcBridgePolicy::kAutoByThreshold;
}

int SafeSetLink(const std::string& ifname, bool up) {
    if (ifname.empty() || ifname == "-") return 0;
    if (ifname == "enp1s0f0") {
        std::cerr << "[FATAL] Refusing to touch management interface enp1s0f0\n";
        std::exit(1);
    }
    const std::string cmd = "sudo -n ip link set " + ifname + (up ? " up" : " down");
    return std::system(cmd.c_str());
}

// ==================== M3 Local Unit Tests (127.0.0.1) ====================

void TestUnifiedBilateralEngineP2P() {
    EngineConfig c1{}, c2{};
    c1.node_id = 101;
    c1.enable_rdma = false;
    c1.enable_tcp = true;
    c1.tcp_binds.push_back({-1, "", "127.0.0.1", 0});

    c2.node_id = 202;
    c2.enable_rdma = false;
    c2.enable_tcp = true;
    c2.tcp_binds.push_back({-1, "", "127.0.0.1", 0});

    std::unique_ptr<Engine> e1, e2;
    CHECK_OK(Engine::Create(c1, &e1), "Engine::Create(e1)");
    CHECK_OK(Engine::Create(c2, &e2), "Engine::Create(e2)");

    alignas(64) uint64_t mem1[256]{};
    alignas(64) uint64_t mem2[256]{};
    MemRegion mr1{}, mr2{};
    CHECK_OK(e1->RegisterMemory(mem1, sizeof(mem1), &mr1), "RegisterMemory(e1)");
    CHECK_OK(e2->RegisterMemory(mem2, sizeof(mem2), &mr2), "RegisterMemory(e2)");

    std::mutex inc_mu;
    std::condition_variable inc_cv;
    std::vector<std::shared_ptr<Channel>> responder_channels;
    e2->SetIncomingChannelCallback([&](std::shared_ptr<Channel> ch) {
        std::lock_guard<std::mutex> lk(inc_mu);
        responder_channels.push_back(std::move(ch));
        inc_cv.notify_all();
    });

    CHECK_OK(e2->Start(), "e2->Start()");
    CHECK_OK(e1->Start(), "e1->Start()");
    const auto ports2 = e2->ControlPorts();
    CHECK_TRUE(!ports2.empty() && ports2[0] != 0, "e2 bound ephemeral TcpBond port");

    uint32_t peer_id = 0;
    CHECK_OK(e1->ConnectPeer("127.0.0.1", ports2[0], &peer_id), "e1->ConnectPeer");
    CHECK_TRUE(peer_id == 202, "Connected to node 202");

    std::unique_ptr<Channel> ch1;
    CHECK_OK(e1->OpenChannel(peer_id, &ch1), "e1->OpenChannel");
    CHECK_TRUE(ch1->CurrentTransport() == TransportKind::kTcp, "Active transport is TCP");

    RemoteRegion rreg{};
    CHECK_OK(ch1->GetRemoteRegion(0, &rreg), "GetRemoteRegion(0)");
    CHECK_TRUE(rreg.size == sizeof(mem2), "Remote region size matches");

    // Initiator -> Responder RMA (Write, Read, CAS, FAA, SubmitBatch).
    const uint64_t v0 = 0xCAFEBABE12345678ULL;
    CHECK_OK(ch1->Write(&v0, 0, sizeof(v0)), "ch1->Write");
    uint64_t rb = 0;
    CHECK_OK(ch1->Read(&rb, 0, sizeof(rb)), "ch1->Read");
    CHECK_TRUE(rb == v0 && mem2[0] == v0, "Write/Read verified");

    uint64_t old_v = 0;
    CHECK_OK(ch1->CompareAndSwap(&old_v, 0, v0, 500), "ch1->CAS");
    CHECK_TRUE(old_v == v0 && mem2[0] == 500, "CAS verified");

    CHECK_OK(ch1->FetchAndAdd(&old_v, 0, 25), "ch1->FAA");
    CHECK_TRUE(old_v == 500 && mem2[0] == 525, "FAA verified");

    // Trigger incoming queue creation on Responder by opening a batch of channels too.
    std::vector<std::unique_ptr<Channel>> batch_chs;
    CHECK_OK(e1->OpenChannelBatch(peer_id, 8, &batch_chs), "OpenChannelBatch(8)");
    CHECK_TRUE(batch_chs.size() == 8, "8 channels opened in batch");
    for (size_t i = 0; i < batch_chs.size(); ++i) {
        uint64_t tag_val = 1000 + i;
        CHECK_OK(batch_chs[i]->Write(&tag_val, (i + 2) * 8, sizeof(tag_val)),
                 "batch channel write");
        CHECK_TRUE(mem2[i + 2] == tag_val, "batch channel target verified");
    }

    // Async SubmitBatch + Poll + Wait on unified Channel.
    uint64_t aw = 0x778899AABBCCDDEEULL;
    uint64_t ar = 0;
    OpDesc ops[2]{};
    ops[0].op = OpType::kWrite;
    ops[0].local_buf = &aw;
    ops[0].remote_offset = 128;
    ops[0].length = sizeof(aw);
    ops[0].user_tag = 901;

    ops[1].op = OpType::kRead;
    ops[1].local_buf = &ar;
    ops[1].remote_offset = 128;
    ops[1].length = sizeof(ar);
    ops[1].user_tag = 902;

    CHECK_OK(ch1->SubmitBatch(ops, 2), "SubmitBatch");
    Completion c1_comp{};
    CHECK_TRUE(ch1->Poll(&c1_comp, 1) == 1 && c1_comp.user_tag == 901, "Poll completion 901");
    Completion c2_comp{};
    CHECK_OK(ch1->Wait(902, &c2_comp, 1000), "Wait completion 902");
    CHECK_TRUE(ar == aw, "Async read matched async write");

    for (auto& bc : batch_chs) bc->Close();
    ch1->Close();
    e1->Stop();
    e2->Stop();
    std::cout << "[PASS] TestUnifiedBilateralEngineP2P" << std::endl;
}

void TestDcBridgeConfigAndGracefulFallback() {
    // Even with DcBridgePolicy::kAlways, a TCP-only node without RDMA NICs must cleanly
    // initialize with DcBridgeAvailable() == false and operate without error.
    EngineConfig cfg{};
    cfg.node_id = 7;
    cfg.enable_rdma = false;
    cfg.enable_tcp = true;
    cfg.dc_policy = DcBridgePolicy::kAlways;
    cfg.dc_qp_threshold = 16;
    cfg.tcp_binds.push_back({-1, "", "127.0.0.1", 0});

    std::unique_ptr<Engine> eng;
    CHECK_OK(Engine::Create(cfg, &eng), "Engine::Create with kAlways on TCP-only");
    CHECK_TRUE(!eng->RdmaAvailable(), "RdmaAvailable() false when enable_rdma=false");
    CHECK_TRUE(!eng->DcBridgeAvailable(), "DcBridgeAvailable() false without RDMA NICs");
    CHECK_OK(eng->Start(), "Start()");
    eng->Stop();
    std::cout << "[PASS] TestDcBridgeConfigAndGracefulFallback" << std::endl;
}

void TestShardedImmCqMultiQueueAndFailover() {
    // Verify K=4 sharded inbound `imm_cq` pool + single-threaded `ibv_cq_ex` + per-shard
    // Fence-and-Drain-Before-Replay across 8 concurrent queues on local RDMA loopback (if present).
    std::ifstream dev_check("/sys/class/infiniband/mlx5_2/ports/1/state");
    std::string state_line;
    if (!dev_check.is_open() || !std::getline(dev_check, state_line) ||
        state_line.find("ACTIVE") == std::string::npos) {
        std::cout << "[PASS] TestShardedImmCqMultiQueueAndFailover (skipped: mlx5_2 not ACTIVE)"
                  << std::endl;
        return;
    }

    auto make_nic = [](core::NicId id, const char* mlx, const char* eth, const char* ip) {
        core::LocalNicConfig nic{};
        nic.nic_id = id;
        nic.rail_id = id;
        nic.mlx_name = mlx;
        nic.eth_name = eth;
        nic.ip = ip;
        nic.ctrl_port = 0;
        nic.port_num = 1;
        nic.require_ipv4_gid = true;
        return nic;
    };
    core::TcpBindSpec loopback_bind{};
    loopback_bind.nic_id = 0xFFFFu;
    loopback_bind.ip = "127.0.0.1";
    loopback_bind.port = 0;

    core::NodeConfig c1{}, c2{};
    c1.node_id = 301;
    c1.imm_cq_shards_per_nic = 4;
    c1.dc_bridge.mode = core::DcBridgeMode::kDisabled;
    c1.nics.push_back(make_nic(0, "mlx5_2", "ens1f0", "10.10.1.1"));
    c1.nics.push_back(make_nic(1, "mlx5_3", "ens1f1", "10.10.1.2"));
    c1.tcp_binds.push_back(loopback_bind);

    c2.node_id = 302;
    c2.imm_cq_shards_per_nic = 4;
    c2.dc_bridge.mode = core::DcBridgeMode::kDisabled;
    c2.nics.push_back(make_nic(0, "mlx5_2", "ens1f0", "10.10.1.1"));
    c2.nics.push_back(make_nic(1, "mlx5_3", "ens1f1", "10.10.1.2"));
    c2.tcp_binds.push_back(loopback_bind);

    std::unique_ptr<core::Node> n1, n2;
    CHECK_OK(core::Node::Create(c1, &n1), "Node::Create(n1 sharded)");
    CHECK_OK(core::Node::Create(c2, &n2), "Node::Create(n2 sharded)");
    CHECK_TRUE(n1->ImmCqShardsPerNic() == 4 && n2->ImmCqShardsPerNic() == 4,
               "ImmCqShardsPerNic == 4");

    constexpr size_t kNumQueues = 8;
    constexpr size_t kSlotsPerQueue = 16;
    alignas(4096) uint64_t src_buf[kNumQueues * kSlotsPerQueue]{};
    alignas(4096) uint64_t dst_buf[kNumQueues * kSlotsPerQueue]{};
    MemRegion mr1{}, mr2{};
    CHECK_OK(n1->RegisterMemory(src_buf, sizeof(src_buf), &mr1), "RegisterMemory(n1)");
    CHECK_OK(n2->RegisterMemory(dst_buf, sizeof(dst_buf), &mr2), "RegisterMemory(n2)");
    CHECK_OK(n2->Start(), "n2->Start()");
    CHECK_OK(n1->Start(), "n1->Start()");

    const auto ports2 = n2->ControlBoundPorts();
    CHECK_TRUE(!ports2.empty() && ports2[0] != 0, "n2 ephemeral port");
    core::NodeId peer_id = 0;
    CHECK_OK(n1->ConnectPeer("127.0.0.1", ports2[0], &peer_id), "n1->ConnectPeer");

    uint64_t remote_base = 0;
    uint32_t remote_rkey0 = 0;
    CHECK_TRUE(n1->GetPeerDefaultRegion(peer_id, &remote_base, &remote_rkey0),
               "GetPeerDefaultRegion");

    std::vector<std::shared_ptr<core::LogicalQueue>> qs;
    CHECK_OK(n1->OpenQueueBatch(peer_id, kNumQueues, &qs), "OpenQueueBatch(8)");
    CHECK_TRUE(qs.size() == kNumQueues, "Opened 8 queues across 4 IMM CQ shards");

    // Blast concurrent depth=16 WRITE_WITH_IMM chains across all 8 queues + inject mid-flight fault!
    std::vector<std::thread> workers;
    for (size_t qi = 0; qi < kNumQueues; ++qi) {
        workers.emplace_back([&, qi]() {
            auto& q = qs[qi];
            for (int round = 0; round < 24; ++round) {
                for (size_t s = 0; s < kSlotsPerQueue; ++s) {
                    const size_t idx = qi * kSlotsPerQueue + s;
                    src_buf[idx] = 0xA5000000ULL + (qi << 16) + (round << 8) + s;
                    ibv_sge sge{reinterpret_cast<uintptr_t>(&src_buf[idx]), sizeof(uint64_t), 0};
                    ibv_send_wr wr{};
                    wr.wr_id = s + 1;
                    wr.sg_list = &sge;
                    wr.num_sge = 1;
                    wr.opcode = IBV_WR_RDMA_WRITE;
                    wr.send_flags = IBV_SEND_SIGNALED;
                    wr.wr.rdma.remote_addr = remote_base + idx * sizeof(uint64_t);
                    ibv_send_wr* bad = nullptr;
                    CHECK_OK(q->PostSendChain(&wr, &bad, static_cast<int64_t>(s + 1)),
                             "Sharded PostSendChain");
                    if (round == 12 && s == 7) {
                        q->InjectRcErrorForTest();
                    }
                }
                size_t done = 0;
                ibv_wc wcs[kSlotsPerQueue]{};
                const uint64_t deadline = SteadyUs() + 4000000ull;
                while (done < kSlotsPerQueue && SteadyUs() < deadline) {
                    int n = q->PollSendCompletions(static_cast<int>(kSlotsPerQueue - done), wcs);
                    CHECK_TRUE(n >= 0, "PollSendCompletions >= 0");
                    done += static_cast<size_t>(n);
                }
                CHECK_TRUE(done == kSlotsPerQueue, "All 16 in-flight ops completed across fault");
            }
        });
    }
    for (auto& th : workers) th.join();

    for (size_t qi = 0; qi < kNumQueues; ++qi) {
        for (size_t s = 0; s < kSlotsPerQueue; ++s) {
            const size_t idx = qi * kSlotsPerQueue + s;
            const uint64_t expected = 0xA5000000ULL + (qi << 16) + (23ULL << 8) + s;
            CHECK_TRUE(dst_buf[idx] == expected, "Target slot verified after sharded failover");
        }
    }

    qs.clear();
    n1->Stop();
    n2->Stop();
    std::cout << "[PASS] TestShardedImmCqMultiQueueAndFailover" << std::endl;
}

bool HasActiveMlx5Roce() {
    std::ifstream dev_check("/sys/class/infiniband/mlx5_2/ports/1/state");
    std::string state_line;
    return dev_check.is_open() && std::getline(dev_check, state_line) &&
           state_line.find("ACTIVE") != std::string::npos;
}

EngineConfig MakeLoopbackDualRoceEngineConfig(uint32_t node_id, DcBridgePolicy dc_policy) {
    EngineConfig cfg{};
    cfg.node_id = node_id;
    cfg.enable_rdma = true;
    cfg.enable_tcp = true;
    cfg.dc_policy = dc_policy;
    cfg.dc_qp_threshold = 4;
    cfg.dc_enable_bg_rc_rebuild = (dc_policy != DcBridgePolicy::kAlways);
    cfg.rc_ack_timeout = 12;
    cfg.health.initial_cooldown_ms = 200;
    cfg.health.probe_interval_ms = 80;
    cfg.health.upgrade_success_threshold = 2;
    cfg.health.op_timeout_ms = 2000;
    cfg.rdma_devices.push_back({"ens1f0", "mlx5_2", "10.10.1.1", 0, 0, 1});
    cfg.rdma_devices.push_back({"ens1f1", "mlx5_3", "10.10.1.2", 0, 1, 1});
    cfg.tcp_binds.push_back({-1, "", "127.0.0.1", 0});
    return cfg;
}

void TestOneSidedFaaBothModesRcAndDc() {
    if (!HasActiveMlx5Roce()) {
        std::cout << "[PASS] TestOneSidedFaaBothModesRcAndDc (skipped: mlx5_2 not ACTIVE)"
                  << std::endl;
        return;
    }

    // 1. Test both FaaMode::kBlindRetransmit and FaaMode::kCasExactlyOnce on RDMA_RC
    //    under TransportPolicy::kForceRdma (guaranteeing 100% one-sided RDMA execution, ops_tcp == 0).
    {
        EngineConfig c1 = MakeLoopbackDualRoceEngineConfig(401, DcBridgePolicy::kDisabled);
        EngineConfig c2 = MakeLoopbackDualRoceEngineConfig(402, DcBridgePolicy::kDisabled);
        std::unique_ptr<Engine> e1, e2;
        CHECK_OK(Engine::Create(c1, &e1), "Create e1 RC FAA");
        CHECK_OK(Engine::Create(c2, &e2), "Create e2 RC FAA");

        alignas(64) uint64_t mem1[64]{};
        alignas(64) uint64_t mem2[64]{};
        MemRegion mr1{}, mr2{};
        CHECK_OK(e1->RegisterMemory(mem1, sizeof(mem1), &mr1), "Reg e1 RC FAA");
        CHECK_OK(e2->RegisterMemory(mem2, sizeof(mem2), &mr2), "Reg e2 RC FAA");
        CHECK_OK(e2->Start(), "Start e2 RC FAA");
        CHECK_OK(e1->Start(), "Start e1 RC FAA");

        uint32_t peer_id = 0;
        CHECK_OK(e1->ConnectPeer("127.0.0.1", e2->ControlPorts().back(), &peer_id),
                 "ConnectPeer RC FAA");
        std::unique_ptr<Channel> ch;
        CHECK_OK(e1->OpenChannel(peer_id, &ch), "OpenChannel RC FAA");
        CHECK_TRUE(ch->CurrentTransport() == TransportKind::kRdmaRc, "Channel active on RDMA_RC");
        CHECK_OK(ch->SetPolicy(TransportPolicy::kForceRdma), "SetPolicy(kForceRdma) RC FAA");

        // Mode 1: Blind one-sided hardware FAA
        uint64_t old_v = 0;
        for (uint64_t i = 0; i < 32; ++i) {
            CHECK_OK(ch->FetchAndAddBlind(&old_v, 0, 3, mr2.region_id), "RC FetchAndAddBlind");
            CHECK_TRUE(old_v == i * 3, "RC FetchAndAddBlind old_v");
        }
        CHECK_TRUE(mem2[0] == 96, "RC FetchAndAddBlind remote value == 96");

        // Mode 2: CAS-based one-sided Exactly-Once FAA (including negative wraparound delta!)
        for (uint64_t i = 0; i < 32; ++i) {
            CHECK_OK(ch->FetchAndAddCas(&old_v, 8, 5, mr2.region_id), "RC FetchAndAddCas");
            CHECK_TRUE(old_v == i * 5, "RC FetchAndAddCas old_v");
        }
        CHECK_TRUE(mem2[1] == 160, "RC FetchAndAddCas remote value == 160");

        const uint64_t neg_delta = static_cast<uint64_t>(-10);
        CHECK_OK(ch->FetchAndAdd(&old_v, 8, neg_delta, FaaMode::kCasExactlyOnce, mr2.region_id),
                 "RC FetchAndAdd(kCasExactlyOnce, -10)");
        CHECK_TRUE(old_v == 160 && mem2[1] == 150, "RC CAS-FAA negative delta verified");

        ch->SetFaaMode(FaaMode::kBlindRetransmit);
        CHECK_TRUE(ch->GetFaaMode() == FaaMode::kBlindRetransmit, "Channel GetFaaMode blind");
        CHECK_OK(ch->FetchAndAdd(&old_v, 8, 7, mr2.region_id), "RC default blind FetchAndAdd");
        CHECK_TRUE(old_v == 150 && mem2[1] == 157, "RC default blind FetchAndAdd verified");

        ch->SetFaaMode(FaaMode::kCasExactlyOnce);
        CHECK_OK(ch->FetchAndAdd(&old_v, 8, 13, mr2.region_id), "RC default CAS FetchAndAdd");
        CHECK_TRUE(old_v == 157 && mem2[1] == 170, "RC default CAS FetchAndAdd verified");

        const auto st = ch->GetStats();
        CHECK_TRUE(st.ops_tcp == 0 && st.ops_rdma_rc == 67,
                   "All 67 FAA ops executed strictly one-sided on RDMA_RC (ops_tcp == 0)");

        ch->Close();
        e1->Stop();
        e2->Stop();
    }

    // 2. Test both FaaMode::kBlindRetransmit and FaaMode::kCasExactlyOnce on RDMA_DC (DCQP)
    //    under DcBridgePolicy::kAlways + TransportPolicy::kForceRdma.
    {
        EngineConfig c1 = MakeLoopbackDualRoceEngineConfig(411, DcBridgePolicy::kAlways);
        EngineConfig c2 = MakeLoopbackDualRoceEngineConfig(412, DcBridgePolicy::kAlways);
        std::unique_ptr<Engine> e1, e2;
        CHECK_OK(Engine::Create(c1, &e1), "Create e1 DC FAA");
        CHECK_OK(Engine::Create(c2, &e2), "Create e2 DC FAA");
        if (!e1->DcBridgeAvailable() || !e2->DcBridgeAvailable()) {
            e1->Stop();
            e2->Stop();
            std::cout << "[PASS] TestOneSidedFaaBothModesRcAndDc (RC passed; DC not supported on HCA)"
                      << std::endl;
            return;
        }

        alignas(64) uint64_t mem1[64]{};
        alignas(64) uint64_t mem2[64]{};
        MemRegion mr1{}, mr2{};
        CHECK_OK(e1->RegisterMemory(mem1, sizeof(mem1), &mr1), "Reg e1 DC FAA");
        CHECK_OK(e2->RegisterMemory(mem2, sizeof(mem2), &mr2), "Reg e2 DC FAA");
        CHECK_OK(e2->Start(), "Start e2 DC FAA");
        CHECK_OK(e1->Start(), "Start e1 DC FAA");

        uint32_t peer_id = 0;
        CHECK_OK(e1->ConnectPeer("127.0.0.1", e2->ControlPorts().back(), &peer_id),
                 "ConnectPeer DC FAA");
        std::unique_ptr<Channel> ch;
        CHECK_OK(e1->OpenChannel(peer_id, &ch), "OpenChannel DC FAA");
        CHECK_OK(ch->SetPolicy(TransportPolicy::kForceRdma), "SetPolicy(kForceRdma) DC FAA");

        // Trigger RC -> DCQP bridge transition and stay on RDMA_DC (`dc_enable_bg_rc_rebuild=false`)!
        ch->CoreQueue()->InjectRcErrorForTest();
        uint64_t dummy_rd = 0;
        CHECK_OK(ch->Read(&dummy_rd, 0, sizeof(dummy_rd), mr2.region_id),
                 "Trigger RC->DC bridge transition");
        CHECK_TRUE(ch->CurrentTransport() == TransportKind::kRdmaDc, "Channel active on RDMA_DC");

        const uint64_t dc_before = ch->GetStats().ops_rdma_dc;
        uint64_t old_v = 0;
        for (uint64_t i = 0; i < 20; ++i) {
            CHECK_OK(ch->FetchAndAddBlind(&old_v, 16, 4, mr2.region_id), "DC FetchAndAddBlind");
            CHECK_TRUE(old_v == i * 4, "DC FetchAndAddBlind old_v");
        }
        CHECK_TRUE(mem2[2] == 80, "DC FetchAndAddBlind remote value == 80");

        for (uint64_t i = 0; i < 20; ++i) {
            CHECK_OK(ch->FetchAndAddCas(&old_v, 24, 9, mr2.region_id), "DC FetchAndAddCas");
            CHECK_TRUE(old_v == i * 9, "DC FetchAndAddCas old_v");
        }
        CHECK_TRUE(mem2[3] == 180, "DC FetchAndAddCas remote value == 180");

        const auto st = ch->GetStats();
        CHECK_TRUE(st.ops_tcp == 0 && (st.ops_rdma_dc - dc_before) == 40,
                   "All 40 FAA ops executed strictly one-sided on RDMA_DC (ops_tcp == 0)");

        ch->Close();
        e1->Stop();
        e2->Stop();
    }

    std::cout << "[PASS] TestOneSidedFaaBothModesRcAndDc" << std::endl;
}

void TestOneSidedFaaAllFaultWindowsRcDcAndTcp() {
    if (!HasActiveMlx5Roce()) {
        std::cout << "[PASS] TestOneSidedFaaAllFaultWindowsRcDcAndTcp (skipped: mlx5_2 not ACTIVE)"
                  << std::endl;
        return;
    }

    auto make_nic = [](core::NicId id, const char* mlx, const char* eth, const char* ip) {
        core::LocalNicConfig nic{};
        nic.nic_id = id;
        nic.rail_id = id;
        nic.mlx_name = mlx;
        nic.eth_name = eth;
        nic.ip = ip;
        nic.ctrl_port = 0;
        nic.port_num = 1;
        nic.require_ipv4_gid = true;
        return nic;
    };
    core::TcpBindSpec loopback_bind{};
    loopback_bind.nic_id = 0xFFFFu;
    loopback_bind.ip = "127.0.0.1";
    loopback_bind.port = 0;

    // 1. Dual-NIC RDMA_RC Fault Window Matrix under kForceRdma:
    //    Verify all 4 CAS-FAA fault windows preserve STRICT Exactly-Once (never double-incremented),
    //    while `FaaMode::kBlindRetransmit` with `kBlindAfterExecLostAck` double-increments as expected!
    {
        core::NodeConfig c1{}, c2{};
        c1.node_id = 421;
        c1.dc_bridge.mode = core::DcBridgeMode::kDisabled;
        c1.health.initial_cooldown_ms = 20;
        c1.health.probe_interval_ms = 15;
        c1.health.upgrade_success_threshold = 1;
        c1.nics.push_back(make_nic(0, "mlx5_2", "ens1f0", "10.10.1.1"));
        c1.nics.push_back(make_nic(1, "mlx5_3", "ens1f1", "10.10.1.2"));
        c1.tcp_binds.push_back(loopback_bind);

        c2.node_id = 422;
        c2.dc_bridge.mode = core::DcBridgeMode::kDisabled;
        c2.health.initial_cooldown_ms = 20;
        c2.health.probe_interval_ms = 15;
        c2.health.upgrade_success_threshold = 1;
        c2.nics.push_back(make_nic(0, "mlx5_2", "ens1f0", "10.10.1.1"));
        c2.nics.push_back(make_nic(1, "mlx5_3", "ens1f1", "10.10.1.2"));
        c2.tcp_binds.push_back(loopback_bind);

        std::unique_ptr<core::Node> n1, n2;
        CHECK_OK(core::Node::Create(c1, &n1), "Create n1 fault-matrix");
        CHECK_OK(core::Node::Create(c2, &n2), "Create n2 fault-matrix");

        alignas(64) uint64_t mem1[32]{};
        alignas(64) uint64_t mem2[32]{};
        MemRegion mr1{}, mr2{};
        CHECK_OK(n1->RegisterMemory(mem1, sizeof(mem1), &mr1, 1), "Reg mem1 fault-matrix");
        CHECK_OK(n2->RegisterMemory(mem2, sizeof(mem2), &mr2, 1), "Reg mem2 fault-matrix");
        CHECK_OK(n2->Start(), "Start n2 fault-matrix");
        CHECK_OK(n1->Start(), "Start n1 fault-matrix");

        core::NodeId pid = 0;
        CHECK_OK(n1->ConnectPeer("127.0.0.1", n2->ControlBoundPorts().back(), &pid),
                 "ConnectPeer fault-matrix");

        const core::LogicalQueue::FaaFaultPointForTest cas_faults[4] = {
            core::LogicalQueue::FaaFaultPointForTest::kBeforePhase1,
            core::LogicalQueue::FaaFaultPointForTest::kAfterPhase1BeforePhase2,
            core::LogicalQueue::FaaFaultPointForTest::kAfterWitnessBeforePhase2,
            core::LogicalQueue::FaaFaultPointForTest::kAfterPhase2LostAck,
        };

        for (int idx = 0; idx < 4; ++idx) {
            std::shared_ptr<core::LogicalQueue> q;
            CHECK_OK(n1->OpenQueue(pid, &q, 500 + idx), "OpenQueue fault-matrix");
            CHECK_OK(q->SetTransportPolicy(TransportPolicy::kForceRdma), "SetPolicy kForceRdma");
            CHECK_TRUE(q->CurrentTier() == core::TransportTier::kRdmaRc, "Starts on RDMA_RC");

            const uint64_t off = static_cast<uint64_t>(idx) * 8;
            mem2[idx] = 100;

            // Warm up hint on healthy rail 0 first (+10 -> 110)
            uint64_t old_v = 0;
            CHECK_OK(q->FetchAndAddCas(&old_v, off, 10, 1), "Warmup FetchAndAddCas");
            CHECK_TRUE(old_v == 100 && mem2[idx] == 110, "Warmup counter == 110");

            // Inject exact fault window on next CAS-FAA (+25 -> must become 135, NEVER 160 or cas_uid!)
            q->InjectFaaFaultOnceForTest(cas_faults[idx]);
            CHECK_OK(q->FetchAndAddCas(&old_v, off, 25, 1),
                     "Fault-injected FetchAndAddCas idx=" + std::to_string(idx));
            CHECK_TRUE(old_v == 110,
                       "CAS-FAA returned exact old_v=110 across fault idx=" + std::to_string(idx));
            CHECK_TRUE(mem2[idx] == 135 && !IsCasUid(mem2[idx]),
                       "CAS-FAA remote counter == 135 (strictly once) idx=" + std::to_string(idx));

            const auto st = q->GetStats();
            CHECK_TRUE(st.ops_tcp == 0, "Zero TCP ops under kForceRdma");
            if (idx == 0) {
                CHECK_TRUE(st.pre_failure_retransmits == 1 && st.post_failure_skipped == 0,
                           "kBeforePhase1 classified as Pre-Failure retransmit");
            } else {
                CHECK_TRUE(st.post_failure_skipped == 1,
                           "Post-Phase1 fault window finalized/skipped without double-increment");
            }

            // Subsequent CAS-FAA on surviving rail continues cleanly (+5 -> 140)
            CHECK_OK(q->FetchAndAddCas(&old_v, off, 5, 1), "Post-recovery FetchAndAddCas");
            CHECK_TRUE(old_v == 135 && mem2[idx] == 140, "Post-recovery counter == 140");

            // Allow path cooldown to expire before next sub-test opens a fresh queue
            std::this_thread::sleep_for(std::chrono::milliseconds(70));
        }

        // Contrast: `FaaMode::kBlindRetransmit` with `kBlindAfterExecLostAck` DOES replay blindly
        // and increments twice (+25 applied before ACK loss + +25 replayed on rail 1 = +50)!
        {
            std::shared_ptr<core::LogicalQueue> qb;
            CHECK_OK(n1->OpenQueue(pid, &qb, 550), "OpenQueue blind contrast");
            CHECK_OK(qb->SetTransportPolicy(TransportPolicy::kForceRdma), "Blind kForceRdma");
            mem2[10] = 100;
            uint64_t old_b = 0;
            qb->InjectFaaFaultOnceForTest(
                core::LogicalQueue::FaaFaultPointForTest::kBlindAfterExecLostAck);
            CHECK_OK(qb->FetchAndAddBlind(&old_b, 80, 25, 1), "Blind FAA with lost ACK");
            CHECK_TRUE(old_b == 125 && mem2[10] == 150,
                       "Blind FAA replays on lost ACK and double-increments (100 -> 125 -> 150)");
        }

        n1->Stop();
        n2->Stop();
    }

    // 2. Single-NIC RDMA -> TCP Fallback mid-2-phase CAS-FAA (`kAfterPhase1BeforePhase2`):
    //    When the ONLY RDMA NIC fails right after Phase 1 writes `cas_uid` into remote memory,
    //    recovery over TCP must unlock `cas_uid -> orig_old + add` and return `orig_old`!
    {
        core::NodeConfig c1{}, c2{};
        c1.node_id = 431;
        c1.dc_bridge.mode = core::DcBridgeMode::kDisabled;
        c1.health.error_threshold = 1;  // Trip single RDMA path immediately to force TCP fallback!
        c1.nics.push_back(make_nic(0, "mlx5_2", "ens1f0", "10.10.1.1"));
        c1.tcp_binds.push_back(loopback_bind);

        c2.node_id = 432;
        c2.dc_bridge.mode = core::DcBridgeMode::kDisabled;
        c2.health.error_threshold = 1;
        c2.nics.push_back(make_nic(0, "mlx5_2", "ens1f0", "10.10.1.1"));
        c2.tcp_binds.push_back(loopback_bind);

        std::unique_ptr<core::Node> n1, n2;
        CHECK_OK(core::Node::Create(c1, &n1), "Create n1 RDMA->TCP CAS-FAA");
        CHECK_OK(core::Node::Create(c2, &n2), "Create n2 RDMA->TCP CAS-FAA");

        alignas(64) uint64_t mem1[16]{};
        alignas(64) uint64_t mem2[16]{};
        mem2[0] = 500;
        MemRegion mr1{}, mr2{};
        CHECK_OK(n1->RegisterMemory(mem1, sizeof(mem1), &mr1, 1), "Reg mem1 RDMA->TCP");
        CHECK_OK(n2->RegisterMemory(mem2, sizeof(mem2), &mr2, 1), "Reg mem2 RDMA->TCP");
        CHECK_OK(n2->Start(), "Start n2 RDMA->TCP");
        CHECK_OK(n1->Start(), "Start n1 RDMA->TCP");

        core::NodeId pid = 0;
        CHECK_OK(n1->ConnectPeer("127.0.0.1", n2->ControlBoundPorts().back(), &pid),
                 "ConnectPeer RDMA->TCP");
        std::shared_ptr<core::LogicalQueue> q;
        CHECK_OK(n1->OpenQueue(pid, &q, 560), "OpenQueue RDMA->TCP");
        CHECK_TRUE(q->CurrentTier() == core::TransportTier::kRdmaRc, "Initially on RDMA_RC");

        q->InjectFaaFaultOnceForTest(
            core::LogicalQueue::FaaFaultPointForTest::kAfterPhase1BeforePhase2);
        uint64_t old_v = 0;
        CHECK_OK(q->FetchAndAddCas(&old_v, 0, 42, 1), "FetchAndAddCas mid-Phase1 -> TCP recovery");
        CHECK_TRUE(q->CurrentTier() == core::TransportTier::kTcp, "Downgraded to TCP");
        CHECK_TRUE(old_v == 500 && mem2[0] == 542 && !IsCasUid(mem2[0]),
                   "TCP recovery finalized cas_uid -> 542 exactly once");

        // Subsequent FAA on TCP works seamlessly
        CHECK_OK(q->FetchAndAddCas(&old_v, 0, 8, 1), "Subsequent FetchAndAddCas on TCP");
        CHECK_TRUE(old_v == 542 && mem2[0] == 550, "Subsequent TCP FAA == 550");

        n1->Stop();
        n2->Stop();
    }

    // 3. Dual-NIC DCQP (`DcBridgeMode::kAlways`) Fault Window Matrix under `kForceRdma`:
    //    Tests BOTH RC->DC mid-2-phase CAS-FAA failover AND DC->DC mid-2-phase CAS-FAA failover!
    {
        core::NodeConfig c1{}, c2{};
        c1.node_id = 441;
        c1.dc_bridge.mode = core::DcBridgeMode::kAlways;
        c1.dc_bridge.enable_bg_rc_rebuild = false;
        c1.health.initial_cooldown_ms = 20;
        c1.health.probe_interval_ms = 15;
        c1.health.upgrade_success_threshold = 1;
        c1.nics.push_back(make_nic(0, "mlx5_2", "ens1f0", "10.10.1.1"));
        c1.nics.push_back(make_nic(1, "mlx5_3", "ens1f1", "10.10.1.2"));
        c1.tcp_binds.push_back(loopback_bind);

        c2.node_id = 442;
        c2.dc_bridge.mode = core::DcBridgeMode::kAlways;
        c2.dc_bridge.enable_bg_rc_rebuild = false;
        c2.health.initial_cooldown_ms = 20;
        c2.health.probe_interval_ms = 15;
        c2.health.upgrade_success_threshold = 1;
        c2.nics.push_back(make_nic(0, "mlx5_2", "ens1f0", "10.10.1.1"));
        c2.nics.push_back(make_nic(1, "mlx5_3", "ens1f1", "10.10.1.2"));
        c2.tcp_binds.push_back(loopback_bind);

        std::unique_ptr<core::Node> n1, n2;
        CHECK_OK(core::Node::Create(c1, &n1), "Create n1 DC fault-matrix");
        CHECK_OK(core::Node::Create(c2, &n2), "Create n2 DC fault-matrix");

        if (n1->DcBridgeActive() && n2->DcBridgeActive()) {
            alignas(64) uint64_t mem1[16]{};
            alignas(64) uint64_t mem2[16]{};
            MemRegion mr1{}, mr2{};
            CHECK_OK(n1->RegisterMemory(mem1, sizeof(mem1), &mr1, 1), "Reg mem1 DC fault-matrix");
            CHECK_OK(n2->RegisterMemory(mem2, sizeof(mem2), &mr2, 1), "Reg mem2 DC fault-matrix");
            CHECK_OK(n2->Start(), "Start n2 DC fault-matrix");
            CHECK_OK(n1->Start(), "Start n1 DC fault-matrix");

            core::NodeId pid = 0;
            CHECK_OK(n1->ConnectPeer("127.0.0.1", n2->ControlBoundPorts().back(), &pid),
                     "ConnectPeer DC fault-matrix");

            const core::LogicalQueue::FaaFaultPointForTest dc_faults[4] = {
                core::LogicalQueue::FaaFaultPointForTest::kBeforePhase1,
                core::LogicalQueue::FaaFaultPointForTest::kAfterPhase1BeforePhase2,
                core::LogicalQueue::FaaFaultPointForTest::kAfterWitnessBeforePhase2,
                core::LogicalQueue::FaaFaultPointForTest::kAfterPhase2LostAck,
            };

            for (int idx = 0; idx < 4; ++idx) {
                std::shared_ptr<core::LogicalQueue> q;
                CHECK_OK(n1->OpenQueue(pid, &q, 580 + idx), "OpenQueue DC fault-matrix");
                CHECK_OK(q->SetTransportPolicy(TransportPolicy::kForceRdma), "DC kForceRdma");

                // (a) RC -> DC mid-flight CAS-FAA fault recovery across fault window `idx`!
                mem2[idx] = 1000;
                q->InjectFaaFaultOnceForTest(dc_faults[idx]);
                uint64_t old_v = 0;
                CHECK_OK(q->FetchAndAddCas(&old_v, static_cast<uint64_t>(idx) * 8, 33, 1),
                         "RC->DC fault-injected FetchAndAddCas idx=" + std::to_string(idx));
                CHECK_TRUE(q->CurrentTier() == core::TransportTier::kRdmaDc,
                           "Failed over onto RDMA_DC");
                CHECK_TRUE(old_v == 1000 && mem2[idx] == 1033 && !IsCasUid(mem2[idx]),
                           "RC->DC CAS-FAA strictly Exactly-Once idx=" + std::to_string(idx));

                // Wait for rail 0 cooldown to expire so DCQP has alternate RDMA rail ready,
                // then (b) DC -> DC mid-flight CAS-FAA fault recovery across fault window `idx`!
                std::this_thread::sleep_for(std::chrono::milliseconds(70));
                q->InjectFaaFaultOnceForTest(dc_faults[idx]);
                CHECK_OK(q->FetchAndAddCas(&old_v, static_cast<uint64_t>(idx) * 8, 17, 1),
                         "DC->DC fault-injected FetchAndAddCas idx=" + std::to_string(idx));
                CHECK_TRUE(q->CurrentTier() == core::TransportTier::kRdmaDc,
                           "Remained on RDMA_DC across DC->DC recovery");
                CHECK_TRUE(old_v == 1033 && mem2[idx] == 1050 && !IsCasUid(mem2[idx]),
                           "DC->DC CAS-FAA strictly Exactly-Once idx=" + std::to_string(idx));
                CHECK_TRUE(q->GetStats().ops_tcp == 0, "Zero TCP ops on DC fault recovery");
                std::this_thread::sleep_for(std::chrono::milliseconds(70));
            }
        }
        n1->Stop();
        n2->Stop();
    }

    std::cout << "[PASS] TestOneSidedFaaAllFaultWindowsRcDcAndTcp" << std::endl;
}

void TestConcurrentMultiQueueCasFaaContentionAndFailover() {
    if (!HasActiveMlx5Roce()) {
        std::cout
            << "[PASS] TestConcurrentMultiQueueCasFaaContentionAndFailover (skipped: mlx5_2 not ACTIVE)"
            << std::endl;
        return;
    }

    auto make_nic = [](core::NicId id, const char* mlx, const char* eth, const char* ip) {
        core::LocalNicConfig nic{};
        nic.nic_id = id;
        nic.rail_id = id;
        nic.mlx_name = mlx;
        nic.eth_name = eth;
        nic.ip = ip;
        nic.ctrl_port = 0;
        nic.port_num = 1;
        nic.require_ipv4_gid = true;
        return nic;
    };
    core::TcpBindSpec loopback_bind{};
    loopback_bind.nic_id = 0xFFFFu;
    loopback_bind.ip = "127.0.0.1";
    loopback_bind.port = 0;

    core::NodeConfig c1{}, c2{};
    c1.node_id = 451;
    c1.routing = core::HashSpreadPolicy(/*allow_cross_rail=*/false, core::RebalanceMode::kSticky);
    c1.dc_bridge.mode = core::DcBridgeMode::kDisabled;
    c1.health.initial_cooldown_ms = 120;
    c1.health.probe_interval_ms = 150;
    c1.health.upgrade_success_threshold = 2;
    c1.health.op_timeout_ms = 2500;
    c1.nics.push_back(make_nic(0, "mlx5_2", "ens1f0", "10.10.1.1"));
    c1.nics.push_back(make_nic(1, "mlx5_3", "ens1f1", "10.10.1.2"));
    c1.tcp_binds.push_back(loopback_bind);

    c2.node_id = 452;
    c2.routing = core::HashSpreadPolicy(/*allow_cross_rail=*/false, core::RebalanceMode::kSticky);
    c2.dc_bridge.mode = core::DcBridgeMode::kDisabled;
    c2.health.initial_cooldown_ms = 150;
    c2.health.probe_interval_ms = 200;
    c2.health.upgrade_success_threshold = 2;
    c2.health.op_timeout_ms = 2500;
    c2.nics.push_back(make_nic(0, "mlx5_2", "ens1f0", "10.10.1.1"));
    c2.nics.push_back(make_nic(1, "mlx5_3", "ens1f1", "10.10.1.2"));
    c2.tcp_binds.push_back(loopback_bind);

    std::unique_ptr<core::Node> n1, n2;
    CHECK_OK(core::Node::Create(c1, &n1), "Create n1 contention");
    CHECK_OK(core::Node::Create(c2, &n2), "Create n2 contention");

    alignas(64) uint64_t mem1[64]{};
    alignas(64) uint64_t mem2[64]{};
    MemRegion mr1{}, mr2{};
    CHECK_OK(n1->RegisterMemory(mem1, sizeof(mem1), &mr1, 1), "Reg mem1 contention");
    CHECK_OK(n2->RegisterMemory(mem2, sizeof(mem2), &mr2, 1), "Reg mem2 contention");
    CHECK_OK(n2->Start(), "Start n2 contention");
    CHECK_OK(n1->Start(), "Start n1 contention");

    core::NodeId pid = 0;
    CHECK_OK(n1->ConnectPeer("127.0.0.1", n2->ControlBoundPorts().back(), &pid),
             "ConnectPeer contention");

    constexpr size_t kNumWorkers = 8;
    constexpr size_t kOpsPerWorker = 60;
    constexpr size_t kTotalTickets = kNumWorkers * kOpsPerWorker;

    std::vector<std::shared_ptr<core::LogicalQueue>> qs;
    CHECK_OK(n1->OpenQueueBatch(pid, kNumWorkers, &qs), "OpenQueueBatch(8) contention");

    std::vector<std::atomic<int>> ticket_seen(kTotalTickets);
    for (auto& t : ticket_seen) t.store(0);

    std::vector<std::thread> threads;
    for (size_t wi = 0; wi < kNumWorkers; ++wi) {
        threads.emplace_back([&, wi]() {
            auto& q = qs[wi];
            for (size_t step = 0; step < kOpsPerWorker; ++step) {
                // Inject live mid-2-phase and post-phase-2 faults under heavy 8-way contention!
                if (step == 15 && (wi % 2 == 0)) {
                    q->InjectFaaFaultOnceForTest(
                        core::LogicalQueue::FaaFaultPointForTest::kAfterPhase1BeforePhase2);
                } else if (step == 35 && (wi % 2 == 1)) {
                    q->InjectFaaFaultOnceForTest(
                        core::LogicalQueue::FaaFaultPointForTest::kAfterPhase2LostAck);
                } else if (step == 45 && wi == 0) {
                    q->InjectRcErrorForTest();
                }

                uint64_t old_v = 0;
                CHECK_OK(q->FetchAndAddCas(&old_v, /*remote_offset=*/0, /*add_val=*/1, 1),
                         "Contended FetchAndAddCas");
                CHECK_TRUE(!IsCasUid(old_v) && old_v < kTotalTickets,
                           "Contended CAS-FAA ticket in valid range [0..N-1]");
                ticket_seen[old_v].fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : threads) th.join();

    CHECK_TRUE(mem2[0] == kTotalTickets && !IsCasUid(mem2[0]),
               "Final contended remote counter == kTotalTickets (" +
                   std::to_string(mem2[0]) + " vs " + std::to_string(kTotalTickets) + ")");
    for (size_t t = 0; t < kTotalTickets; ++t) {
        CHECK_TRUE(ticket_seen[t].load() == 1,
                   "Ticket " + std::to_string(t) + " observed count=" +
                       std::to_string(ticket_seen[t].load()) + " (expected 1)");
    }

    qs.clear();
    n1->Stop();
    n2->Stop();
    std::cout << "[PASS] TestConcurrentMultiQueueCasFaaContentionAndFailover" << std::endl;
}

void TestCrossRailDcBridgeOnDemandAndBatchedFence() {
    if (!HasActiveMlx5Roce()) {
        std::cout << "[PASS] TestCrossRailDcBridgeOnDemandAndBatchedFence "
                     "(skipped: mlx5_2 not ACTIVE)"
                  << std::endl;
        return;
    }

    // Node 1 advertises rail_id=0 on mlx5_2; Node 2 advertises rail_id=1 on mlx5_2.
    // Under PreferSameRailPolicy + kAutoByThreshold (threshold=4, 8 queues), SyncPeerPaths
    // skips eager cross-rail AH creation in steady state, and EnsurePeerDcPath dynamically
    // resolves the cross-rail (rail 0 -> rail 1) ibv_ah on failover while fencing prior RC
    // epochs before bridging onto RDMA_DC!
    core::NodeConfig c1{}, c2{};
    c1.node_id = 901;
    c2.node_id = 902;
    c1.routing = core::PreferSameRailPolicy(core::RebalanceMode::kSticky);
    c2.routing = core::PreferSameRailPolicy(core::RebalanceMode::kSticky);
    c1.dc_bridge.mode = core::DcBridgeMode::kAutoByThreshold;
    c1.dc_bridge.qp_threshold = 4;
    c1.dc_bridge.enable_bg_rc_rebuild = false;
    c2.dc_bridge.mode = core::DcBridgeMode::kAutoByThreshold;
    c2.dc_bridge.qp_threshold = 4;
    c2.dc_bridge.enable_bg_rc_rebuild = false;
    c1.health.enable_auto_upgrade = false;
    c2.health.enable_auto_upgrade = false;

    c1.nics.push_back({0, /*rail_id=*/0, "mlx5_2", "ens1f0", "10.10.1.1", 0, 1, true});
    c1.nics.push_back({1, /*rail_id=*/0, "mlx5_2", "ens1f0", "10.10.1.1", 0, 1, true});
    c2.nics.push_back({0, /*rail_id=*/0, "mlx5_2", "ens1f0", "10.10.1.1", 0, 1, true});
    c2.nics.push_back({1, /*rail_id=*/1, "mlx5_2", "ens1f0", "10.10.1.1", 0, 1, true});
    c1.tcp_binds.push_back({0xFFFFu, "", "127.0.0.1", 0});
    c2.tcp_binds.push_back({0xFFFFu, "", "127.0.0.1", 0});

    std::unique_ptr<core::Node> n1, n2;
    CHECK_OK(core::Node::Create(c1, &n1), "Create n1 cross-rail DC");
    CHECK_OK(core::Node::Create(c2, &n2), "Create n2 cross-rail DC");
    if (!n1->DcBridgeActive() || !n2->DcBridgeActive()) {
        std::cout << "[PASS] TestCrossRailDcBridgeOnDemandAndBatchedFence "
                     "(skipped: DC not supported on HCA)"
                  << std::endl;
        return;
    }

    alignas(64) uint64_t mem1[64]{};
    alignas(64) uint64_t mem2[64]{};
    MemRegion mr1{}, mr2{};
    CHECK_OK(n1->RegisterMemory(mem1, sizeof(mem1), &mr1, 1), "Reg n1 cross-rail DC");
    CHECK_OK(n2->RegisterMemory(mem2, sizeof(mem2), &mr2, 1), "Reg n2 cross-rail DC");
    CHECK_OK(n2->Start(), "Start n2 cross-rail DC");
    CHECK_OK(n1->Start(), "Start n1 cross-rail DC");

    core::NodeId pid = 0;
    CHECK_OK(n1->ConnectPeer("127.0.0.1", n2->ControlBoundPorts().back(), &pid),
             "ConnectPeer cross-rail DC");

    std::vector<std::shared_ptr<core::LogicalQueue>> qs;
    CHECK_OK(n1->OpenQueueBatch(pid, 8, &qs, 9000), "OpenQueueBatch 8 cross-rail queues");
    for (size_t i = 0; i < qs.size(); ++i) {
        CHECK_TRUE(qs[i]->CurrentTier() == core::TransportTier::kRdmaRc,
                   "Initial queue on RDMA_RC");
        CHECK_OK(qs[i]->SetTransportPolicy(TransportPolicy::kForceRdma),
                 "SetTransportPolicy(kForceRdma)");
    }

    // Trigger RC error -> SwitchSingleQueue must resolve on-demand cross-rail DC AH (rail 0 -> 1)
    // and fence responder RC epoch BEFORE activating RDMA_DC!
    for (size_t i = 0; i < qs.size(); ++i) {
        qs[i]->InjectRcErrorForTest();
        uint64_t old_v = 0;
        CHECK_OK(qs[i]->CompareAndSwap(&old_v, i * 8, 0, 100 + i, 1),
                 "Cross-rail RC->DC failover CAS");
        CHECK_TRUE(old_v == 0 && mem2[i] == 100 + i, "Cross-rail CAS exactly-once");
        CHECK_TRUE(qs[i]->CurrentTier() == core::TransportTier::kRdmaDc,
                   "Queue bridged onto cross-rail RDMA_DC instead of failing under kForceRdma");
    }

    qs.clear();
    n1->Stop();
    n2->Stop();
    std::cout << "[PASS] TestCrossRailDcBridgeOnDemandAndBatchedFence" << std::endl;
}

// ==================== Hardware Test 1: Unified SDK Full Lifecycle ====================

struct SdkArena {
    alignas(4096) uint8_t raw[128 * 1024];
    volatile uint64_t* stop_flag() { return reinterpret_cast<volatile uint64_t*>(raw + 0); }
    volatile uint64_t* cas_slot(size_t idx) {
        return reinterpret_cast<volatile uint64_t*>(raw + 64 + idx * 8);
    }
};

int RunSdkHwNode(bool is_server,
                 uint32_t node_id,
                 const std::string& routing_str,
                 const std::string& dc_str,
                 const std::string& ip0,
                 uint16_t port0,
                 const std::string& ip1,
                 uint16_t port1,
                 const std::string& seed_ip,
                 uint16_t seed_port,
                 uint32_t duration_ms,
                 bool bidir) {
    EngineConfig cfg{};
    cfg.node_id = node_id;
    cfg.enable_rdma = true;
    cfg.enable_tcp = true;
    cfg.routing_strategy = ParseRoutingStrategy(routing_str);
    cfg.dc_policy = ParseDcPolicy(dc_str);
    cfg.dc_qp_threshold = 32;
    cfg.nic_poll_ms = 2;
    cfg.rc_ack_timeout = 12;
    cfg.health.initial_cooldown_ms = 250;
    cfg.health.probe_interval_ms = 120;
    cfg.health.upgrade_success_threshold = 2;
    cfg.health.op_timeout_ms = 2000;
    cfg.rdma_devices.push_back({"ens1f0", "mlx5_2", ip0, port0, 0, 1});
    cfg.rdma_devices.push_back({"ens1f1", "mlx5_3", ip1, port1, 1, 1});

    std::unique_ptr<Engine> engine;
    CHECK_OK(Engine::Create(cfg, &engine), "Engine::Create");

    auto arena = std::make_unique<SdkArena>();
    std::memset(arena.get(), 0, sizeof(SdkArena));
    MemRegion arena_mr{};
    CHECK_OK(engine->RegisterMemory(arena->raw, sizeof(arena->raw), &arena_mr),
             "RegisterMemory(arena)");

    std::vector<uint8_t> staging(16384, 0);
    MemRegion staging_mr{};
    CHECK_OK(engine->RegisterMemory(staging.data(), staging.size(), &staging_mr),
             "RegisterMemory(staging)");

    engine->SetTransportSwitchCallback([node_id](const TransportSwitchEvent& ev) {
        std::cout << "[SDK_EVENT node=" << node_id << "] epoch=" << ev.epoch << " "
                  << TransportKindName(ev.from) << "(" << ev.from_local_nic << "->"
                  << ev.from_remote_nic << ") => " << TransportKindName(ev.to) << "("
                  << ev.to_local_nic << "->" << ev.to_remote_nic
                  << ") lat_us=" << ev.switch_latency_us << " reason=" << ev.reason << std::endl;
    });

    std::mutex ch_mu;
    std::condition_variable ch_cv;
    std::shared_ptr<Channel> incoming_ch;
    engine->SetIncomingChannelCallback([&](std::shared_ptr<Channel> ch) {
        std::lock_guard<std::mutex> lk(ch_mu);
        if (!incoming_ch) {
            incoming_ch = std::move(ch);
            ch_cv.notify_all();
        }
    });

    CHECK_OK(engine->Start(), "engine->Start");
    std::cout << "[SDK_NODE " << node_id << "] started rdma=" << engine->RdmaAvailable()
              << " dc_plugin=" << engine->DcBridgeAvailable() << " routing=" << routing_str
              << " dc_policy=" << dc_str << std::endl;

    auto run_load = [&](Channel& ch, uint32_t ms) {
        uint64_t expected_cas = 0;
        uint64_t writes_ok = 0;
        uint64_t max_gap_us = 0;
        const uint64_t cas_off = 64 + static_cast<uint64_t>(node_id) * 8;
        const uint64_t write_off = 4096 + static_cast<uint64_t>(node_id) * 8192;
        const uint64_t end_us = SteadyUs() + static_cast<uint64_t>(ms) * 1000ull;

        while (SteadyUs() < end_us) {
            const uint64_t t0 = SteadyUs();
            uint64_t old_v = 0;
            CHECK_OK(ch.CompareAndSwap(&old_v, cas_off, expected_cas, expected_cas + 1,
                                       arena_mr.region_id),
                     "SDK CAS");
            CHECK_TRUE(old_v == expected_cas,
                       "SDK CAS Exactly-Once mismatch on node " + std::to_string(node_id) +
                           " expected=" + std::to_string(expected_cas) +
                           " got=" + std::to_string(old_v));
            ++expected_cas;

            auto* wptr = reinterpret_cast<uint64_t*>(staging.data());
            for (size_t k = 0; k < 4096 / sizeof(uint64_t); ++k) {
                wptr[k] = ((static_cast<uint64_t>(node_id) << 56) | expected_cas) ^ k;
            }
            CHECK_OK(ch.Write(staging.data(), write_off, 4096, OpSemantics::kExactlyOnce,
                              arena_mr.region_id),
                     "SDK 4KB Write");
            auto* rptr = staging.data() + 4096;
            CHECK_OK(ch.Read(rptr, write_off, 4096, arena_mr.region_id), "SDK 4KB Read");
            CHECK_TRUE(std::memcmp(staging.data(), rptr, 4096) == 0,
                       "SDK 4KB payload mismatch");
            ++writes_ok;

            const uint64_t dt = SteadyUs() - t0;
            if (dt > max_gap_us) max_gap_us = dt;
        }
        return std::make_tuple(expected_cas, writes_ok, max_gap_us);
    };

    if (is_server) {
        {
            std::unique_lock<std::mutex> lk(ch_mu);
            ch_cv.wait_for(lk, std::chrono::seconds(15), [&]() { return incoming_ch != nullptr; });
        }
        CHECK_TRUE(incoming_ch != nullptr, "Server did not receive incoming Channel");

        uint64_t rev_cas = 0, rev_writes = 0, rev_gap = 0;
        if (bidir) {
            std::tie(rev_cas, rev_writes, rev_gap) = run_load(*incoming_ch, duration_ms);
            const uint64_t done = 1;
            CHECK_OK(incoming_ch->Write(&done, 0, sizeof(done), OpSemantics::kIdempotent,
                                        arena_mr.region_id),
                     "Signal stop_flag to client");
        }

        const uint64_t deadline = SteadyUs() + (duration_ms + 12000ull) * 1000ull;
        while (*arena->stop_flag() == 0 && SteadyUs() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        const auto st = incoming_ch->GetStats();
        int16_t lnic = -1, rnic = -1;
        (void)incoming_ch->CurrentRdmaPath(&lnic, &rnic);
        std::cout << "[SDK_SUMMARY node=" << node_id << "] active="
                  << TransportKindName(st.active_transport) << " path=(" << lnic << "->" << rnic
                  << ") epoch=" << st.epoch << " ops_rc=" << st.ops_rdma_rc
                  << " ops_dc=" << st.ops_rdma_dc << " ops_tcp=" << st.ops_tcp
                  << " downgrades=" << st.downgrades << " upgrades=" << st.upgrades
                  << " pre_retx=" << st.pre_failure_retransmits
                  << " post_skip=" << st.post_failure_skipped
                  << " rev_cas=" << rev_cas << " rev_max_gap_us=" << rev_gap << std::endl;
        incoming_ch->Close();
    } else {
        uint32_t peer_id = 0;
        CHECK_OK(engine->ConnectPeer(seed_ip, seed_port, &peer_id), "ConnectPeer");
        std::unique_ptr<Channel> ch;
        CHECK_OK(engine->OpenChannel(peer_id, &ch), "OpenChannel");
        {
            int16_t init_l = -1, init_r = -1;
            (void)ch->CurrentRdmaPath(&init_l, &init_r);
            std::cout << "[SDK_CLIENT_CONNECTED] transport="
                      << TransportKindName(ch->CurrentTransport()) << " path=(" << init_l << "->"
                      << init_r << ")" << std::endl;
        }

        auto [cas_ok, writes_ok, max_gap_us] = run_load(*ch, duration_ms);

        uint64_t remote_cas = 0;
        CHECK_OK(ch->Read(&remote_cas, 64 + static_cast<uint64_t>(node_id) * 8,
                          sizeof(remote_cas), arena_mr.region_id),
                 "Read final CAS");
        CHECK_TRUE(remote_cas == cas_ok, "Final remote CAS counter mismatch!");

        const uint64_t done = 1;
        CHECK_OK(ch->Write(&done, 0, sizeof(done), OpSemantics::kIdempotent, arena_mr.region_id),
                 "Signal stop_flag to server");

        if (bidir) {
            const uint64_t deadline = SteadyUs() + 10000000ull;
            while (*arena->stop_flag() == 0 && SteadyUs() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }

        const auto st = ch->GetStats();
        int16_t lnic = -1, rnic = -1;
        (void)ch->CurrentRdmaPath(&lnic, &rnic);
        std::cout << "[SDK_SUMMARY node=" << node_id << "] active="
                  << TransportKindName(st.active_transport) << " path=(" << lnic << "->" << rnic
                  << ") epoch=" << st.epoch << " cas_ok=" << cas_ok << " writes_ok=" << writes_ok
                  << " max_gap_us=" << max_gap_us << " ops_rc=" << st.ops_rdma_rc
                  << " ops_dc=" << st.ops_rdma_dc << " ops_tcp=" << st.ops_tcp
                  << " downgrades=" << st.downgrades << " upgrades=" << st.upgrades
                  << " pre_retx=" << st.pre_failure_retransmits
                  << " post_skip=" << st.post_failure_skipped << std::endl;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        ch->Close();
    }

    engine->Stop();
    return 0;
}

// ==================== Hardware Test 2: Multi-QP Scale Sweep (1..512 QPs) ====================

struct ScaleArena {
    alignas(4096) uint8_t raw[512 * 1024];
    volatile uint64_t* stop_flag() { return reinterpret_cast<volatile uint64_t*>(raw + 0); }
    volatile uint64_t* trigger_remote_fault() {
        return reinterpret_cast<volatile uint64_t*>(raw + 8);
    }
    volatile uint64_t* cas_slot(size_t q_idx) {
        return reinterpret_cast<volatile uint64_t*>(raw + 64 + q_idx * 8);
    }
};

int RunScaleSweep(bool is_server,
                  const std::string& dc_mode_str,
                  uint32_t qp_threshold,
                  uint32_t num_qps,
                  const std::string& fault_side,
                  const std::string& ip0,
                  uint16_t port0,
                  const std::string& ip1,
                  uint16_t port1,
                  const std::string& seed_ip,
                  uint16_t seed_port,
                  const std::string& out_csv) {
    EngineConfig cfg{};
    cfg.node_id = is_server ? 1 : 0;
    cfg.enable_rdma = true;
    cfg.enable_tcp = true;
    cfg.routing_strategy = RoutingStrategy::kPreferSameRail;
    cfg.dc_policy = ParseDcPolicy(dc_mode_str);
    cfg.dc_qp_threshold = qp_threshold;
    cfg.dc_pool_size = 8;
    cfg.nic_poll_ms = 1;
    cfg.rc_ack_timeout = 12;
    cfg.health.initial_cooldown_ms = 400;
    cfg.health.probe_interval_ms = 200;
    cfg.health.upgrade_success_threshold = 2;
    cfg.health.op_timeout_ms = 4000;
    cfg.health.enable_auto_upgrade = true;
    cfg.rdma_devices.push_back({"ens1f0", "mlx5_2", ip0, port0, 0, 1});
    cfg.rdma_devices.push_back({"ens1f1", "mlx5_3", ip1, port1, 1, 1});

    std::unique_ptr<Engine> engine;
    CHECK_OK(Engine::Create(cfg, &engine), "ScaleSweep Engine::Create");

    auto arena = std::make_unique<ScaleArena>();
    std::memset(arena.get(), 0, sizeof(ScaleArena));
    MemRegion arena_mr{};
    CHECK_OK(engine->RegisterMemory(arena->raw, sizeof(arena->raw), &arena_mr),
             "ScaleSweep RegisterMemory(arena)");

    std::mutex sw_mu;
    std::vector<double> primary_switch_us;
    std::vector<double> bg_rebuild_ms;
    uint64_t first_switch_wall_us = 0;
    uint64_t last_primary_wall_us = 0;
    uint64_t last_rebuild_wall_us = 0;
    uint32_t primary_count = 0;
    uint32_t rebuild_count = 0;

    if (!is_server) {
        primary_switch_us.reserve(num_qps);
        bg_rebuild_ms.reserve(num_qps);
        engine->SetTransportSwitchCallback([&](const TransportSwitchEvent& ev) {
            const uint64_t now = SteadyUs();
            std::lock_guard<std::mutex> lk(sw_mu);
            if (ev.epoch == 2 &&
                (ev.to == TransportKind::kRdmaDc || ev.to == TransportKind::kRdmaRc)) {
                if (first_switch_wall_us == 0) {
                    first_switch_wall_us =
                        (now > ev.switch_latency_us) ? (now - ev.switch_latency_us) : now;
                }
                const double span_us =
                    static_cast<double>(now - first_switch_wall_us);
                primary_switch_us.push_back(
                    std::max<double>(static_cast<double>(ev.switch_latency_us), span_us));
                last_primary_wall_us = now;
                ++primary_count;
            } else if (ev.from == TransportKind::kRdmaDc && ev.to == TransportKind::kRdmaRc) {
                if (first_switch_wall_us != 0) {
                    bg_rebuild_ms.push_back(
                        static_cast<double>(now - first_switch_wall_us) / 1000.0);
                }
                last_rebuild_wall_us = now;
                ++rebuild_count;
            }
        });
    }

    CHECK_OK(engine->Start(), "ScaleSweep Start");

    if (is_server) {
        std::cout << "[SCALE_SERVER] ready mode=" << dc_mode_str << " qps=" << num_qps
                  << " dc_avail=" << engine->DcBridgeAvailable() << std::endl;
        bool fault_fired = false;
        const uint64_t deadline = SteadyUs() + 30000000ull;
        while (*arena->stop_flag() == 0 && SteadyUs() < deadline) {
            if (!fault_fired && *arena->trigger_remote_fault() == 1) {
                fault_fired = true;
                SafeSetLink("ens1f0", false);
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        if (fault_fired) {
            SafeSetLink("ens1f0", true);
        }
        engine->Stop();
        return 0;
    }

    // Client side:
    uint32_t peer_id = 0;
    CHECK_OK(engine->ConnectPeer(seed_ip, seed_port, &peer_id), "ScaleSweep ConnectPeer");

    const uint64_t open_t0 = SteadyUs();
    std::vector<std::unique_ptr<Channel>> channels;
    CHECK_OK(engine->OpenChannelBatch(peer_id, num_qps, &channels), "OpenChannelBatch");
    const double batch_open_ms = static_cast<double>(SteadyUs() - open_t0) / 1000.0;
    CHECK_TRUE(channels.size() == num_qps, "Opened expected number of QPs");

    // Verify all QPs initially land on Rail 0 (0->0) RDMA_RC.
    for (uint32_t i = 0; i < num_qps; ++i) {
        int16_t l = -1, r = -1;
        CHECK_TRUE(channels[i]->CurrentTransport() == TransportKind::kRdmaRc &&
                       channels[i]->CurrentRdmaPath(&l, &r) && l == 0 && r == 0,
                   "QP did not start on RDMA_RC(0->0)");
    }

    std::vector<uint8_t> wbuf(num_qps * 256, 0xAB);
    MemRegion wmr{};
    CHECK_OK(engine->RegisterMemory(wbuf.data(), wbuf.size(), &wmr), "Register wbuf");

    std::vector<uint64_t> expected_cas(num_qps, 0);
    std::atomic<bool> stop_workers{false};
    std::atomic<uint64_t> fault_window_start_us{0};
    std::atomic<uint64_t> fault_window_end_us{0};
    std::atomic<uint64_t> total_errors{0};

    const uint32_t num_workers = std::min<uint32_t>(num_qps, 16u);
    std::vector<std::vector<double>> worker_window_lats(num_workers);
    for (auto& v : worker_window_lats) v.reserve(32768);

    std::vector<std::thread> workers;
    workers.reserve(num_workers);
    for (uint32_t w = 0; w < num_workers; ++w) {
        workers.emplace_back([&, w]() {
            uint64_t iter = 0;
            while (!stop_workers.load(std::memory_order_relaxed)) {
                for (uint32_t q = w; q < num_qps; q += num_workers) {
                    if (stop_workers.load(std::memory_order_relaxed)) break;
                    const uint64_t t0 = SteadyUs();
                    Status st;
                    // Every 4th iteration on each QP is a strict Exactly-Once CAS;
                    // remaining iterations are 256B Exactly-Once Writes to maximize QP pressure.
                    if ((iter & 3u) == 0) {
                        uint64_t old_v = 0;
                        const uint64_t exp = expected_cas[q];
                        st = channels[q]->CompareAndSwap(
                            &old_v, 64 + static_cast<uint64_t>(q) * 8, exp, exp + 1,
                            arena_mr.region_id);
                        if (!st.ok() || old_v != exp) {
                            total_errors.fetch_add(1);
                        } else {
                            expected_cas[q] = exp + 1;
                        }
                    } else {
                        const uint64_t off = 8192 + static_cast<uint64_t>(q) * 256;
                        st = channels[q]->Write(wbuf.data() + q * 256, off, 256,
                                                OpSemantics::kExactlyOnce, arena_mr.region_id);
                        if (!st.ok()) {
                            total_errors.fetch_add(1);
                        }
                    }
                    const uint64_t t1 = SteadyUs();
                    const uint64_t win0 = fault_window_start_us.load(std::memory_order_relaxed);
                    const uint64_t win1 = fault_window_end_us.load(std::memory_order_relaxed);
                    if (win0 != 0 && t1 >= win0 && t0 <= win1) {
                        worker_window_lats[w].push_back(static_cast<double>(t1 - t0));
                    }
                }
                ++iter;
            }
        });
    }

    // Warmup 600 ms on Rail 0.
    std::this_thread::sleep_for(std::chrono::milliseconds(600));

    // Arm failover latency capture window [t_now - 20ms, t_now + 2500ms] and inject NIC 0 failure!
    const uint64_t trig_us = SteadyUs();
    fault_window_start_us.store(trig_us - 20000ull, std::memory_order_release);
    fault_window_end_us.store(trig_us + 2500000ull, std::memory_order_release);

    if (fault_side == "local") {
        SafeSetLink("ens1f0", false);
    } else {
        const uint64_t one = 1;
        CHECK_OK(channels[0]->Write(&one, 8, sizeof(one), OpSemantics::kIdempotent,
                                    arena_mr.region_id),
                 "Trigger remote ens1f0 down");
    }

    // Wait for all QPs to switch off NIC 0 AND (if DC bridge ran) finish background RC rebuild!
    const uint64_t wait_deadline = SteadyUs() + 15000000ull;
    while (SteadyUs() < wait_deadline) {
        bool all_on_rc_rail1 = true;
        for (uint32_t i = 0; i < num_qps; ++i) {
            int16_t l = -1, r = -1;
            if (channels[i]->CurrentTransport() != TransportKind::kRdmaRc ||
                !channels[i]->CurrentRdmaPath(&l, &r) || l != 1 || r != 1) {
                all_on_rc_rail1 = false;
                break;
            }
        }
        if (all_on_rc_rail1) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // Run 300 ms post-failover steady state on Rail 1 to verify stability & zero errors.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    stop_workers.store(true, std::memory_order_release);
    for (auto& t : workers) t.join();

    // Verify every single QP's remote CAS counter matches expected_cas[q] 100%!
    for (uint32_t q = 0; q < num_qps; ++q) {
        uint64_t remote_v = 0;
        CHECK_OK(channels[q]->Read(&remote_v, 64 + static_cast<uint64_t>(q) * 8,
                                   sizeof(remote_v), arena_mr.region_id),
                 "Verify final CAS");
        if (remote_v != expected_cas[q]) {
            total_errors.fetch_add(1);
        }
    }

    uint64_t sum_rc = 0, sum_dc = 0, sum_tcp = 0;
    for (uint32_t q = 0; q < num_qps; ++q) {
        const auto st = channels[q]->GetStats();
        sum_rc += st.ops_rdma_rc;
        sum_dc += st.ops_rdma_dc;
        sum_tcp += st.ops_tcp;
    }

    // Signal server to restore link & stop.
    const uint64_t done = 1;
    (void)channels[0]->Write(&done, 0, sizeof(done), OpSemantics::kIdempotent, arena_mr.region_id);
    if (fault_side == "local") {
        SafeSetLink("ens1f0", true);
    }

    std::vector<double> all_win_lats;
    for (const auto& v : worker_window_lats) {
        all_win_lats.insert(all_win_lats.end(), v.begin(), v.end());
    }

    double sw_p50 = 0, sw_p99 = 0, sw_max = 0, bg_rc_max_ms = 0;
    {
        std::lock_guard<std::mutex> lk(sw_mu);
        sw_p50 = Percentile(primary_switch_us, 0.50);
        sw_p99 = Percentile(primary_switch_us, 0.99);
        sw_max = Percentile(primary_switch_us, 1.00);
        bg_rc_max_ms = Percentile(bg_rebuild_ms, 1.00);
    }
    const double op_p50 = Percentile(all_win_lats, 0.50);
    const double op_p99 = Percentile(all_win_lats, 0.99);
    const double op_max = Percentile(all_win_lats, 1.00);

    std::cout << "[SCALE_RESULT] mode=" << dc_mode_str << " fault=" << fault_side
              << " qps=" << num_qps << " open_ms=" << std::fixed << std::setprecision(2)
              << batch_open_ms << " sw_p50_us=" << sw_p50 << " sw_p99_us=" << sw_p99
              << " sw_max_us=" << sw_max << " bg_rc_rebuild_ms=" << bg_rc_max_ms
              << " op_p50_us=" << op_p50 << " op_p99_us=" << op_p99 << " op_max_us=" << op_max
              << " ops_rc=" << sum_rc << " ops_dc=" << sum_dc << " ops_tcp=" << sum_tcp
              << " errors=" << total_errors.load() << std::endl;

    if (!out_csv.empty()) {
        const bool exists = std::ifstream(out_csv).good();
        std::ofstream csv(out_csv, std::ios::app);
        if (!exists) {
            csv << "dc_mode,qp_threshold,fault_side,qps,batch_open_ms,sw_p50_us,sw_p99_us,"
                   "sw_max_us,bg_rc_rebuild_ms,op_p50_us,op_p99_us,op_max_us,ops_rc,ops_dc,"
                   "ops_tcp,errors\n";
        }
        csv << dc_mode_str << "," << qp_threshold << "," << fault_side << "," << num_qps << ","
            << std::fixed << std::setprecision(2) << batch_open_ms << "," << sw_p50 << ","
            << sw_p99 << "," << sw_max << "," << bg_rc_max_ms << "," << op_p50 << "," << op_p99
            << "," << op_max << "," << sum_rc << "," << sum_dc << "," << sum_tcp << ","
            << total_errors.load() << "\n";
    }

    for (auto& ch : channels) ch->Close();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    engine->Stop();
    return total_errors.load() == 0 ? 0 : 1;
}

// ==================== Hardware Test 3: Setup & Detection Mechanism Comparison ====================

int RunSetupAndDetectBench(bool is_server,
                           uint8_t rc_ack_timeout,
                           const std::string& ip0,
                           uint16_t port0,
                           const std::string& ip1,
                           uint16_t port1,
                           const std::string& seed_ip,
                           uint16_t seed_port,
                           const std::string& action,
                           uint32_t param_n,
                           const std::string& out_csv) {
    EngineConfig cfg{};
    cfg.node_id = is_server ? 1 : 0;
    cfg.enable_rdma = true;
    cfg.enable_tcp = true;
    cfg.dc_policy = DcBridgePolicy::kDisabled;
    cfg.nic_poll_ms = 1;
    cfg.rc_ack_timeout = rc_ack_timeout;
    cfg.disable_bilateral_push = (action == "unilateral_timeout");
    cfg.health.op_timeout_ms = 8000;
    cfg.rdma_devices.push_back({"ens1f0", "mlx5_2", ip0, port0, 0, 1});
    cfg.rdma_devices.push_back({"ens1f1", "mlx5_3", ip1, port1, 1, 1});

    std::unique_ptr<Engine> engine;
    CHECK_OK(Engine::Create(cfg, &engine), "CmpBench Engine::Create");

    auto arena = std::make_unique<ScaleArena>();
    std::memset(arena.get(), 0, sizeof(ScaleArena));
    MemRegion arena_mr{};
    CHECK_OK(engine->RegisterMemory(arena->raw, sizeof(arena->raw), &arena_mr),
             "CmpBench RegisterMemory");
    CHECK_OK(engine->Start(), "CmpBench Start");

    if (is_server) {
        std::cout << "[CMP_SERVER] ready action=" << action << " ack_to="
                  << static_cast<int>(rc_ack_timeout) << std::endl;
        bool triggered = false;
        const uint64_t deadline = SteadyUs() + 30000000ull;
        while (*arena->stop_flag() == 0 && SteadyUs() < deadline) {
            const uint64_t cmd = *arena->trigger_remote_fault();
            if (!triggered && cmd != 0) {
                triggered = true;
                // Identical physical fault (`ip link set ens1f0 down` on node-1) for BOTH
                // `bilateral_push` and `unilateral_timeout`!
                SafeSetLink("ens1f0", false);
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        if (triggered) {
            SafeSetLink("ens1f0", true);
        }
        engine->Stop();
        return 0;
    }

    const uint64_t seed_t0 = SteadyUs();
    uint32_t peer_id = 0;
    CHECK_OK(engine->ConnectPeer(seed_ip, seed_port, &peer_id), "CmpBench ConnectPeer");
    const double seed_ms = static_cast<double>(SteadyUs() - seed_t0) / 1000.0;

    if (action == "setup_batch" || action == "setup_seq") {
        std::vector<std::unique_ptr<Channel>> chs;
        const uint64_t t0 = SteadyUs();
        if (action == "setup_batch") {
            CHECK_OK(engine->OpenChannelBatch(peer_id, param_n, &chs), "OpenChannelBatch");
        } else {
            chs.resize(param_n);
            for (uint32_t i = 0; i < param_n; ++i) {
                CHECK_OK(engine->OpenChannel(peer_id, &chs[i]), "OpenChannel");
            }
        }
        const double open_ms = static_cast<double>(SteadyUs() - t0) / 1000.0;
        uint64_t v = 42;
        CHECK_OK(chs.back()->Write(&v, 64, sizeof(v), OpSemantics::kExactlyOnce,
                                   arena_mr.region_id),
                 "Verify last channel");
        const uint64_t done = 1;
        (void)chs[0]->Write(&done, 0, sizeof(done), OpSemantics::kIdempotent, arena_mr.region_id);
        std::cout << "[CMP_SETUP] mode=" << action << " qps=" << param_n
                  << " seed_ms=" << std::fixed << std::setprecision(2) << seed_ms
                  << " open_ms=" << open_ms
                  << " per_qp_us=" << (open_ms * 1000.0 / std::max<uint32_t>(1, param_n))
                  << std::endl;
        if (!out_csv.empty()) {
            const bool exists = std::ifstream(out_csv).good();
            std::ofstream csv(out_csv, std::ios::app);
            if (!exists) csv << "mode,qps,seed_ms,open_ms,per_qp_us\n";
            csv << action << "," << param_n << "," << std::fixed << std::setprecision(3)
                << seed_ms << "," << open_ms << ","
                << (open_ms * 1000.0 / std::max<uint32_t>(1, param_n)) << "\n";
        }
        for (auto& c : chs) c->Close();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        engine->Stop();
        return 0;
    }

    // Detection comparison: `bilateral_push` (cmd=1) vs `unilateral_timeout` (cmd=2)
    std::unique_ptr<Channel> ch;
    CHECK_OK(engine->OpenChannel(peer_id, &ch), "CmpBench OpenChannel");
    uint64_t exp = 0;
    for (int i = 0; i < 50; ++i) {
        uint64_t old_v = 0;
        CHECK_OK(ch->CompareAndSwap(&old_v, 64, exp, exp + 1, arena_mr.region_id), "Warmup CAS");
        ++exp;
    }

    const uint64_t cmd = (action == "bilateral_push") ? 1ull : 2ull;
    CHECK_OK(ch->Write(&cmd, 8, sizeof(cmd), OpSemantics::kIdempotent, arena_mr.region_id),
             "Arm fault cmd");

    double max_op_ms = 0.0;
    double switch_ms = 0.0;
    const uint64_t loop_t0 = SteadyUs();
    while (SteadyUs() - loop_t0 < 6000000ull) {
        const uint64_t op0 = SteadyUs();
        uint64_t old_v = 0;
        CHECK_OK(ch->CompareAndSwap(&old_v, 64, exp, exp + 1, arena_mr.region_id),
                 "Failover CAS");
        CHECK_TRUE(old_v == exp, "CAS Exactly-Once preserved across detection test");
        ++exp;
        const double dt_ms = static_cast<double>(SteadyUs() - op0) / 1000.0;
        if (dt_ms > max_op_ms) max_op_ms = dt_ms;
        int16_t l = -1, r = -1;
        if (ch->CurrentRdmaPath(&l, &r) && l == 1 && r == 1) {
            switch_ms = max_op_ms;
            break;
        }
    }

    const uint64_t done = 1;
    (void)ch->Write(&done, 0, sizeof(done), OpSemantics::kIdempotent, arena_mr.region_id);
    std::cout << "[CMP_DETECT] mode=" << action << " rc_ack_timeout="
              << static_cast<int>(rc_ack_timeout) << " recovery_stall_ms=" << std::fixed
              << std::setprecision(3) << switch_ms << " verified_cas=" << exp << std::endl;
    if (!out_csv.empty()) {
        const bool exists = std::ifstream(out_csv).good();
        std::ofstream csv(out_csv, std::ios::app);
        if (!exists) csv << "mode,rc_ack_timeout,recovery_stall_ms,verified_cas\n";
        csv << action << "," << static_cast<int>(rc_ack_timeout) << "," << std::fixed
            << std::setprecision(3) << switch_ms << "," << exp << "\n";
    }
    ch->Close();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    engine->Stop();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string mode = (argc > 1) ? argv[1] : "unit";

    if (mode == "unit") {
        TestUnifiedBilateralEngineP2P();
        TestDcBridgeConfigAndGracefulFallback();
        TestShardedImmCqMultiQueueAndFailover();
        TestOneSidedFaaBothModesRcAndDc();
        TestOneSidedFaaAllFaultWindowsRcDcAndTcp();
        TestConcurrentMultiQueueCasFaaContentionAndFailover();
        TestCrossRailDcBridgeOnDemandAndBatchedFence();
        std::cout << "ALL M3 UNIT TESTS PASSED!" << std::endl;
        return 0;
    }

    if (mode == "sdk_server") {
        // sdk_server <routing> <dc_policy> <ip0> <port0> <ip1> <port1> <dur_ms> <bidir:0|1>
        if (argc < 10) return 1;
        return RunSdkHwNode(true, 1, argv[2], argv[3], argv[4],
                            static_cast<uint16_t>(std::atoi(argv[5])), argv[6],
                            static_cast<uint16_t>(std::atoi(argv[7])), "", 0,
                            static_cast<uint32_t>(std::atoi(argv[8])), std::atoi(argv[9]) != 0);
    }

    if (mode == "sdk_client") {
        // sdk_client <routing> <dc_policy> <ip0> <port0> <ip1> <port1> <seed_ip> <seed_port> <dur_ms> <bidir:0|1>
        if (argc < 12) return 1;
        return RunSdkHwNode(false, 0, argv[2], argv[3], argv[4],
                            static_cast<uint16_t>(std::atoi(argv[5])), argv[6],
                            static_cast<uint16_t>(std::atoi(argv[7])), argv[8],
                            static_cast<uint16_t>(std::atoi(argv[9])),
                            static_cast<uint32_t>(std::atoi(argv[10])), std::atoi(argv[11]) != 0);
    }

    if (mode == "scale_server") {
        // scale_server <dc_mode> <threshold> <num_qps> <fault_side> <ip0> <port0> <ip1> <port1>
        if (argc < 10) return 1;
        return RunScaleSweep(true, argv[2], static_cast<uint32_t>(std::atoi(argv[3])),
                             static_cast<uint32_t>(std::atoi(argv[4])), argv[5], argv[6],
                             static_cast<uint16_t>(std::atoi(argv[7])), argv[8],
                             static_cast<uint16_t>(std::atoi(argv[9])), "", 0, "");
    }

    if (mode == "scale_client") {
        // scale_client <dc_mode> <threshold> <num_qps> <fault_side> <ip0> <port0> <ip1> <port1> <seed_ip> <seed_port> [out_csv]
        if (argc < 12) return 1;
        const std::string csv = (argc > 12) ? argv[12] : "";
        return RunScaleSweep(false, argv[2], static_cast<uint32_t>(std::atoi(argv[3])),
                             static_cast<uint32_t>(std::atoi(argv[4])), argv[5], argv[6],
                             static_cast<uint16_t>(std::atoi(argv[7])), argv[8],
                             static_cast<uint16_t>(std::atoi(argv[9])), argv[10],
                             static_cast<uint16_t>(std::atoi(argv[11])), csv);
    }

    if (mode == "cmp_server") {
        // cmp_server <rc_ack_timeout> <ip0> <port0> <ip1> <port1> <action> <param_n>
        if (argc < 9) return 1;
        return RunSetupAndDetectBench(
            true, static_cast<uint8_t>(std::atoi(argv[2])), argv[3],
            static_cast<uint16_t>(std::atoi(argv[4])), argv[5],
            static_cast<uint16_t>(std::atoi(argv[6])), "", 0, argv[7],
            static_cast<uint32_t>(std::atoi(argv[8])), "");
    }

    if (mode == "cmp_client") {
        // cmp_client <rc_ack_timeout> <ip0> <port0> <ip1> <port1> <seed_ip> <seed_port> <action> <param_n> [out_csv]
        if (argc < 11) return 1;
        const std::string csv = (argc > 11) ? argv[11] : "";
        return RunSetupAndDetectBench(
            false, static_cast<uint8_t>(std::atoi(argv[2])), argv[3],
            static_cast<uint16_t>(std::atoi(argv[4])), argv[5],
            static_cast<uint16_t>(std::atoi(argv[6])), argv[7],
            static_cast<uint16_t>(std::atoi(argv[8])), argv[9],
            static_cast<uint32_t>(std::atoi(argv[10])), csv);
    }

    std::cerr << "Unknown mode: " << mode << std::endl;
    return 1;
}
