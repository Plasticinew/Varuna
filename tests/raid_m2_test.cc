#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "raid/core/node.h"
#include "raid/core/routing_policy.h"
#include "raid/core/zqp_compat.h"

using namespace raid;
using namespace raid::core;

namespace {

uint64_t SteadyUs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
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

// ==================== M2 Unit Tests ====================

std::vector<PathCandidate> Make2x2Candidates(NicState l0, NicState l1, NicState r0, NicState r1) {
    std::vector<PathCandidate> c(4);
    c[0] = {{0, 0}, 0, 0, l0, r0, PathState::kHealthy, 5, 0};
    c[1] = {{0, 1}, 0, 1, l0, r1, PathState::kHealthy, 6, 0};
    c[2] = {{1, 0}, 1, 0, l1, r0, PathState::kHealthy, 6, 0};
    c[3] = {{1, 1}, 1, 1, l1, r1, PathState::kHealthy, 5, 0};
    return c;
}

void TestRoutingPoliciesAndStickyRebalance() {
    auto pref = PreferSameRailPolicy(RebalanceMode::kSticky);
    auto all_up = Make2x2Candidates(NicState::kUp, NicState::kUp, NicState::kUp, NicState::kUp);
    CHECK_TRUE((pref.select_path(all_up, PathId{}, 1) == PathId{0, 0}), "PreferSameRail initial (0,0)");

    auto r0_down = Make2x2Candidates(NicState::kUp, NicState::kUp, NicState::kDown, NicState::kUp);
    CHECK_TRUE((pref.select_path(r0_down, PathId{0, 0}, 1) == PathId{1, 1}),
               "PreferSameRail R0 down -> (1,1)");

    // Sticky check: when R0 recovers, queue already on healthy same-rail (1,1) MUST NOT rebalance!
    const PathCandidate& cand_11 = all_up[3];
    const PathCandidate& cand_00 = all_up[0];
    CHECK_TRUE(!pref.should_rebalance(&cand_11, cand_00, TransportTier::kRdmaRc),
               "Sticky mode must stay on healthy same-rail (1,1)");

    // Preemptive check: kPreemptive mode DOES rebalance back to (0,0) when R0 recovers.
    auto pre_pol = PreferSameRailPolicy(RebalanceMode::kPreemptive);
    CHECK_TRUE(pre_pol.should_rebalance(&cand_11, cand_00, TransportTier::kRdmaRc),
               "Preemptive mode rebalances from (1,1) to (0,0)");

    // Cross-fault: L1 down + R0 down -> (0, 1) selected!
    auto cross_only =
        Make2x2Candidates(NicState::kUp, NicState::kDown, NicState::kDown, NicState::kUp);
    CHECK_TRUE((pref.select_path(cross_only, PathId{0, 0}, 1) == PathId{0, 1}),
               "PreferSameRail cross-fault L1+R0 down -> (0,1)");

    // Sticky check from cross-rail: when R0 recovers, queue on temporary cross-rail (0,1)
    // SHOULD rebalance back to same-rail (0,0)!
    const PathCandidate& cand_01 = all_up[1];
    CHECK_TRUE(pref.should_rebalance(&cand_01, cand_00, TransportTier::kRdmaRc),
               "Sticky mode must rebalance from cross-rail (0,1) back to same-rail (0,0)");

    auto strict = StrictRailPolicy(RebalanceMode::kSticky);
    CHECK_TRUE((strict.select_path(r0_down, PathId{0, 0}, 1) == PathId{1, 1}),
               "StrictRail R0 down -> (1,1)");
    CHECK_TRUE(!strict.select_path(cross_only, PathId{0, 0}, 1).valid(),
               "StrictRail cross-fault must reject cross-rail and fall back to TCP");

    auto spread = HashSpreadPolicy(true, RebalanceMode::kSticky);
    bool saw0 = false;
    bool saw1 = false;
    for (uint64_t k = 1; k <= 32; ++k) {
        PathId p = spread.select_path(all_up, PathId{}, k);
        if (p == PathId{0, 0}) saw0 = true;
        if (p == PathId{1, 1}) saw1 = true;
    }
    CHECK_TRUE(saw0 && saw1, "HashSpread distributes flows across both rails");

    std::cout << "[PASS] TestRoutingPoliciesAndStickyRebalance" << std::endl;
}

void TestTcpOnlyNodeSymmetricRma() {
    NodeConfig c1{};
    c1.node_id = 1;
    c1.tcp_binds.push_back({0, "", "127.0.0.1", 0});
    NodeConfig c2{};
    c2.node_id = 2;
    c2.tcp_binds.push_back({0, "", "127.0.0.1", 0});

    std::unique_ptr<Node> n1, n2;
    CHECK_OK(Node::Create(c1, &n1), "Create n1");
    CHECK_OK(Node::Create(c2, &n2), "Create n2");

    alignas(64) uint64_t buf1[64]{};
    alignas(64) uint64_t buf2[64]{};
    MemRegion mr1{}, mr2{};
    CHECK_OK(n1->RegisterMemory(buf1, sizeof(buf1), &mr1, 1), "Reg mr1");
    CHECK_OK(n2->RegisterMemory(buf2, sizeof(buf2), &mr2, 1), "Reg mr2");

    CHECK_OK(n2->Start(), "Start n2");
    CHECK_OK(n1->Start(), "Start n1");

    NodeId pid = 0;
    CHECK_OK(n1->ConnectPeer("127.0.0.1", n2->ControlBoundPorts()[0], &pid), "ConnectPeer");
    CHECK_TRUE(pid == 2, "Connected to node 2");

    std::shared_ptr<LogicalQueue> q1;
    CHECK_OK(n1->OpenQueue(2, &q1, 100), "OpenQueue");
    CHECK_TRUE(q1->CurrentTier() == TransportTier::kTcp, "TCP-only node uses kTcp tier");

    uint64_t v = 0xAABBCCDDEEFF0011ull;
    CHECK_OK(q1->Write(&v, 0, sizeof(v), OpSemantics::kExactlyOnce, 1), "TCP Write");
    uint64_t rd = 0;
    CHECK_OK(q1->Read(&rd, 0, sizeof(rd), 1), "TCP Read");
    CHECK_TRUE(rd == v && buf2[0] == v, "TCP Read/Write match");

    uint64_t old = 0;
    CHECK_OK(q1->CompareAndSwap(&old, 0, v, 100, 1), "TCP CAS");
    CHECK_TRUE(old == v && buf2[0] == 100, "TCP CAS result");

    CHECK_OK(q1->FetchAndAdd(&old, 0, 23, 1), "TCP FAA");
    CHECK_TRUE(old == 100 && buf2[0] == 123, "TCP FAA result");

    n1->Stop();
    n2->Stop();
    std::cout << "[PASS] TestTcpOnlyNodeSymmetricRma" << std::endl;
}

void TestZqpCompatJsonAndPointerRma() {
    NodeConfig parsed{};
    CHECK_OK(LoadNodeConfigFromZqpJson("/users/X1aoyang/Varuna/tests/eval/config/node0.json", &parsed),
             "LoadNodeConfigFromZqpJson(node0.json)");
    CHECK_TRUE(parsed.node_id == 0 && parsed.nics.size() == 2, "Parsed 2 NICs from node0.json");
    CHECK_TRUE(parsed.nics[0].mlx_name == "mlx5_2" && parsed.nics[0].ip == "10.10.1.1" &&
                   parsed.nics[1].mlx_name == "mlx5_3" && parsed.nics[1].ip == "10.10.1.2",
               "Parsed NIC names and experimental IPs");

    // Verify ZqpCompatQueue virtual-pointer RMA + stale lkey/rkey immunity + async wr_ids.
    NodeConfig c1{}, c2{};
    c1.node_id = 10;
    c1.tcp_binds.push_back({0, "", "127.0.0.1", 0});
    c2.node_id = 20;
    c2.tcp_binds.push_back({0, "", "127.0.0.1", 0});

    std::unique_ptr<Node> n1, n2;
    CHECK_OK(Node::Create(c1, &n1), "Create n1");
    CHECK_OK(Node::Create(c2, &n2), "Create n2");

    alignas(64) uint64_t remote_mem[128]{};
    MemRegion mr2{};
    CHECK_OK(n2->RegisterMemory(remote_mem, sizeof(remote_mem), &mr2, 7), "Reg mr2");
    CHECK_OK(n2->Start(), "Start n2");
    CHECK_OK(n1->Start(), "Start n1");

    NodeId pid = 0;
    CHECK_OK(n1->ConnectPeer("127.0.0.1", n2->ControlBoundPorts()[0], &pid), "ConnectPeer");

    std::shared_ptr<LogicalQueue> q;
    CHECK_OK(n1->OpenQueue(pid, &q, 77), "OpenQueue");
    ZqpCompatQueue zq(n1.get(), q);

    uint64_t base_addr = 0;
    uint32_t dummy_rkey = 0;
    zqp_compat::zQP_RPC_GetAddr(&zq, &base_addr, &dummy_rkey);
    CHECK_TRUE(base_addr == reinterpret_cast<uint64_t>(remote_mem), "zQP_RPC_GetAddr base match");

    // Deliberately pass stale/garbage lkey=0xDEAD, rkey=0xBEEF!
    uint64_t wval = 42;
    CHECK_TRUE(zqp_compat::z_write(&zq, &wval, 0xDEAD, sizeof(wval),
                                   reinterpret_cast<void*>(base_addr + 16), 0xBEEF) == 0,
               "z_write via raw pointer");

    uint64_t cas_buf = 42;  // expected = 42
    CHECK_TRUE(zqp_compat::z_CAS(&zq, &cas_buf, 0xDEAD, 99,
                                 reinterpret_cast<void*>(base_addr + 16), 0xBEEF) == 0,
               "z_CAS via raw pointer");
    CHECK_TRUE(cas_buf == 42 && remote_mem[2] == 99, "z_CAS old_val & remote update");

    std::vector<uint64_t> wr_ids;
    uint64_t async_val = 777;
    CHECK_TRUE(zqp_compat::z_write_async(&zq, &async_val, 0, sizeof(async_val),
                                         reinterpret_cast<void*>(base_addr + 32), 0, &wr_ids) == 0,
               "z_write_async");
    async_val = 0;  // Overwrite caller buffer immediately to test coroutine safety!
    CHECK_TRUE(zqp_compat::z_poll_completion(&zq, &wr_ids) == 0, "z_poll_completion");
    uint64_t rback = 0;
    CHECK_TRUE(zqp_compat::z_read(&zq, &rback, 0, sizeof(rback),
                                  reinterpret_cast<void*>(base_addr + 32), 0) == 0,
               "z_read");
    CHECK_TRUE(rback == 777, "Coroutine payload copy preserved 777");

    // Stress bounded CompatAsyncExecutor with 128 queued async writes + CAS + reads.
    std::vector<uint64_t> burst_wrs;
    for (uint64_t i = 0; i < 64; ++i) {
        uint64_t v = 5000 + i;
        CHECK_TRUE(zqp_compat::z_write_async(
                       &zq, &v, 0, sizeof(v),
                       reinterpret_cast<void*>(base_addr + (16 + i) * sizeof(uint64_t)), 0,
                       &burst_wrs) == 0,
                   "burst z_write_async");
    }
    CHECK_TRUE(zqp_compat::z_poll_completion(&zq, &burst_wrs) == 0, "burst write poll");

    std::vector<uint64_t> cas_locals(64, 0);
    for (uint64_t i = 0; i < 64; ++i) {
        cas_locals[i] = 5000 + i;
        CHECK_TRUE(zqp_compat::z_CAS_async(
                       &zq, &cas_locals[i], 0, 9000 + i,
                       reinterpret_cast<void*>(base_addr + (16 + i) * sizeof(uint64_t)), 0,
                       &burst_wrs) == 0,
                   "burst z_CAS_async");
    }
    CHECK_TRUE(zqp_compat::z_poll_completion(&zq, &burst_wrs) == 0, "burst CAS poll");
    for (uint64_t i = 0; i < 64; ++i) {
        CHECK_TRUE(cas_locals[i] == 5000 + i && remote_mem[16 + i] == 9000 + i,
                   "burst z_CAS_async verified");
    }

    n1->Stop();
    n2->Stop();
    std::cout << "[PASS] TestZqpCompatJsonAndPointerRma" << std::endl;
}

void TestPostSendChainMicroOpcodes() {
    NodeConfig c1{}, c2{};
    c1.node_id = 30;
    c1.tcp_binds.push_back({0, "", "127.0.0.1", 0});
    c2.node_id = 40;
    c2.tcp_binds.push_back({0, "", "127.0.0.1", 0});

    std::unique_ptr<Node> n1, n2;
    CHECK_OK(Node::Create(c1, &n1), "Create n1 (chain)");
    CHECK_OK(Node::Create(c2, &n2), "Create n2 (chain)");

    std::vector<uint8_t> local_buf(32768, 0);
    std::vector<uint8_t> remote_buf(32768, 0);
    for (size_t i = 0; i < 8192; ++i) {
        local_buf[4096 + i] = static_cast<uint8_t>((i * 7 + 3) & 0xFF);
        remote_buf[16384 + i] = static_cast<uint8_t>((i * 11 + 5) & 0xFF);
    }

    MemRegion mr1{}, mr2{};
    CHECK_OK(n1->RegisterMemory(local_buf.data(), local_buf.size(), &mr1, 1), "Reg local chain");
    CHECK_OK(n2->RegisterMemory(remote_buf.data(), remote_buf.size(), &mr2, 1), "Reg remote chain");
    CHECK_OK(n2->Start(), "Start n2 (chain)");
    CHECK_OK(n1->Start(), "Start n1 (chain)");

    NodeId pid = 0;
    CHECK_OK(n1->ConnectPeer("127.0.0.1", n2->ControlBoundPorts()[0], &pid), "ConnectPeer chain");
    std::shared_ptr<LogicalQueue> q;
    CHECK_OK(n1->OpenQueue(pid, &q, 88), "OpenQueue chain");

    const uintptr_t lbase = reinterpret_cast<uintptr_t>(local_buf.data());
    const uintptr_t rbase = reinterpret_cast<uintptr_t>(remote_buf.data());

    // 1. FAA via PostSendChain + PollTillCompletion
    for (uint64_t step = 0; step < 5; ++step) {
        ibv_sge sge{};
        sge.addr = lbase;
        sge.length = 8;
        ibv_send_wr wr{};
        wr.wr_id = 10 + step;
        wr.sg_list = &sge;
        wr.num_sge = 1;
        wr.opcode = IBV_WR_ATOMIC_FETCH_AND_ADD;
        wr.send_flags = IBV_SEND_SIGNALED;
        wr.wr.atomic.remote_addr = rbase + 64;
        wr.wr.atomic.compare_add = 3;
        ibv_send_wr* bad = nullptr;
        CHECK_OK(q->PostSendChain(&wr, &bad), "PostSendChain FAA");
        ibv_wc wc{};
        CHECK_OK(q->PollTillCompletion(&wc), "PollTillCompletion FAA");
        uint64_t prev = 0;
        std::memcpy(&prev, local_buf.data(), sizeof(prev));
        CHECK_TRUE(prev == step * 3, "FAA previous value");
    }
    uint64_t rfaa = 0;
    std::memcpy(&rfaa, remote_buf.data() + 64, sizeof(rfaa));
    CHECK_TRUE(rfaa == 15, "FAA final remote value == 15");

    // 2. Non-unique CAS(0 -> 0) + 3 READs (transaction pattern)
    ibv_sge txn_sges[4]{};
    ibv_send_wr txn_wrs[4]{};
    txn_sges[0].addr = lbase + 128;
    txn_sges[0].length = 8;
    txn_wrs[0].sg_list = &txn_sges[0];
    txn_wrs[0].num_sge = 1;
    txn_wrs[0].opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
    txn_wrs[0].wr.atomic.remote_addr = rbase + 128;
    txn_wrs[0].wr.atomic.compare_add = 0;
    txn_wrs[0].wr.atomic.swap = 0;
    txn_wrs[0].next = &txn_wrs[1];
    for (int i = 1; i < 4; ++i) {
        txn_sges[i].addr = lbase + 256 + i * 64;
        txn_sges[i].length = 64;
        txn_wrs[i].sg_list = &txn_sges[i];
        txn_wrs[i].num_sge = 1;
        txn_wrs[i].opcode = IBV_WR_RDMA_READ;
        txn_wrs[i].wr.rdma.remote_addr = rbase + 16384 + i * 64;
        txn_wrs[i].next = (i + 1 < 4) ? &txn_wrs[i + 1] : nullptr;
        txn_wrs[i].send_flags = (i + 1 == 4) ? IBV_SEND_SIGNALED : 0;
        txn_wrs[i].wr_id = 99;
    }
    ibv_send_wr* bad = nullptr;
    CHECK_OK(q->PostSendChain(txn_wrs, &bad), "PostSendChain transaction");
    ibv_wc wc{};
    CHECK_OK(q->PollTillCompletion(&wc), "PollTillCompletion transaction");
    for (int i = 1; i < 4; ++i) {
        CHECK_TRUE(std::memcmp(local_buf.data() + 256 + i * 64,
                               remote_buf.data() + 16384 + i * 64, 64) == 0,
                   "Transaction read slice matches");
    }

    // 3. Large (> 1 KiB) zero-copy WRITE (8192B)
    ibv_sge wsge{};
    wsge.addr = lbase + 4096;
    wsge.length = 8192;
    ibv_send_wr wwr{};
    wwr.wr_id = 105;
    wwr.sg_list = &wsge;
    wwr.num_sge = 1;
    wwr.opcode = IBV_WR_RDMA_WRITE;
    wwr.send_flags = IBV_SEND_SIGNALED;
    wwr.wr.rdma.remote_addr = rbase + 4096;
    CHECK_OK(q->PostSendChain(&wwr, &bad), "PostSendChain 8KiB WRITE");
    CHECK_OK(q->PollTillCompletion(&wc), "PollTillCompletion 8KiB WRITE");
    CHECK_TRUE(std::memcmp(local_buf.data() + 4096, remote_buf.data() + 4096, 8192) == 0,
               "8KiB zero-copy WRITE verified");

    n1->Stop();
    n2->Stop();
    std::cout << "[PASS] TestPostSendChainMicroOpcodes" << std::endl;
}

void TestCrossTierAtomicIsolation() {
    // Prefer real experimental RoCEv2 loopback on mlx5_2 (10.10.1.1) so RNIC IBV_ATOMIC_HCA
    // PCIe atomics contend directly against host CPU LOCK XADD / LOCK CMPXCHG!
    NodeConfig c1{}, c2{};
    c1.node_id = 51;
    c2.node_id = 52;

    LocalNicConfig rnic{};
    rnic.nic_id = 0;
    rnic.rail_id = 0;
    rnic.mlx_name = "mlx5_2";
    rnic.eth_name = "ens1f0";
    rnic.ip = "10.10.1.1";
    rnic.port_num = 1;
    rnic.ctrl_port = 0;
    rnic.require_ipv4_gid = true;

    std::unique_ptr<Node> n1, n2;
    c1.nics.push_back(rnic);
    c2.nics.push_back(rnic);
    bool real_rdma = Node::Create(c1, &n1).ok() && Node::Create(c2, &n2).ok();
    std::string bind_ip = "10.10.1.1";
    if (!real_rdma) {
        n1.reset();
        n2.reset();
        c1.nics.clear();
        c2.nics.clear();
        c1.tcp_binds.push_back({0, "", "127.0.0.1", 0});
        c2.tcp_binds.push_back({0, "", "127.0.0.1", 0});
        bind_ip = "127.0.0.1";
        CHECK_OK(Node::Create(c1, &n1), "Create n1 fallback");
        CHECK_OK(Node::Create(c2, &n2), "Create n2 fallback");
    }

    alignas(64) std::vector<uint64_t> local_words(64, 0);
    alignas(64) std::vector<uint64_t> remote_words(64, 0);
    MemRegion mr1{}, mr2{};
    CHECK_OK(n1->RegisterMemory(local_words.data(), local_words.size() * sizeof(uint64_t), &mr1, 1),
             "Reg local cross-tier");
    CHECK_OK(n2->RegisterMemory(remote_words.data(), remote_words.size() * sizeof(uint64_t), &mr2, 1),
             "Reg remote cross-tier");
    CHECK_OK(n2->Start(), "Start n2 cross-tier");
    CHECK_OK(n1->Start(), "Start n1 cross-tier");

    NodeId pid = 0;
    CHECK_OK(n1->ConnectPeer(bind_ip, n2->ControlBoundPorts()[0], &pid), "ConnectPeer cross-tier");

    std::shared_ptr<LogicalQueue> q_rdma, q_tcp;
    CHECK_OK(n1->OpenQueue(pid, &q_rdma, 201), "OpenQueue q_rdma");
    CHECK_OK(n1->OpenQueue(pid, &q_tcp, 202), "OpenQueue q_tcp");
    if (real_rdma) {
        CHECK_TRUE(q_rdma->CurrentTier() == TransportTier::kRdmaRc, "q_rdma on RDMA_RC");
    }
    CHECK_OK(q_tcp->SetTransportPolicy(TransportPolicy::kForceTcp), "Force q_tcp onto TCP");
    CHECK_TRUE(q_tcp->CurrentTier() == TransportTier::kTcp, "q_tcp on TCP");

    constexpr int kIters = 400;
    std::vector<std::atomic<int>> seen(kIters * 2);
    for (auto& s : seen) s.store(0);

    const uintptr_t lbase = reinterpret_cast<uintptr_t>(local_words.data());
    const uintptr_t rbase = reinterpret_cast<uintptr_t>(remote_words.data());

    std::thread t_rdma([&]() {
        for (int i = 0; i < kIters; ++i) {
            uint64_t old_v = 0;
            if ((i & 1) == 0) {
                OpDesc op{};
                op.op = OpType::kFaa;
                op.semantics = OpSemantics::kIdempotent;
                op.region_id = 1;
                op.remote_offset = 0;
                op.length = 8;
                op.local_buf = &local_words[0];
                op.swap_or_add = 1;
                CHECK_OK(q_rdma->Execute(op, &old_v), "q_rdma Execute FAA");
            } else {
                ibv_sge sge{lbase + 8, 8, 0};
                ibv_send_wr wr{};
                wr.wr_id = static_cast<uint64_t>(i + 1);
                wr.sg_list = &sge;
                wr.num_sge = 1;
                wr.opcode = IBV_WR_ATOMIC_FETCH_AND_ADD;
                wr.send_flags = IBV_SEND_SIGNALED;
                wr.wr.atomic.remote_addr = rbase;
                wr.wr.atomic.compare_add = 1;
                ibv_send_wr* bad = nullptr;
                CHECK_OK(q_rdma->PostSendChain(&wr, &bad), "q_rdma PostSendChain FAA");
                ibv_wc wc{};
                CHECK_OK(q_rdma->PollTillCompletion(&wc), "q_rdma PollTillCompletion FAA");
                old_v = local_words[1];
            }
            CHECK_TRUE(old_v < static_cast<uint64_t>(kIters * 2), "RDMA FAA old_v in range");
            seen[old_v].fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::thread t_tcp([&]() {
        for (int i = 0; i < kIters; ++i) {
            uint64_t old_v = 0;
            CHECK_OK(q_tcp->FetchAndAdd(&old_v, 0, 1, 1), "q_tcp TCP FAA");
            CHECK_TRUE(old_v < static_cast<uint64_t>(kIters * 2), "TCP FAA old_v in range");
            seen[old_v].fetch_add(1, std::memory_order_relaxed);
        }
    });

    t_rdma.join();
    t_tcp.join();

    CHECK_TRUE(remote_words[0] == static_cast<uint64_t>(kIters * 2),
               "Cross-tier FAA final counter == 2 * kIters (zero lost updates)");
    for (int i = 0; i < kIters * 2; ++i) {
        CHECK_TRUE(seen[i].load() == 1, "Every FAA ticket [0..2*kIters-1] observed exactly once");
    }

    // Verify clean return to zero-lock RDMA mode when TCP policy is cleared!
    CHECK_OK(q_tcp->SetTransportPolicy(TransportPolicy::kAuto), "Restore q_tcp kAuto");
    if (real_rdma) {
        CHECK_TRUE(q_tcp->CurrentTier() == TransportTier::kRdmaRc, "q_tcp restored to RDMA_RC");
    }

    n1->Stop();
    n2->Stop();
    std::cout << "[PASS] TestCrossTierAtomicIsolation (real_rdma=" << real_rdma << ")"
              << std::endl;
}

void TestZqpCompatAndCrossTierCasFaa() {
    NodeConfig c1{}, c2{};
    c1.node_id = 61;
    c2.node_id = 62;

    LocalNicConfig rnic{};
    rnic.nic_id = 0;
    rnic.rail_id = 0;
    rnic.mlx_name = "mlx5_2";
    rnic.eth_name = "ens1f0";
    rnic.ip = "10.10.1.1";
    rnic.port_num = 1;
    rnic.ctrl_port = 0;
    rnic.require_ipv4_gid = true;

    std::unique_ptr<Node> n1, n2;
    c1.nics.push_back(rnic);
    c2.nics.push_back(rnic);
    bool real_rdma = Node::Create(c1, &n1).ok() && Node::Create(c2, &n2).ok();
    std::string bind_ip = "10.10.1.1";
    if (!real_rdma) {
        n1.reset();
        n2.reset();
        c1.nics.clear();
        c2.nics.clear();
        c1.tcp_binds.push_back({0, "", "127.0.0.1", 0});
        c2.tcp_binds.push_back({0, "", "127.0.0.1", 0});
        bind_ip = "127.0.0.1";
        CHECK_OK(Node::Create(c1, &n1), "Create n1 cas-faa fallback");
        CHECK_OK(Node::Create(c2, &n2), "Create n2 cas-faa fallback");
    }

    alignas(64) std::vector<uint64_t> local_words(64, 0);
    alignas(64) std::vector<uint64_t> remote_words(64, 0);
    MemRegion mr1{}, mr2{};
    CHECK_OK(n1->RegisterMemory(local_words.data(), local_words.size() * sizeof(uint64_t), &mr1, 1),
             "Reg local cas-faa");
    CHECK_OK(n2->RegisterMemory(remote_words.data(), remote_words.size() * sizeof(uint64_t), &mr2, 1),
             "Reg remote cas-faa");
    CHECK_OK(n2->Start(), "Start n2 cas-faa");
    CHECK_OK(n1->Start(), "Start n1 cas-faa");

    NodeId pid = 0;
    CHECK_OK(n1->ConnectPeer(bind_ip, n2->ControlBoundPorts()[0], &pid), "ConnectPeer cas-faa");

    std::shared_ptr<LogicalQueue> q_rdma, q_tcp;
    CHECK_OK(n1->OpenQueue(pid, &q_rdma, 261), "OpenQueue q_rdma cas-faa");
    CHECK_OK(n1->OpenQueue(pid, &q_tcp, 262), "OpenQueue q_tcp cas-faa");

    ZqpCompatQueue zq(n1.get(), q_rdma);
    const uintptr_t lbase = reinterpret_cast<uintptr_t>(local_words.data());
    const uintptr_t rbase = reinterpret_cast<uintptr_t>(remote_words.data());
    void* lptr0 = &local_words[0];
    void* lptr1 = &local_words[1];
    void* rptr1 = &remote_words[1];

    // 1. Verify z_FAA_blind, z_FAA_cas, z_FAA(mode), z_FAA_async, and PostSendChain SetFaaMode.
    CHECK_TRUE(zqp_compat::z_FAA_blind(&zq, lptr0, 0, 5, rptr1, 0) == 0, "z_FAA_blind");
    CHECK_TRUE(local_words[0] == 0 && remote_words[1] == 5, "z_FAA_blind result");

    CHECK_TRUE(zqp_compat::z_FAA_cas(&zq, lptr0, 0, 7, rptr1, 0) == 0, "z_FAA_cas");
    CHECK_TRUE(local_words[0] == 5 && remote_words[1] == 12, "z_FAA_cas result");

    CHECK_TRUE(zqp_compat::z_FAA(&zq, lptr0, 0, 3, rptr1, 0, FaaMode::kBlindRetransmit) == 0,
               "z_FAA(kBlindRetransmit)");
    CHECK_TRUE(local_words[0] == 12 && remote_words[1] == 15, "z_FAA(kBlindRetransmit) result");

    CHECK_TRUE(zqp_compat::z_FAA(&zq, lptr0, 0, 10, rptr1, 0, FaaMode::kCasExactlyOnce) == 0,
               "z_FAA(kCasExactlyOnce)");
    CHECK_TRUE(local_words[0] == 15 && remote_words[1] == 25, "z_FAA(kCasExactlyOnce) result");

    std::vector<uint64_t> wr_ids;
    CHECK_TRUE(zqp_compat::z_FAA_async(&zq, lptr1, 0, 4, rptr1, 0, &wr_ids,
                                       FaaMode::kCasExactlyOnce) == 0,
               "z_FAA_async(kCasExactlyOnce)");
    CHECK_TRUE(zqp_compat::z_poll_completion(&zq, &wr_ids) == 0, "z_poll_completion(CAS)");
    CHECK_TRUE(local_words[1] == 25 && remote_words[1] == 29, "z_FAA_async(CAS) result");

    CHECK_TRUE(zqp_compat::z_FAA_async(&zq, lptr1, 0, 6, rptr1, 0, &wr_ids,
                                       FaaMode::kBlindRetransmit) == 0,
               "z_FAA_async(kBlindRetransmit)");
    CHECK_TRUE(zqp_compat::z_poll_completion(&zq, &wr_ids) == 0, "z_poll_completion(Blind)");
    CHECK_TRUE(local_words[1] == 29 && remote_words[1] == 35, "z_FAA_async(Blind) result");

    // Verify PostSendChain(IBV_WR_ATOMIC_FETCH_AND_ADD) with SetFaaMode(kCasExactlyOnce) vs Blind!
    zq.SetFaaMode(FaaMode::kCasExactlyOnce);
    CHECK_TRUE(zq.GetFaaMode() == FaaMode::kCasExactlyOnce, "GetFaaMode == kCasExactlyOnce");
    {
        ibv_sge sge{lbase + 8, 8, 0};
        ibv_send_wr wr{};
        wr.wr_id = 777;
        wr.sg_list = &sge;
        wr.num_sge = 1;
        wr.opcode = IBV_WR_ATOMIC_FETCH_AND_ADD;
        wr.send_flags = IBV_SEND_SIGNALED;
        wr.wr.atomic.remote_addr = rbase + 8;
        wr.wr.atomic.compare_add = 15;
        ibv_send_wr* bad = nullptr;
        CHECK_OK(q_rdma->PostSendChain(&wr, &bad), "PostSendChain FAA(kCasExactlyOnce)");
        ibv_wc wc{};
        CHECK_OK(q_rdma->PollTillCompletion(&wc), "PollTillCompletion PostSendChain FAA(CAS)");
        CHECK_TRUE(wc.wr_id == 777 && local_words[1] == 35 && remote_words[1] == 50,
                   "PostSendChain FAA(kCasExactlyOnce) result");
    }
    zq.SetFaaMode(FaaMode::kBlindRetransmit);

    // 2. Cross-tier contention: One-sided RDMA `FetchAndAddCas` (`kCasExactlyOnce`) contending
    //    simultaneously against two-sided TCP `FetchAndAdd` on `remote_words[0]`!
    CHECK_OK(q_tcp->SetTransportPolicy(TransportPolicy::kForceTcp), "Force q_tcp onto TCP");
    constexpr int kCasFaaIters = 250;
    std::vector<std::atomic<int>> seen(kCasFaaIters * 2);
    for (auto& s : seen) s.store(0);

    std::thread t_rdma([&]() {
        for (int i = 0; i < kCasFaaIters; ++i) {
            uint64_t old_v = 0;
            CHECK_OK(q_rdma->FetchAndAddCas(&old_v, 0, 1, 1), "q_rdma FetchAndAddCas");
            CHECK_TRUE(!IsCasUid(old_v) && old_v < static_cast<uint64_t>(kCasFaaIters * 2),
                       "RDMA CAS-FAA old_v valid");
            seen[old_v].fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::thread t_tcp([&]() {
        for (int i = 0; i < kCasFaaIters; ++i) {
            uint64_t old_v = 0;
            CHECK_OK(q_tcp->FetchAndAdd(&old_v, 0, 1, 1), "q_tcp FetchAndAdd");
            CHECK_TRUE(!IsCasUid(old_v) && old_v < static_cast<uint64_t>(kCasFaaIters * 2),
                       "TCP FAA old_v valid");
            seen[old_v].fetch_add(1, std::memory_order_relaxed);
        }
    });

    t_rdma.join();
    t_tcp.join();

    CHECK_TRUE(remote_words[0] == static_cast<uint64_t>(kCasFaaIters * 2),
               "Cross-tier CAS-FAA + TCP FAA final counter == 2 * kCasFaaIters");
    for (int i = 0; i < kCasFaaIters * 2; ++i) {
        CHECK_TRUE(seen[i].load() == 1,
                   "Every ticket [0..2*kCasFaaIters-1] observed exactly once");
    }

    n1->Stop();
    n2->Stop();
    std::cout << "[PASS] TestZqpCompatAndCrossTierCasFaa (real_rdma=" << real_rdma << ")"
              << std::endl;
}

void TestMultiNodeCrossTierLoopbackAndUnlockCasSafety() {
    // 3-node topology:
    //   - Node 81 (Responder): owns target memory region on RDMA NIC mlx5_2 + loopback TCP.
    //   - Node 82 (RDMA Initiator): issues 1-sided RDMA CAS & FAA to Node 81 on mlx5_2.
    //   - Node 83 (Pure-TCP Initiator, 0 RDMA NICs): issues kTcpRmaCas & kTcpRmaFaa to Node 81.
    // Verifies that Node 81's HCA Loopback Atomic Engine serializes Node 83's TCP atomics inside
    // mlx5_2's IBV_ATOMIC_HCA unit with zero lost updates across independent PeerSessions, AND
    // verifies PostSendChain unlock CAS(holder -> 0) / SetCasFastPath(false) safety.
    NodeConfig c_srv{}, c_rdma{}, c_tcp{};
    c_srv.node_id = 81;
    c_rdma.node_id = 82;
    c_tcp.node_id = 83;

    LocalNicConfig rnic{};
    rnic.nic_id = 0;
    rnic.rail_id = 0;
    rnic.mlx_name = "mlx5_2";
    rnic.eth_name = "ens1f0";
    rnic.ip = "10.10.1.1";
    rnic.port_num = 1;
    rnic.ctrl_port = 0;
    rnic.require_ipv4_gid = true;

    c_srv.nics.push_back(rnic);
    c_srv.tcp_binds.push_back({0xFFFFu, "", "127.0.0.1", 0});
    c_rdma.nics.push_back(rnic);
    c_rdma.tcp_binds.push_back({0xFFFFu, "", "127.0.0.1", 0});
    c_tcp.tcp_binds.push_back({0, "", "127.0.0.1", 0});

    std::unique_ptr<Node> n_srv, n_rdma, n_tcp;
    bool real_rdma = Node::Create(c_srv, &n_srv).ok() && Node::Create(c_rdma, &n_rdma).ok();
    if (!real_rdma) {
        n_srv.reset();
        n_rdma.reset();
        c_srv.nics.clear();
        c_rdma.nics.clear();
        CHECK_OK(Node::Create(c_srv, &n_srv), "Create n_srv fallback");
        CHECK_OK(Node::Create(c_rdma, &n_rdma), "Create n_rdma fallback");
    }
    CHECK_OK(Node::Create(c_tcp, &n_tcp), "Create n_tcp");

    alignas(64) std::vector<uint64_t> srv_words(64, 0);
    alignas(64) std::vector<uint64_t> cli_words(64, 0);
    MemRegion mr_srv{}, mr_rdma{}, mr_tcp{};
    CHECK_OK(n_srv->RegisterMemory(srv_words.data(), srv_words.size() * sizeof(uint64_t),
                                   &mr_srv, 1),
             "Reg srv_words");
    CHECK_OK(n_rdma->RegisterMemory(cli_words.data(), cli_words.size() * sizeof(uint64_t),
                                    &mr_rdma, 1),
             "Reg rdma cli_words");
    CHECK_OK(n_tcp->RegisterMemory(cli_words.data(), cli_words.size() * sizeof(uint64_t),
                                   &mr_tcp, 1),
             "Reg tcp cli_words");

    CHECK_OK(n_srv->Start(), "Start n_srv");
    CHECK_OK(n_rdma->Start(), "Start n_rdma");
    CHECK_OK(n_tcp->Start(), "Start n_tcp");

    const uint16_t srv_loop_port = n_srv->ControlBoundPorts().back();
    NodeId pid_from_rdma = 0;
    NodeId pid_from_tcp = 0;
    CHECK_OK(n_rdma->ConnectPeer("127.0.0.1", srv_loop_port, &pid_from_rdma),
             "n_rdma ConnectPeer n_srv");
    CHECK_OK(n_tcp->ConnectPeer("127.0.0.1", srv_loop_port, &pid_from_tcp),
             "n_tcp ConnectPeer n_srv");

    std::shared_ptr<LogicalQueue> q_rdma, q_tcp;
    CHECK_OK(n_rdma->OpenQueue(pid_from_rdma, &q_rdma, 801), "OpenQueue q_rdma");
    CHECK_OK(n_tcp->OpenQueue(pid_from_tcp, &q_tcp, 802), "OpenQueue q_tcp");
    if (real_rdma) {
        CHECK_TRUE(q_rdma->CurrentTier() == TransportTier::kRdmaRc, "q_rdma on RDMA_RC");
    }
    CHECK_TRUE(q_tcp->CurrentTier() == TransportTier::kTcp, "q_tcp on TCP");

    // 1. Multi-node cross-domain FAA contention on srv_words[0] (1-sided RDMA vs pure-TCP peer).
    constexpr int kIters = 300;
    std::vector<std::atomic<int>> faa_seen(kIters * 2);
    for (auto& s : faa_seen) s.store(0);

    std::thread t1([&]() {
        for (int i = 0; i < kIters; ++i) {
            uint64_t old_v = 0;
            CHECK_OK(q_rdma->FetchAndAddBlind(&old_v, 0, 1, 1), "Multi-node RDMA FAA");
            CHECK_TRUE(old_v < static_cast<uint64_t>(kIters * 2), "RDMA FAA ticket in range");
            faa_seen[old_v].fetch_add(1, std::memory_order_relaxed);
        }
    });
    std::thread t2([&]() {
        for (int i = 0; i < kIters; ++i) {
            uint64_t old_v = 0;
            CHECK_OK(q_tcp->FetchAndAdd(&old_v, 0, 1, 1), "Multi-node TCP FAA");
            CHECK_TRUE(old_v < static_cast<uint64_t>(kIters * 2), "TCP FAA ticket in range");
            faa_seen[old_v].fetch_add(1, std::memory_order_relaxed);
        }
    });
    t1.join();
    t2.join();

    CHECK_TRUE(srv_words[0] == static_cast<uint64_t>(kIters * 2),
               "3-node RDMA + TCP FAA final counter == 2 * kIters");
    for (int i = 0; i < kIters * 2; ++i) {
        CHECK_TRUE(faa_seen[i].load() == 1,
                   "3-node RDMA + TCP FAA ticket observed exactly once");
    }

    // 2. Multi-node cross-domain CAS spin-increment on srv_words[1].
    std::thread tc1([&]() {
        for (int i = 0; i < 150; ++i) {
            uint64_t exp = 0;
            while (true) {
                uint64_t old_v = 0;
                CHECK_OK(q_rdma->CompareAndSwap(&old_v, 8, exp, exp + 1, 1), "Multi-node RDMA CAS");
                if (old_v == exp) break;
                exp = old_v;
            }
        }
    });
    std::thread tc2([&]() {
        for (int i = 0; i < 150; ++i) {
            uint64_t exp = 0;
            while (true) {
                uint64_t old_v = 0;
                CHECK_OK(q_tcp->CompareAndSwap(&old_v, 8, exp, exp + 1, 1), "Multi-node TCP CAS");
                if (old_v == exp) break;
                exp = old_v;
            }
        }
    });
    tc1.join();
    tc2.join();
    CHECK_TRUE(srv_words[1] == 300, "3-node RDMA + TCP CAS final counter == 300");

    // 3. Verify PostSendChain lock acquire CAS(0 -> holder) (1-RTT fast path) followed by
    //    unlock/reset CAS(holder -> 0) (auto-guarded 2-RTT UID-CAS path) and SetCasFastPath(false).
    uint64_t rbase = 0;
    CHECK_TRUE(n_rdma->GetPeerDefaultRegion(pid_from_rdma, &rbase, nullptr), "GetPeerDefaultRegion");
    const uintptr_t lbase = reinterpret_cast<uintptr_t>(cli_words.data());

    for (int mode = 0; mode < 2; ++mode) {
        q_rdma->SetCasFastPath(mode == 0);
        CHECK_TRUE(q_rdma->CasFastPath() == (mode == 0), "CasFastPath getter");
        const uint64_t holder = 0x1000ULL + static_cast<uint64_t>(mode);

        ibv_sge sge_acq{lbase + 16, 8, 0};
        ibv_send_wr wr_acq{};
        wr_acq.wr_id = 901;
        wr_acq.sg_list = &sge_acq;
        wr_acq.num_sge = 1;
        wr_acq.opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
        wr_acq.send_flags = IBV_SEND_SIGNALED;
        wr_acq.wr.atomic.remote_addr = rbase + 16;
        wr_acq.wr.atomic.compare_add = 0;
        wr_acq.wr.atomic.swap = holder;
        ibv_send_wr* bad = nullptr;
        CHECK_OK(q_rdma->PostSendChain(&wr_acq, &bad), "PostSendChain lock acquire CAS");
        ibv_wc wc{};
        CHECK_OK(q_rdma->PollTillCompletion(&wc), "Poll lock acquire CAS");
        CHECK_TRUE(cli_words[2] == 0 && srv_words[2] == holder, "Lock acquire CAS committed");

        ibv_sge sge_rel{lbase + 24, 8, 0};
        ibv_send_wr wr_rel{};
        wr_rel.wr_id = 902;
        wr_rel.sg_list = &sge_rel;
        wr_rel.num_sge = 1;
        wr_rel.opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
        wr_rel.send_flags = IBV_SEND_SIGNALED;
        wr_rel.wr.atomic.remote_addr = rbase + 16;
        wr_rel.wr.atomic.compare_add = holder;
        wr_rel.wr.atomic.swap = 0;  // Unlock/reset -> auto-routed through 2-RTT UID-CAS!
        CHECK_OK(q_rdma->PostSendChain(&wr_rel, &bad), "PostSendChain unlock CAS(holder->0)");
        CHECK_OK(q_rdma->PollTillCompletion(&wc), "Poll unlock CAS");
        CHECK_TRUE(cli_words[3] == holder && srv_words[2] == 0, "Unlock CAS(holder->0) committed");
    }
    q_rdma->SetCasFastPath(true);

    n_rdma->Stop();
    n_tcp->Stop();
    n_srv->Stop();
    std::cout << "[PASS] TestMultiNodeCrossTierLoopbackAndUnlockCasSafety (real_rdma="
              << real_rdma << ")" << std::endl;
}

void TestBatchDualNicLoadBalanceAndImmTsWrap() {
    // 1. Verify 14-bit IMM/CAS timestamp wrap stays strictly inside [1, 0x3FFF] across 16.77M+ seqs.
    for (uint64_t epoch : {0ull, 1ull, 16382ull, 16383ull, 16384ull, 65535ull, 100000ull}) {
        const uint64_t seq = (epoch << 10) | 77ull;
        const uint16_t slot = static_cast<uint16_t>(seq & 1023u);
        const uint16_t ts = static_cast<uint16_t>(((seq >> 10) % 0x3FFFu) + 1u);
        CHECK_TRUE(ts >= 1u && ts <= 0x3FFFu, "14-bit timestamp in [1, 0x3FFF]");
        const uint32_t packed = PackImmTag(ts, slot);
        CHECK_TRUE(UnpackImmTimestamp(packed) == ts, "PackImmTag preserves wrapped ts");
        CHECK_TRUE(UnpackImmSlot(packed) == slot, "PackImmTag preserves slot");
    }

    // 2. Verify OpenQueueBatch dual-NIC path distribution:
    //    - StrictRail balances load 8/8 across both rails via `active_queues` tracking
    //    - PreferSameRail uses deterministic primary rail (0,0) (16/0)
    //    - HashSpread hashes across both rails (both > 0)
    auto check_policy = [](const char* name, RoutingPolicy pol, int expected_mode) {
        NodeConfig c1{}, c2{};
        c1.node_id = 71;
        c2.node_id = 72;
        c1.routing = pol;
        c2.routing = pol;
        c1.nics = {
            {0, 0, "mlx5_2", "ens1f0", "10.10.1.1", 0, 1, true},
            {1, 1, "mlx5_3", "ens1f1", "10.10.1.2", 0, 1, true},
        };
        c2.nics = c1.nics;

        std::unique_ptr<Node> n1, n2;
        if (!Node::Create(c1, &n1).ok() || !Node::Create(c2, &n2).ok()) {
            return false;
        }
        CHECK_OK(n2->Start(), "Start n2 dual-nic batch");
        CHECK_OK(n1->Start(), "Start n1 dual-nic batch");
        NodeId pid = 0;
        CHECK_OK(n1->ConnectPeer("10.10.1.1", n2->ControlBoundPorts()[0], &pid),
                 "ConnectPeer dual-nic batch");

        std::vector<std::shared_ptr<LogicalQueue>> qs;
        CHECK_OK(n1->OpenQueueBatch(pid, 16, &qs), "OpenQueueBatch(16) dual-nic");
        size_t on_r0 = 0, on_r1 = 0;
        for (const auto& q : qs) {
            const PathId p = q->CurrentPath();
            if (p.local_nic == 0 && p.remote_nic == 0) ++on_r0;
            if (p.local_nic == 1 && p.remote_nic == 1) ++on_r1;
        }
        if (expected_mode == 0) {
            CHECK_TRUE(on_r0 == 8 && on_r1 == 8,
                       std::string(name) + " OpenQueueBatch(16) splits 8/8 across both rails (got " +
                           std::to_string(on_r0) + "/" + std::to_string(on_r1) + ")");
        } else if (expected_mode == 1) {
            CHECK_TRUE(on_r0 == 16 && on_r1 == 0,
                       std::string(name) + " OpenQueueBatch(16) selects primary rail (0,0) (got " +
                           std::to_string(on_r0) + "/" + std::to_string(on_r1) + ")");
        } else {
            CHECK_TRUE(on_r0 > 0 && on_r1 > 0 && (on_r0 + on_r1 == 16),
                       std::string(name) + " OpenQueueBatch(16) spreads across both rails (got " +
                           std::to_string(on_r0) + "/" + std::to_string(on_r1) + ")");
        }
        n1->Stop();
        n2->Stop();
        return true;
    };

    const bool ran_rdma =
        check_policy("StrictRail", StrictRailPolicy(RebalanceMode::kSticky), 0) &&
        check_policy("PreferSameRail", PreferSameRailPolicy(RebalanceMode::kSticky), 1) &&
        check_policy("HashSpread", HashSpreadPolicy(true, RebalanceMode::kSticky), 2);
    std::cout << "[PASS] TestBatchDualNicLoadBalanceAndImmTsWrap (real_rdma=" << ran_rdma << ")"
              << std::endl;
}

// ==================== Dual-Node Hardware Bilateral Failover Tests ====================

RoutingPolicy ParsePolicy(const std::string& name) {
    if (name == "strict") {
        return StrictRailPolicy(RebalanceMode::kSticky);
    }
    if (name == "spread") {
        return HashSpreadPolicy(true, RebalanceMode::kSticky);
    }
    if (name == "preemptive") {
        return PreferSameRailPolicy(RebalanceMode::kPreemptive);
    }
    return PreferSameRailPolicy(RebalanceMode::kSticky);
}

struct SharedArena {
    alignas(4096) uint8_t raw[65536];
    volatile uint64_t* ctrl_flag() { return reinterpret_cast<volatile uint64_t*>(raw + 0); }
    volatile uint64_t* cas_counter(size_t q_idx = 0) {
        return reinterpret_cast<volatile uint64_t*>(raw + 8 + q_idx * 8);
    }
};

struct TrafficResult {
    uint64_t total_cas_committed = 0;
    uint64_t total_writes_verified = 0;
    uint64_t max_op_gap_us = 0;
};

TrafficResult RunSymmetricWorkload(const std::shared_ptr<LogicalQueue>& q,
                                   uint8_t* local_staging,
                                   uint32_t duration_ms,
                                   NodeId self_id,
                                   size_t slot_group = 0) {
    TrafficResult res{};
    uint64_t expected_cas = 0;
    const uint64_t cas_offset = 8 + slot_group * 8;
    const uint64_t write_base = 4096 + (slot_group % 12) * 4096;
    const uint64_t start_us = SteadyUs();
    const uint64_t end_us = start_us + static_cast<uint64_t>(duration_ms) * 1000ull;

    while (SteadyUs() < end_us) {
        const uint64_t op_t0 = SteadyUs();

        uint64_t old_val = 0;
        CHECK_OK(q->CompareAndSwap(&old_val, cas_offset, expected_cas, expected_cas + 1, 1),
                 "Bilateral CAS failed");
        CHECK_TRUE(old_val == expected_cas,
                   "EXACTLY-ONCE VIOLATION on Node " + std::to_string(self_id) +
                       ": expected CAS old_val=" + std::to_string(expected_cas) +
                       " got=" + std::to_string(old_val));
        ++expected_cas;
        ++res.total_cas_committed;

        const uint64_t pattern = (static_cast<uint64_t>(self_id) << 56) |
                                 (static_cast<uint64_t>(slot_group) << 48) | expected_cas;
        auto* words = reinterpret_cast<uint64_t*>(local_staging);
        for (size_t w = 0; w < 4096 / sizeof(uint64_t); ++w) {
            words[w] = pattern ^ w;
        }
        CHECK_OK(q->Write(local_staging, write_base, 4096, OpSemantics::kExactlyOnce, 1),
                 "Bilateral 4KB Write failed");

        auto* rbuf = local_staging + 4096;
        CHECK_OK(q->Read(rbuf, write_base, 4096, 1), "Bilateral 4KB Read failed");
        CHECK_TRUE(std::memcmp(local_staging, rbuf, 4096) == 0,
                   "4KB Write/Read payload corruption detected!");
        ++res.total_writes_verified;

        const uint64_t gap = SteadyUs() - op_t0;
        if (gap > res.max_op_gap_us) {
            res.max_op_gap_us = gap;
        }
    }
    return res;
}

int RunHwNode(bool is_peer_server,
              NodeId node_id,
              const std::string& policy_name,
              const std::string& ip0,
              uint16_t port0,
              const std::string& ip1,
              uint16_t port1,
              const std::string& seed_ip,
              uint16_t seed_port,
              uint32_t workload_ms,
              bool bidirectional_traffic,
              bool swap_nic_order = false,
              bool single_rdma_dual_tcp = false,
              uint32_t num_queues = 1) {
    NodeConfig cfg{};
    cfg.node_id = node_id;
    if (single_rdma_dual_tcp) {
        // 1 RDMA NIC (ens1f0) + 2 experimental TCP Bond subflows (ens1f0 + ens1f1):
        // isolates RDMA failure on ens1f0 while keeping TCP fallback on experimental ens1f1!
        cfg.nics.push_back({0, 0, "mlx5_2", "ens1f0", ip0, port0, 1, true});
        cfg.tcp_binds.push_back({0, "ens1f0", ip0, port0});
        cfg.tcp_binds.push_back({1, "ens1f1", ip1, port1});
    } else if (swap_nic_order) {
        // Register mlx5_3 as NicId 0 (Rail 1) and mlx5_2 as NicId 1 (Rail 0) so same-rail paths
        // become asymmetric (0 -> 1) and (1 -> 0), testing 2D lkey[i] != rkey[j] translation!
        cfg.nics.push_back({0, 1, "mlx5_3", "ens1f1", ip1, port1, 1, true});
        cfg.nics.push_back({1, 0, "mlx5_2", "ens1f0", ip0, port0, 1, true});
    } else {
        cfg.nics.push_back({0, 0, "mlx5_2", "ens1f0", ip0, port0, 1, true});
        cfg.nics.push_back({1, 1, "mlx5_3", "ens1f1", ip1, port1, 1, true});
    }
    cfg.routing = ParsePolicy(policy_name);
    cfg.health.initial_cooldown_ms = 250;
    cfg.health.probe_interval_ms = 120;
    cfg.health.upgrade_success_threshold = 2;
    cfg.health.op_timeout_ms = 2000;
    cfg.rc_ack_timeout = 12;  // ~16.7 ms * 2 retries
    cfg.nic_poll_ms = 10;

    std::unique_ptr<Node> node;
    CHECK_OK(Node::Create(cfg, &node), "Node::Create");

    auto arena = std::make_unique<SharedArena>();
    std::memset(arena.get(), 0, sizeof(SharedArena));
    MemRegion arena_mr{};
    CHECK_OK(node->RegisterMemory(arena->raw, sizeof(arena->raw), &arena_mr, 1),
             "RegisterMemory(arena)");

    std::vector<uint8_t> staging_pool(num_queues * 8192, 0);
    MemRegion staging_mr{};
    CHECK_OK(node->RegisterMemory(staging_pool.data(), staging_pool.size(), &staging_mr, 2),
             "RegisterMemory(staging)");

    node->SetFailoverCallback([node_id](const FailoverEvent& ev) {
        std::cout << "[EVENT node=" << node_id << "] q=" << ev.queue_id
                  << " epoch=" << ev.path_epoch << " " << TransportTierName(ev.from_tier) << "("
                  << ev.from_path.local_nic << "->" << ev.from_path.remote_nic << ") => "
                  << TransportTierName(ev.to_tier) << "(" << ev.to_path.local_nic << "->"
                  << ev.to_path.remote_nic << ") dur_us=" << ev.duration_us
                  << " reason=" << ev.reason << std::endl;
    });

    std::mutex q_mu;
    std::condition_variable q_cv;
    std::vector<std::shared_ptr<LogicalQueue>> queues(num_queues);
    uint32_t accepted_count = 0;

    node->SetIncomingQueueCallback([&](std::shared_ptr<LogicalQueue> q) {
        std::lock_guard<std::mutex> lk(q_mu);
        if (q->queue_id() >= 100 && q->queue_id() < 100 + num_queues) {
            const size_t idx = static_cast<size_t>(q->queue_id() - 100);
            if (!queues[idx]) {
                queues[idx] = q;
                ++accepted_count;
                q_cv.notify_all();
            }
        }
    });

    CHECK_OK(node->Start(), "Node::Start");

    if (is_peer_server) {
        std::cout << "[NODE " << node_id << "] M2 Peer ready (policy=" << policy_name
                  << " queues=" << num_queues << " swap=" << swap_nic_order
                  << " 1rdma=" << single_rdma_dual_tcp << ")" << std::endl;
        {
            std::unique_lock<std::mutex> lk(q_mu);
            q_cv.wait_for(lk, std::chrono::seconds(15),
                          [&]() { return accepted_count == num_queues; });
        }
        CHECK_TRUE(accepted_count == num_queues, "Peer server did not receive all queues");
        for (uint32_t i = 0; i < num_queues; ++i) {
            std::cout << "[NODE " << node_id << "] Symmetric Queue " << (100 + i)
                      << " active on path=(" << queues[i]->CurrentPath().local_nic << "->"
                      << queues[i]->CurrentPath().remote_nic << ")" << std::endl;
        }

        TrafficResult rev_res{};
        if (bidirectional_traffic && num_queues == 1) {
            rev_res = RunSymmetricWorkload(queues[0], staging_pool.data(), workload_ms, node_id, 0);
            const uint64_t done = 1;
            CHECK_OK(queues[0]->Write(&done, 0, sizeof(done), OpSemantics::kIdempotent, 1),
                     "Signal ctrl_flag to node-0");
        }

        const uint64_t wait_deadline = SteadyUs() + (workload_ms + 12000ull) * 1000ull;
        while (*arena->ctrl_flag() == 0 && SteadyUs() < wait_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        for (uint32_t i = 0; i < num_queues; ++i) {
            const auto st = queues[i]->GetStats();
            std::cout << "[SUMMARY node=" << node_id << " q=" << (100 + i)
                      << "] tier=" << TransportTierName(st.active_tier) << " final_path=("
                      << st.active_path.local_nic << "->" << st.active_path.remote_nic
                      << ") epoch=" << st.path_epoch << " ops_rc=" << st.ops_rdma_rc
                      << " ops_tcp=" << st.ops_tcp << " failovers=" << st.failovers
                      << " rebalances=" << st.rebalances
                      << " pre_retx=" << st.pre_failure_retransmits
                      << " post_skip=" << st.post_failure_skipped
                      << " inbound_cas_final=" << *arena->cas_counter(i);
            if (bidirectional_traffic && i == 0) {
                std::cout << " outbound_cas=" << rev_res.total_cas_committed
                          << " max_gap_us=" << rev_res.max_op_gap_us;
            }
            std::cout << std::endl;
        }
    } else {
        NodeId peer_id = 0;
        CHECK_OK(node->ConnectPeer(seed_ip, seed_port, &peer_id), "ConnectPeer");

        for (uint32_t i = 0; i < num_queues; ++i) {
            CHECK_OK(node->OpenQueue(peer_id, &queues[i], 100 + i), "OpenQueue");
            std::cout << "[NODE " << node_id << "] Opened Queue " << (100 + i)
                      << " initial_path=(" << queues[i]->CurrentPath().local_nic << "->"
                      << queues[i]->CurrentPath().remote_nic << ")" << std::endl;
        }

        std::vector<TrafficResult> results(num_queues);
        std::vector<std::thread> workers;
        for (uint32_t i = 0; i < num_queues; ++i) {
            workers.emplace_back([&, i]() {
                results[i] = RunSymmetricWorkload(
                    queues[i], staging_pool.data() + i * 8192, workload_ms, node_id, i);
            });
        }
        for (auto& t : workers) {
            t.join();
        }

        for (uint32_t i = 0; i < num_queues; ++i) {
            uint64_t remote_final_cas = 0;
            CHECK_OK(queues[i]->Read(&remote_final_cas, 8 + i * 8, sizeof(uint64_t), 1),
                     "Read final CAS");
            CHECK_TRUE(remote_final_cas == results[i].total_cas_committed,
                       "Remote final CAS counter mismatch on queue " + std::to_string(100 + i));
        }

        const uint64_t done = 1;
        CHECK_OK(queues[0]->Write(&done, 0, sizeof(done), OpSemantics::kIdempotent, 1),
                 "Signal ctrl_flag to node-1");

        if (bidirectional_traffic && num_queues == 1) {
            const uint64_t wait_deadline = SteadyUs() + 10000000ull;
            while (*arena->ctrl_flag() == 0 && SteadyUs() < wait_deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }

        for (uint32_t i = 0; i < num_queues; ++i) {
            const auto st = queues[i]->GetStats();
            std::cout << "[SUMMARY node=" << node_id << " q=" << (100 + i)
                      << "] tier=" << TransportTierName(st.active_tier) << " final_path=("
                      << st.active_path.local_nic << "->" << st.active_path.remote_nic
                      << ") epoch=" << st.path_epoch
                      << " cas_ok=" << results[i].total_cas_committed
                      << " writes_ok=" << results[i].total_writes_verified
                      << " max_gap_us=" << results[i].max_op_gap_us
                      << " ops_rc=" << st.ops_rdma_rc << " ops_tcp=" << st.ops_tcp
                      << " failovers=" << st.failovers << " rebalances=" << st.rebalances
                      << " pre_retx=" << st.pre_failure_retransmits
                      << " post_skip=" << st.post_failure_skipped
                      << " inbound_cas_final=" << *arena->cas_counter(i) << std::endl;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }

    node->Stop();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string mode = (argc > 1) ? argv[1] : "unit";

    if (mode == "unit") {
        TestRoutingPoliciesAndStickyRebalance();
        TestTcpOnlyNodeSymmetricRma();
        TestZqpCompatJsonAndPointerRma();
        TestPostSendChainMicroOpcodes();
        TestCrossTierAtomicIsolation();
        TestZqpCompatAndCrossTierCasFaa();
        TestMultiNodeCrossTierLoopbackAndUnlockCasSafety();
        TestBatchDualNicLoadBalanceAndImmTsWrap();
        std::cout << "ALL M2 UNIT TESTS PASSED!" << std::endl;
        return 0;
    }

    if (mode == "hw_server") {
        // Usage: hw_server <policy> <ip0> <port0> <ip1> <port1> <workload_ms> <bidir:0|1> [swap:0|1] [1rdma:0|1] [queues:N]
        if (argc < 9) {
            std::cerr << "Usage: " << argv[0]
                      << " hw_server <policy> <ip0> <port0> <ip1> <port1> <workload_ms> <bidir> "
                         "[swap] [1rdma] [queues]\n";
            return 1;
        }
        const bool swap = (argc > 9) ? (std::atoi(argv[9]) != 0) : false;
        const bool one_rdma = (argc > 10) ? (std::atoi(argv[10]) != 0) : false;
        const uint32_t qn = (argc > 11) ? static_cast<uint32_t>(std::atoi(argv[11])) : 1u;
        return RunHwNode(true, 1, argv[2], argv[3], static_cast<uint16_t>(std::atoi(argv[4])),
                         argv[5], static_cast<uint16_t>(std::atoi(argv[6])), "", 0,
                         static_cast<uint32_t>(std::atoi(argv[7])), std::atoi(argv[8]) != 0,
                         swap, one_rdma, qn);
    }

    if (mode == "hw_client") {
        // Usage: hw_client <policy> <ip0> <port0> <ip1> <port1> <seed_ip> <seed_port> <workload_ms> <bidir:0|1> [swap:0|1] [1rdma:0|1] [queues:N]
        if (argc < 11) {
            std::cerr << "Usage: " << argv[0]
                      << " hw_client <policy> <ip0> <port0> <ip1> <port1> <seed_ip> <seed_port> "
                         "<workload_ms> <bidir> [swap] [1rdma] [queues]\n";
            return 1;
        }
        const bool swap = (argc > 11) ? (std::atoi(argv[11]) != 0) : false;
        const bool one_rdma = (argc > 12) ? (std::atoi(argv[12]) != 0) : false;
        const uint32_t qn = (argc > 13) ? static_cast<uint32_t>(std::atoi(argv[13])) : 1u;
        return RunHwNode(false, 0, argv[2], argv[3], static_cast<uint16_t>(std::atoi(argv[4])),
                         argv[5], static_cast<uint16_t>(std::atoi(argv[6])), argv[7],
                         static_cast<uint16_t>(std::atoi(argv[8])),
                         static_cast<uint32_t>(std::atoi(argv[9])), std::atoi(argv[10]) != 0,
                         swap, one_rdma, qn);
    }

    std::cerr << "Unknown mode: " << mode << std::endl;
    return 1;
}
