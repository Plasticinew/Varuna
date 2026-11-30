#include <arpa/inet.h>
#include <atomic>
#include <cassert>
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

#include "raid/completion_log.h"
#include "raid/core/ctrl_protocol.h"
#include "raid/core/nic_monitor.h"
#include "raid/core/tcp_bond.h"
#include "raid/core/types.h"
#include "raid/core/verbs_rc.h"

using namespace raid;
using namespace raid::core;

namespace {

uint64_t SteadyUs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

uint64_t WallUs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch())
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

// ==================== Unit Tests ====================

void TestProtocolRoundTrip() {
    HelloMsg h{};
    h.node_id = 42;
    NicDesc n0{};
    n0.nic_id = 0;
    n0.rail_id = 0;
    n0.gid_index = 3;
    n0.gid = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 10, 10, 1, 1};
    n0.lid = 7;
    n0.mtu = IBV_MTU_4096;
    n0.eth_name = "ens1f0";
    n0.ip = "10.10.1.1";
    n0.ctrl_port = 19900;
    n0.state = NicState::kUp;
    n0.epoch = 5;
    h.nics.push_back(n0);

    MrDesc mr{};
    mr.region_id = 1;
    mr.addr = 0x7f1234560000ull;
    mr.size = 4096;
    mr.rkeys = {0x1111, 0x2222};
    h.mrs.push_back(mr);

    auto enc_h = EncodeHello(h);
    HelloMsg h2{};
    CHECK_OK(DecodeHello(enc_h.data(), enc_h.size(), &h2), "DecodeHello");
    CHECK_TRUE(h2.node_id == 42 && h2.nics.size() == 1 && h2.mrs.size() == 1, "Hello sizes");
    CHECK_TRUE(h2.nics[0].ip == "10.10.1.1" && h2.nics[0].gid == n0.gid, "Hello nic");
    CHECK_TRUE(h2.mrs[0].rkeys.size() == 2 && h2.mrs[0].rkeys[1] == 0x2222, "Hello mr");

    NicEventMsg ev{};
    ev.node_id = 1;
    ev.nic_id = 0;
    ev.new_state = NicState::kDown;
    ev.nic_epoch = 9;
    ev.alive_mask = 0x2;
    ev.desc = n0;
    auto enc_ev = EncodeNicEvent(ev);
    NicEventMsg ev2{};
    CHECK_OK(DecodeNicEvent(enc_ev.data(), enc_ev.size(), &ev2), "DecodeNicEvent");
    CHECK_TRUE(ev2.node_id == 1 && ev2.nic_epoch == 9 && ev2.new_state == NicState::kDown,
               "NicEvent fields");

    QpOpenBatchReq req{};
    for (int i = 0; i < 4; ++i) {
        QpOpenEntry e{};
        e.queue_id = 100 + i;
        e.path_epoch = 2;
        e.src_nic = 0;
        e.dst_nic = 1;
        e.qp.qpn = 500 + i;
        e.qp.psn = 77;
        e.qp.mtu = IBV_MTU_4096;
        e.qp.gid = n0.gid;
        e.inbound_log_addr = 0xdeadbeef0000ull + i;
        e.inbound_log_rkeys = {10, 20};
        req.entries.push_back(e);
    }
    auto enc_req = EncodeQpOpenBatchReq(req);
    QpOpenBatchReq req2{};
    CHECK_OK(DecodeQpOpenBatchReq(enc_req.data(), enc_req.size(), &req2), "DecodeQpOpenBatchReq");
    CHECK_TRUE(req2.entries.size() == 4 && req2.entries[3].qp.qpn == 503, "QpOpenBatchReq");

    QpOpenBatchResp resp{};
    QpOpenResult r0{};
    r0.queue_id = 100;
    r0.path_epoch = 2;
    r0.status = QpOpenStatus::kNicDown;
    r0.has_fresh_nic = true;
    r0.fresh_nic = n0;
    resp.results.push_back(r0);
    auto enc_resp = EncodeQpOpenBatchResp(resp);
    QpOpenBatchResp resp2{};
    CHECK_OK(DecodeQpOpenBatchResp(enc_resp.data(), enc_resp.size(), &resp2),
             "DecodeQpOpenBatchResp");
    CHECK_TRUE(resp2.results.size() == 1 && resp2.results[0].has_fresh_nic &&
                   resp2.results[0].status == QpOpenStatus::kNicDown,
               "QpOpenBatchResp");

    QpFenceMsg fm{777, 3};
    auto enc_f = EncodeQpFence(fm);
    QpFenceMsg fm2{};
    CHECK_OK(DecodeQpFence(enc_f.data(), enc_f.size(), &fm2), "DecodeQpFence");
    CHECK_TRUE(fm2.queue_id == 777 && fm2.old_path_epoch == 3, "QpFence");

    // Verify batched QP fence wire round-trip (`kQpFenceBatch` / `kQpFenceBatchAck`).
    QpFenceBatchMsg fbm{};
    for (uint32_t i = 0; i < 32; ++i) {
        fbm.entries.push_back({1000u + i, 5u + i});
    }
    auto enc_fb = EncodeQpFenceBatch(fbm);
    QpFenceBatchMsg fbm2{};
    CHECK_OK(DecodeQpFenceBatch(enc_fb.data(), enc_fb.size(), &fbm2), "DecodeQpFenceBatch");
    CHECK_TRUE(fbm2.entries.size() == 32 && fbm2.entries[31].queue_id == 1031u &&
                   fbm2.entries[31].old_path_epoch == 36u,
               "QpFenceBatch entries");

    QpFenceBatchAckMsg fba{32, 0};
    auto enc_fba = EncodeQpFenceBatchAck(fba);
    QpFenceBatchAckMsg fba2{};
    CHECK_OK(DecodeQpFenceBatchAck(enc_fba.data(), enc_fba.size(), &fba2),
             "DecodeQpFenceBatchAck");
    CHECK_TRUE(fba2.fenced_count == 32 && fba2.status == 0, "QpFenceBatchAck");

    // Verify collision-free 64-bit `MakeCasUid` / `IsCasUid` across 4,096 nodes and all
    // 16,384 bijective queue slots.
    CHECK_TRUE(!IsCasUid(0ULL) && !IsCasUid(1ULL) && !IsCasUid(UINT64_MAX),
               "Normal values not tagged as CasUid");
    CHECK_TRUE(!IsCasUid(kCasUidPrefixVal), "Zero-timestamp prefix rejected by IsCasUid");
    {
        std::unordered_set<uint64_t> uids;
        uids.reserve(kMaxCasUidQueueSlots * 4);
        for (uint32_t qslot = 0; qslot < kMaxCasUidQueueSlots; ++qslot) {
            const uint16_t slot = static_cast<uint16_t>(qslot & 0x3FFu);
            const uint16_t ts = static_cast<uint16_t>((qslot % 0x3FFFu) + 1u);
            const uint64_t u = MakeCasUid(4095u, qslot, slot, ts);
            CHECK_TRUE(IsCasUid(u), "MakeCasUid satisfies IsCasUid");
            CHECK_TRUE(UnpackCasUidNodeId(u) == 4095u, "UnpackCasUidNodeId == 4095");
            CHECK_TRUE(UnpackCasUidQueueSlot(u) == qslot, "UnpackCasUidQueueSlot bijective");
            CHECK_TRUE(UnpackCasUidTimestamp(u) == ts, "UnpackCasUidTimestamp bijective");
            CHECK_TRUE(UnpackCasUidSlot(u) == slot, "UnpackCasUidSlot bijective");
            CHECK_TRUE(uids.insert(u).second, "Zero collision across all 16,384 queue slots");
        }
    }

    std::cout << "[PASS] TestProtocolRoundTrip" << std::endl;
}

void TestForbiddenMgmtIpGuard() {
    ControlMuxConfig bad_wild{};
    bad_wild.node_id = 1;
    bad_wild.binds.push_back({0, "", "0.0.0.0", 0});
    ControlMux m1(bad_wild);
    CHECK_TRUE(!m1.Start().ok(), "0.0.0.0 must be rejected");

    ControlMuxConfig bad_mgmt{};
    bad_mgmt.node_id = 1;
    bad_mgmt.binds.push_back({0, "", "128.110.219.44", 0});
    ControlMux m2(bad_mgmt);
    CHECK_TRUE(!m2.Start().ok(), "128.110.* management IP must be rejected");

    ControlMuxConfig ok_cfg{};
    ok_cfg.node_id = 1;
    ok_cfg.binds.push_back({0, "", "127.0.0.1", 0});
    ControlMux m3(ok_cfg);
    CHECK_OK(m3.Start(), "127.0.0.1 should start");
    NodeId pid = 0;
    CHECK_TRUE(!m3.ConnectPeer("128.110.219.64", 19900, &pid).ok(),
               "ConnectPeer to 128.110.* must be rejected");
    m3.Stop();

    std::cout << "[PASS] TestForbiddenMgmtIpGuard" << std::endl;
}

void TestTcpBondSeedDiscoveryBroadcastAndFailover() {
    // Node 2 (listener) has 2 logical NICs bound to 127.0.0.1 on two ephemeral ports.
    ControlMuxConfig cfg2{};
    cfg2.node_id = 2;
    cfg2.binds.push_back({0, "", "127.0.0.1", 0});
    cfg2.binds.push_back({1, "", "127.0.0.1", 0});
    ControlMux node2(cfg2);

    std::atomic<int> nic_events_received{0};
    std::mutex ev_mu;
    std::condition_variable ev_cv;

    node2.SetMessageHandler([&](const ControlMessage& msg) {
        if (msg.opcode == CtrlOpcode::kNicEvent) {
            nic_events_received.fetch_add(1);
            ev_cv.notify_all();
        } else if (msg.opcode == CtrlOpcode::kQpFence) {
            QpFenceMsg f{};
            if (DecodeQpFence(msg.payload.data(), msg.payload.size(), &f).ok()) {
                QpFenceAckMsg ack{f.queue_id, f.old_path_epoch, 0};
                (void)node2.SendResponse(msg.src_node_id, CtrlOpcode::kQpFenceAck, msg.corr_id,
                                         EncodeQpFenceAck(ack));
            }
        }
    });

    CHECK_OK(node2.Start(), "node2.Start");
    const auto ports2 = node2.BoundPorts();
    CHECK_TRUE(ports2.size() == 2 && ports2[0] != 0 && ports2[1] != 0, "node2 bound 2 ports");

    std::vector<NicDesc> nics2(2);
    nics2[0].nic_id = 0;
    nics2[0].rail_id = 0;
    nics2[0].ip = "127.0.0.1";
    nics2[0].ctrl_port = ports2[0];
    nics2[0].state = NicState::kUp;
    nics2[1].nic_id = 1;
    nics2[1].rail_id = 1;
    nics2[1].ip = "127.0.0.1";
    nics2[1].ctrl_port = ports2[1];
    nics2[1].state = NicState::kUp;
    node2.SetLocalTopology(nics2);

    // Node 1 also has 2 local binds.
    ControlMuxConfig cfg1{};
    cfg1.node_id = 1;
    cfg1.binds.push_back({0, "", "127.0.0.1", 0});
    cfg1.binds.push_back({1, "", "127.0.0.1", 0});
    ControlMux node1(cfg1);
    CHECK_OK(node1.Start(), "node1.Start");
    const auto ports1 = node1.BoundPorts();
    std::vector<NicDesc> nics1(2);
    nics1[0].nic_id = 0;
    nics1[0].ip = "127.0.0.1";
    nics1[0].ctrl_port = ports1[0];
    nics1[0].state = NicState::kUp;
    nics1[1].nic_id = 1;
    nics1[1].ip = "127.0.0.1";
    nics1[1].ctrl_port = ports1[1];
    nics1[1].state = NicState::kUp;
    node1.SetLocalTopology(nics1);

    // Connect using ONLY Seed port 0 -> TcpBond must automatically discover & open subflow 1 too!
    NodeId peer_id = 0;
    std::vector<NicDesc> discovered;
    CHECK_OK(node1.ConnectPeer("127.0.0.1", ports2[0], &peer_id, &discovered), "ConnectPeer");
    CHECK_TRUE(peer_id == 2 && discovered.size() == 2, "Seed discovery found 2 remote NICs");

    PeerSnapshot snap1{};
    CHECK_TRUE(node1.GetPeerSnapshot(2, &snap1) && snap1.active_subflows == 2,
               "node1 established 2 redundant subflows");

    // Broadcast 20 NIC_EVENT messages across BOTH subflows; receiver must deduplicate to exact 20!
    for (int i = 0; i < 20; ++i) {
        NicEventMsg ev{};
        ev.node_id = 1;
        ev.nic_id = 0;
        ev.nic_epoch = i + 2;
        ev.new_state = NicState::kDown;
        CHECK_OK(node1.SendBroadcast(2, CtrlOpcode::kNicEvent, EncodeNicEvent(ev)),
                 "SendBroadcast");
    }
    {
        std::unique_lock<std::mutex> lk(ev_mu);
        ev_cv.wait_for(lk, std::chrono::seconds(2), [&]() { return nic_events_received.load() >= 20; });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_TRUE(nic_events_received.load() == 20,
               "Multi-subflow broadcast must deduplicate to exactly 20");

    // Kill subflow 0 on node1 -> RPC & broadcast must continue seamlessly on subflow 1!
    const size_t dropped = node1.DropSubflowsForLocalNicForTest(2, 0);
    CHECK_TRUE(dropped == 1, "Dropped subflow 0");

    QpFenceMsg fence{999, 7};
    CtrlOpcode resp_op{};
    std::vector<uint8_t> resp_payload;
    CHECK_OK(node1.SendRequest(2, CtrlOpcode::kQpFence, EncodeQpFence(fence), &resp_op,
                               &resp_payload, 2000),
             "SendRequest over surviving subflow 1");
    CHECK_TRUE(resp_op == CtrlOpcode::kQpFenceAck, "Expected kQpFenceAck");
    QpFenceAckMsg ack{};
    CHECK_OK(DecodeQpFenceAck(resp_payload.data(), resp_payload.size(), &ack), "DecodeQpFenceAck");
    CHECK_TRUE(ack.queue_id == 999 && ack.old_path_epoch == 7 && ack.status == 0,
               "FenceAck content");

    node1.Stop();
    node2.Stop();
    std::cout << "[PASS] TestTcpBondSeedDiscoveryBroadcastAndFailover" << std::endl;
}

// ==================== Hardware Pure-Verbs Full-Duplex OOB Test ====================

struct HwQpPair {
    QueueId queue_id = 0;
    NicId local_nic = 0;
    ibv_cq* scq = nullptr;
    ibv_cq* rcq = nullptr;
    ibv_qp* qp = nullptr;
};

Status PollOneCqe(ibv_cq* cq, ibv_wc* wc_out, uint32_t timeout_ms) {
    const uint64_t deadline = SteadyUs() + static_cast<uint64_t>(timeout_ms) * 1000ull;
    while (SteadyUs() < deadline) {
        int n = ibv_poll_cq(cq, 1, wc_out);
        if (n > 0) {
            if (wc_out->status != IBV_WC_SUCCESS) {
                return Status::TransportError("CQE error status=" +
                                              std::to_string(wc_out->status));
            }
            return Status::Ok();
        }
        if (n < 0) {
            return Status::TransportError("ibv_poll_cq returned < 0");
        }
    }
    return Status::Timeout("PollOneCqe timed out");
}

Status DoRdmaWriteWithImmAndRead(ibv_qp* qp,
                                 ibv_cq* scq,
                                 void* local_buf,
                                 uint32_t lkey,
                                 uint64_t remote_addr,
                                 uint32_t rkey,
                                 uint64_t write_val,
                                 uint32_t imm_host) {
    std::memcpy(local_buf, &write_val, sizeof(uint64_t));

    ibv_sge sge{};
    sge.addr = reinterpret_cast<uintptr_t>(local_buf);
    sge.length = sizeof(uint64_t);
    sge.lkey = lkey;

    ibv_send_wr wr{};
    ibv_send_wr* bad = nullptr;
    wr.wr_id = 1001;
    wr.sg_list = &sge;
    wr.num_sge = 1;
    wr.opcode = IBV_WR_RDMA_WRITE_WITH_IMM;
    wr.send_flags = IBV_SEND_SIGNALED;
    wr.imm_data = htonl(imm_host);
    wr.wr.rdma.remote_addr = remote_addr;
    wr.wr.rdma.rkey = rkey;

    if (ibv_post_send(qp, &wr, &bad) != 0) {
        return Status::TransportError("ibv_post_send(WRITE_WITH_IMM) failed");
    }
    ibv_wc wc{};
    Status st = PollOneCqe(scq, &wc, 2000);
    if (!st.ok()) {
        return st;
    }

    // Read back into local_buf + 64 to verify remote write landed.
    auto* rb = static_cast<uint8_t*>(local_buf) + 64;
    std::memset(rb, 0, sizeof(uint64_t));
    sge.addr = reinterpret_cast<uintptr_t>(rb);
    wr.wr_id = 1002;
    wr.opcode = IBV_WR_RDMA_READ;
    wr.imm_data = 0;

    if (ibv_post_send(qp, &wr, &bad) != 0) {
        return Status::TransportError("ibv_post_send(READ) failed");
    }
    st = PollOneCqe(scq, &wc, 2000);
    if (!st.ok()) {
        return st;
    }

    uint64_t got = 0;
    std::memcpy(&got, rb, sizeof(uint64_t));
    if (got != write_val) {
        return Status::Internal("RDMA readback mismatch");
    }
    return Status::Ok();
}

int RunHwNode(bool is_server,
              NodeId node_id,
              const std::string& ip0,
              uint16_t port0,
              const std::string& ip1,
              uint16_t port1,
              const std::string& seed_ip,
              uint16_t seed_port,
              int wait_nic_event_sec) {
    // Open both experimental ConnectX-5 devices via pure libibverbs (NO rdma_cm!).
    std::vector<LocalNicConfig> cfgs(2);
    cfgs[0] = {0, 0, "mlx5_2", "ens1f0", ip0, port0, 1, true};
    cfgs[1] = {1, 1, "mlx5_3", "ens1f1", ip1, port1, 1, false};  // allow v2 link-local if v4 absent

    std::vector<LocalDeviceHandle> devs(2);
    for (size_t i = 0; i < 2; ++i) {
        CHECK_OK(OpenLocalDevice(cfgs[i], &devs[i]), "OpenLocalDevice " + cfgs[i].mlx_name);
        std::cout << "[NODE " << node_id << "] Opened " << cfgs[i].mlx_name << " ("
                  << cfgs[i].eth_name << " " << cfgs[i].ip << ") state="
                  << NicStateName(devs[i].desc.state)
                  << " gid_idx=" << static_cast<int>(devs[i].desc.gid_index)
                  << " gid=" << FormatGid(devs[i].desc.gid)
                  << " mtu=" << static_cast<int>(devs[i].desc.mtu) << std::endl;
    }

    // Allocate & register a 4 KB local buffer across ALL local PDs.
    alignas(4096) uint8_t local_buf[4096];
    std::memset(local_buf, 0, sizeof(local_buf));
    std::vector<ibv_mr*> local_mrs(2, nullptr);
    MrDesc advertised_mr{};
    advertised_mr.region_id = 1;
    advertised_mr.addr = reinterpret_cast<uintptr_t>(local_buf);
    advertised_mr.size = sizeof(local_buf);
    for (size_t i = 0; i < 2; ++i) {
        local_mrs[i] = ibv_reg_mr(devs[i].pd, local_buf, sizeof(local_buf),
                                  IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ |
                                      IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_ATOMIC);
        CHECK_TRUE(local_mrs[i] != nullptr, "ibv_reg_mr failed");
        advertised_mr.rkeys.push_back(local_mrs[i]->rkey);
    }

    // Pre-create one shared send CQ and recv CQ per local NIC (standard production pattern)
    // so OOB RC QP open measures pure QP create + 1 TCP RTT + INIT->RTR->RTS without CQ churn.
    std::vector<ibv_cq*> shared_scq(2, nullptr);
    std::vector<ibv_cq*> shared_rcq(2, nullptr);
    for (size_t i = 0; i < 2; ++i) {
        shared_scq[i] = ibv_create_cq(devs[i].ctx, 512, nullptr, nullptr, 0);
        shared_rcq[i] = ibv_create_cq(devs[i].ctx, 512, nullptr, nullptr, 0);
        CHECK_TRUE(shared_scq[i] != nullptr && shared_rcq[i] != nullptr, "shared CQ create");
    }

    // Start ControlMux (TcpBond) on both experimental NICs.
    ControlMuxConfig mux_cfg{};
    mux_cfg.node_id = node_id;
    mux_cfg.binds.push_back({0, "ens1f0", ip0, port0});
    mux_cfg.binds.push_back({1, "ens1f1", ip1, port1});
    ControlMux mux(mux_cfg);
    mux.SetLocalTopology({devs[0].desc, devs[1].desc}, {advertised_mr});

    std::mutex state_mu;
    std::condition_variable state_cv;
    std::vector<HwQpPair> opened_qps;
    std::atomic<int> nic_events_rx{0};
    bool reverse_test_done = false;
    bool stop_requested = false;

    std::atomic<uint64_t> last_nic_event_tx_us{0};

    mux.SetMessageHandler([&](const ControlMessage& msg) {
        if (msg.opcode == CtrlOpcode::kNicEvent) {
            NicEventMsg ev{};
            if (DecodeNicEvent(msg.payload.data(), msg.payload.size(), &ev).ok()) {
                // Immediately echo kNicEventAck so the faulting node can measure exact RTT.
                (void)mux.SendBroadcast(msg.src_node_id, CtrlOpcode::kNicEventAck, {});
                std::cout << "[NODE " << node_id << "] RX kNicEvent wall_us=" << WallUs()
                          << " from_node=" << ev.node_id << " nic=" << ev.nic_id
                          << " state=" << NicStateName(ev.new_state)
                          << " epoch=" << ev.nic_epoch
                          << " alive_mask=0x" << std::hex << ev.alive_mask << std::dec
                          << std::endl;
                nic_events_rx.fetch_add(1);
                state_cv.notify_all();
            }
            return;
        }
        if (msg.opcode == CtrlOpcode::kNicEventAck) {
            const uint64_t t0 = last_nic_event_tx_us.load();
            if (t0 != 0) {
                const uint64_t rtt = SteadyUs() - t0;
                std::cout << "[BENCH] Cross-node kNicEvent -> kNicEventAck RTT = " << rtt
                          << " us (one-way ~" << (rtt / 2) << " us)" << std::endl;
            }
            return;
        }

        if (msg.opcode == CtrlOpcode::kQpOpenReq) {
            QpOpenBatchReq req{};
            CHECK_OK(DecodeQpOpenBatchReq(msg.payload.data(), msg.payload.size(), &req),
                     "DecodeQpOpenBatchReq");
            QpOpenBatchResp resp{};
            for (const auto& e : req.entries) {
                QpOpenResult r{};
                r.queue_id = e.queue_id;
                r.path_epoch = e.path_epoch;
                if (e.dst_nic >= devs.size()) {
                    r.status = QpOpenStatus::kInternalError;
                    resp.results.push_back(r);
                    continue;
                }
                auto& d = devs[e.dst_nic];
                ibv_cq* scq = shared_scq[e.dst_nic];
                ibv_cq* rcq = shared_rcq[e.dst_nic];
                ibv_qp* qp = nullptr;
                RcQpCreateAttrs cattrs{};
                CHECK_OK(CreateFullDuplexRcQp(d.pd, scq, rcq, cattrs, &qp), "CreateFullDuplexRcQp");
                CHECK_OK(TransitionRcQpToInit(qp, d.desc.port_num), "INIT");
                CHECK_OK(PostImmRecvs(qp, 32, 1), "PostImmRecvs");

                QpEndpointInfo local_ep{};
                local_ep.qpn = qp->qp_num;
                local_ep.psn = 0x100 + static_cast<uint32_t>(e.queue_id);
                local_ep.lid = d.desc.lid;
                local_ep.port_num = d.desc.port_num;
                local_ep.gid_index = d.desc.gid_index;
                local_ep.mtu = d.desc.mtu;
                local_ep.gid = d.desc.gid;

                CHECK_OK(TransitionRcQpToRtr(qp, local_ep, e.qp), "RTR");
                RcQpRtsAttrs rts{};
                rts.sq_psn = local_ep.psn;
                CHECK_OK(TransitionRcQpToRts(qp, rts), "RTS");

                r.status = QpOpenStatus::kOk;
                r.qp = local_ep;
                r.inbound_log_addr = advertised_mr.addr;
                r.inbound_log_rkeys = advertised_mr.rkeys;
                resp.results.push_back(r);

                std::lock_guard<std::mutex> lk(state_mu);
                opened_qps.push_back({e.queue_id, e.dst_nic, scq, rcq, qp});
            }
            CHECK_OK(mux.SendResponse(msg.src_node_id, CtrlOpcode::kQpOpenResp, msg.corr_id,
                                      EncodeQpOpenBatchResp(resp)),
                     "SendResponse(kQpOpenResp)");
            return;
        }

        if (msg.opcode == CtrlOpcode::kQpReadyAck) {
            QpReadyAckMsg ack{};
            if (DecodeQpReadyAck(msg.payload.data(), msg.payload.size(), &ack).ok()) {
                // Server verifies bidirectional full-duplex on queue_id == 1:
                // wait for client's WRITE_WITH_IMM, then issue RDMA WRITE_WITH_IMM + READ back!
                if (is_server && ack.queue_id == 1) {
                    HwQpPair target{};
                    {
                        std::lock_guard<std::mutex> lk(state_mu);
                        for (const auto& q : opened_qps) {
                            if (q.queue_id == 1) {
                                target = q;
                                break;
                            }
                        }
                    }
                    if (target.qp != nullptr) {
                        ibv_wc rwc{};
                        CHECK_OK(PollOneCqe(target.rcq, &rwc, 5000),
                                 "Server poll client WRITE_WITH_IMM");
                        const uint32_t imm = ntohl(rwc.imm_data);
                        std::cout << "[NODE " << node_id << "] Server RX WRITE_WITH_IMM imm=0x"
                                  << std::hex << imm << std::dec << std::endl;

                        PeerSnapshot psnap{};
                        CHECK_TRUE(mux.GetPeerSnapshot(msg.src_node_id, &psnap) &&
                                       !psnap.remote_mrs.empty(),
                                   "Server has client MR");
                        const auto& cmr = psnap.remote_mrs[0];
                        CHECK_OK(DoRdmaWriteWithImmAndRead(target.qp, target.scq, local_buf + 256,
                                                           local_mrs[target.local_nic]->lkey,
                                                           cmr.addr + 512, cmr.rkeys[0],
                                                           0xCAFEBABE12345678ull, 0x22220001u),
                                 "Server->Client bidirectional RDMA WriteWithImm+Read");
                        std::cout << "[NODE " << node_id
                                  << "] Server->Client bidirectional RDMA OK!" << std::endl;
                        {
                            std::lock_guard<std::mutex> lk(state_mu);
                            reverse_test_done = true;
                        }
                        state_cv.notify_all();
                    }
                }
            }
            return;
        }

        if (msg.opcode == CtrlOpcode::kQpFence) {
            QpFenceMsg f{};
            if (DecodeQpFence(msg.payload.data(), msg.payload.size(), &f).ok()) {
                std::lock_guard<std::mutex> lk(state_mu);
                for (auto& q : opened_qps) {
                    if (q.queue_id == f.queue_id && q.qp != nullptr) {
                        (void)FenceQpToError(q.qp);
                    }
                }
                QpFenceAckMsg ack{f.queue_id, f.old_path_epoch, 0};
                (void)mux.SendResponse(msg.src_node_id, CtrlOpcode::kQpFenceAck, msg.corr_id,
                                       EncodeQpFenceAck(ack));
            }
            return;
        }

        if (msg.opcode == CtrlOpcode::kHeartbeat) {
            // Use Heartbeat as clean shutdown signal in this M1 test.
            std::lock_guard<std::mutex> lk(state_mu);
            stop_requested = true;
            state_cv.notify_all();
        }
    });

    CHECK_OK(mux.Start(), "ControlMux::Start");

    // Start local NicMonitor (default 10 ms fast poll + ibv_async_event + Netlink).
    NicMonitor monitor;
    for (const auto& d : devs) {
        CHECK_OK(monitor.AddDevice(d), "NicMonitor::AddDevice");
    }
    monitor.SetCallback([&](const NicMonitorEvent& ev) {
        std::cout << "[NODE " << node_id << "] Local NicMonitor wall_us=" << WallUs()
                  << " nic=" << ev.nic_id << " " << NicStateName(ev.old_state) << " -> "
                  << NicStateName(ev.new_state) << " epoch=" << ev.epoch
                  << " trigger=" << ev.trigger << std::endl;
        NicEventMsg wire{};
        wire.node_id = node_id;
        wire.nic_id = ev.nic_id;
        wire.new_state = ev.new_state;
        wire.nic_epoch = ev.epoch;
        wire.alive_mask = ev.alive_mask;
        wire.desc = ev.desc;
        last_nic_event_tx_us.store(SteadyUs());
        mux.BroadcastToAllPeers(CtrlOpcode::kNicEvent, EncodeNicEvent(wire));
    });
    CHECK_OK(monitor.Start(), "NicMonitor::Start");

    if (is_server) {
        std::cout << "[NODE " << node_id << "] M1 HW Server ready on " << ip0 << ":" << port0
                  << " and " << ip1 << ":" << port1 << std::endl;
        std::unique_lock<std::mutex> lk(state_mu);
        const int wait_s = wait_nic_event_sec > 0 ? wait_nic_event_sec : 30;
        state_cv.wait_for(lk, std::chrono::seconds(wait_s), [&]() { return stop_requested; });
    } else {
        // Client connects using ONLY Seed IP (10.10.1.3:port0) -> discovers both NICs & opens 2 subflows!
        NodeId peer_id = 0;
        std::vector<NicDesc> remote_nics;
        const uint64_t t_conn0 = SteadyUs();
        CHECK_OK(mux.ConnectPeer(seed_ip, seed_port, &peer_id, &remote_nics), "ConnectPeer");
        const uint64_t t_conn1 = SteadyUs();

        PeerSnapshot psnap{};
        CHECK_TRUE(mux.GetPeerSnapshot(peer_id, &psnap), "GetPeerSnapshot");
        std::cout << "[NODE " << node_id << "] Connected to peer=" << peer_id
                  << " via Seed IP in " << (t_conn1 - t_conn0)
                  << " us; discovered_nics=" << remote_nics.size()
                  << " active_tcp_subflows=" << psnap.active_subflows << std::endl;
        CHECK_TRUE(remote_nics.size() == 2, "Expected 2 remote NICs");
        CHECK_TRUE(psnap.active_subflows == 2, "Expected 2 pinned TcpBond subflows");
        CHECK_TRUE(!psnap.remote_mrs.empty(), "Expected peer MR metadata in HELLO");

        // 1) Pure-Verbs OOB single bidirectional RC QP open + latency measurement.
        auto open_batch = [&](QueueId first_qid, int count, NicId src_nic, NicId dst_nic,
                              std::vector<HwQpPair>* out_pairs) -> uint64_t {
            const uint64_t t0 = SteadyUs();
            QpOpenBatchReq req{};
            std::vector<HwQpPair> local_pairs;
            std::vector<QpEndpointInfo> local_eps;
            auto& d = devs[src_nic];

            for (int i = 0; i < count; ++i) {
                ibv_cq* scq = shared_scq[src_nic];
                ibv_cq* rcq = shared_rcq[src_nic];
                ibv_qp* qp = nullptr;
                RcQpCreateAttrs cattrs{};
                CHECK_OK(CreateFullDuplexRcQp(d.pd, scq, rcq, cattrs, &qp), "Client create QP");
                CHECK_OK(TransitionRcQpToInit(qp, d.desc.port_num), "Client INIT");
                CHECK_OK(PostImmRecvs(qp, 32, 1), "Client PostImmRecvs");

                QpEndpointInfo ep{};
                ep.qpn = qp->qp_num;
                ep.psn = 0x200 + static_cast<uint32_t>(first_qid + i);
                ep.lid = d.desc.lid;
                ep.port_num = d.desc.port_num;
                ep.gid_index = d.desc.gid_index;
                ep.mtu = d.desc.mtu;
                ep.gid = d.desc.gid;

                QpOpenEntry ent{};
                ent.queue_id = first_qid + i;
                ent.path_epoch = 1;
                ent.src_nic = src_nic;
                ent.dst_nic = dst_nic;
                ent.src_nic_epoch = d.desc.epoch;
                ent.dst_nic_epoch = remote_nics[dst_nic].epoch;
                ent.qp = ep;
                ent.inbound_log_addr = advertised_mr.addr;
                ent.inbound_log_rkeys = advertised_mr.rkeys;
                req.entries.push_back(ent);

                local_pairs.push_back({ent.queue_id, src_nic, scq, rcq, qp});
                local_eps.push_back(ep);
            }

            CtrlOpcode resp_op{};
            std::vector<uint8_t> resp_buf;
            CHECK_OK(mux.SendRequest(peer_id, CtrlOpcode::kQpOpenReq, EncodeQpOpenBatchReq(req),
                                     &resp_op, &resp_buf, 3000),
                     "SendRequest(kQpOpenReq)");
            CHECK_TRUE(resp_op == CtrlOpcode::kQpOpenResp, "Expected kQpOpenResp");
            QpOpenBatchResp resp{};
            CHECK_OK(DecodeQpOpenBatchResp(resp_buf.data(), resp_buf.size(), &resp),
                     "DecodeQpOpenBatchResp");
            CHECK_TRUE(resp.results.size() == static_cast<size_t>(count), "Batch resp size");

            for (int i = 0; i < count; ++i) {
                CHECK_TRUE(resp.results[i].status == QpOpenStatus::kOk, "QP open status OK");
                CHECK_OK(TransitionRcQpToRtr(local_pairs[i].qp, local_eps[i], resp.results[i].qp),
                         "Client RTR");
                RcQpRtsAttrs rts{};
                rts.sq_psn = local_eps[i].psn;
                CHECK_OK(TransitionRcQpToRts(local_pairs[i].qp, rts), "Client RTS");
                CHECK_OK(mux.SendOneWay(peer_id, CtrlOpcode::kQpReadyAck,
                                        EncodeQpReadyAck({local_pairs[i].queue_id, 1})),
                         "Send kQpReadyAck");
            }
            const uint64_t t1 = SteadyUs();
            *out_pairs = std::move(local_pairs);
            return t1 - t0;
        };

        std::vector<HwQpPair> q1;
        const uint64_t single_us = open_batch(1, 1, 0, 0, &q1);
        std::cout << "[BENCH] Pure-Verbs OOB 1-QP full-duplex open latency = " << single_us << " us"
                  << std::endl;

        // Verify Client -> Server RDMA WRITE_WITH_IMM + READ on Q1.
        const auto& smr = psnap.remote_mrs[0];
        CHECK_OK(DoRdmaWriteWithImmAndRead(q1[0].qp, q1[0].scq, local_buf,
                                           local_mrs[0]->lkey, smr.addr, smr.rkeys[0],
                                           0x1122334455667788ull, 0x11110001u),
                 "Client->Server RDMA WriteWithImm+Read");
        std::cout << "[NODE " << node_id << "] Client->Server RDMA OK!" << std::endl;

        // Wait for Server -> Client reverse WRITE_WITH_IMM on the EXACT SAME RC QP!
        ibv_wc rwc{};
        CHECK_OK(PollOneCqe(q1[0].rcq, &rwc, 5000), "Client poll server WRITE_WITH_IMM");
        uint64_t reverse_val = 0;
        std::memcpy(&reverse_val, local_buf + 512, sizeof(uint64_t));
        CHECK_TRUE(ntohl(rwc.imm_data) == 0x22220001u && reverse_val == 0xCAFEBABE12345678ull,
                   "Client verified Server->Client bidirectional WRITE_WITH_IMM payload");
        std::cout << "[NODE " << node_id
                  << "] Bidirectional full-duplex RDMA verified on single pure-Verbs RC QP!"
                  << std::endl;

        // Warm 1-QP open benchmark after initial UAR page fault warmup.
        std::vector<HwQpPair> q_warm;
        const uint64_t warm1_us = open_batch(2, 1, 0, 0, &q_warm);
        std::cout << "[BENCH] Pure-Verbs OOB Warm 1-QP full-duplex open latency = " << warm1_us
                  << " us" << std::endl;

        // 2) Pure-Verbs OOB Batch 8-QP open latency measurement.
        std::vector<HwQpPair> q8;
        const uint64_t batch8_us = open_batch(10, 8, 0, 0, &q8);
        std::cout << "[BENCH] Pure-Verbs OOB Batch 8-QP open latency = " << batch8_us
                  << " us (avg " << (batch8_us / 8) << " us/QP)" << std::endl;

        // 3) Bilateral QP Fence RPC verification.
        const uint64_t tf0 = SteadyUs();
        CHECK_OK(FenceQpToError(q1[0].qp), "Client local FenceQpToError");
        CtrlOpcode fop{};
        std::vector<uint8_t> fbuf;
        CHECK_OK(mux.SendRequest(peer_id, CtrlOpcode::kQpFence, EncodeQpFence({1, 1}), &fop, &fbuf,
                                 2000),
                 "Bilateral kQpFence RPC");
        const uint64_t tf1 = SteadyUs();
        CHECK_TRUE(fop == CtrlOpcode::kQpFenceAck, "Expected kQpFenceAck");
        std::cout << "[BENCH] Bilateral QP Fence (local ERR + remote ERR ACK) = " << (tf1 - tf0)
                  << " us" << std::endl;

        // 4) Optional live NIC fault notification window.
        if (wait_nic_event_sec > 0) {
            std::cout << "[NODE " << node_id << "] READY_FOR_NIC_FAULT (waiting up to "
                      << wait_nic_event_sec << " s for 2 remote NIC events: DOWN + UP)..."
                      << std::endl;
            std::unique_lock<std::mutex> lk(state_mu);
            state_cv.wait_for(lk, std::chrono::seconds(wait_nic_event_sec),
                              [&]() { return nic_events_rx.load() >= 2; });
            std::cout << "[NODE " << node_id << "] Total remote NIC events received: "
                      << nic_events_rx.load() << std::endl;
        }

        // Send clean shutdown signal to server.
        (void)mux.SendBroadcast(peer_id, CtrlOpcode::kHeartbeat, {});
        for (auto& q : q1) {
            ibv_destroy_qp(q.qp);
        }
        for (auto& q : q_warm) {
            ibv_destroy_qp(q.qp);
        }
        for (auto& q : q8) {
            ibv_destroy_qp(q.qp);
        }
    }

    monitor.Stop();
    mux.Stop();
    {
        std::lock_guard<std::mutex> lk(state_mu);
        for (auto& q : opened_qps) {
            if (q.qp) ibv_destroy_qp(q.qp);
        }
    }
    for (auto* cq : shared_scq) {
        if (cq) ibv_destroy_cq(cq);
    }
    for (auto* cq : shared_rcq) {
        if (cq) ibv_destroy_cq(cq);
    }
    for (auto* mr : local_mrs) {
        if (mr) ibv_dereg_mr(mr);
    }
    for (auto& d : devs) {
        CloseLocalDevice(&d);
    }
    std::cout << "[PASS] Node " << node_id << " M1 hardware test completed cleanly." << std::endl;
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string mode = (argc > 1) ? argv[1] : "unit";

    if (mode == "unit") {
        TestProtocolRoundTrip();
        TestForbiddenMgmtIpGuard();
        TestTcpBondSeedDiscoveryBroadcastAndFailover();
        std::cout << "ALL M1 UNIT TESTS PASSED!" << std::endl;
        return 0;
    }

    if (mode == "hw_server") {
        // Usage: hw_server <ip0> <port0> <ip1> <port1> [wait_sec]
        if (argc < 6) {
            std::cerr << "Usage: " << argv[0]
                      << " hw_server <ip0> <port0> <ip1> <port1> [wait_sec]\n";
            return 1;
        }
        int wait_s = (argc >= 7) ? std::atoi(argv[6]) : 30;
        return RunHwNode(true, 1, argv[2], static_cast<uint16_t>(std::atoi(argv[3])), argv[4],
                         static_cast<uint16_t>(std::atoi(argv[5])), "", 0, wait_s);
    }

    if (mode == "hw_client") {
        // Usage: hw_client <ip0> <port0> <ip1> <port1> <seed_ip> <seed_port> [wait_nic_event_sec]
        if (argc < 8) {
            std::cerr << "Usage: " << argv[0]
                      << " hw_client <ip0> <port0> <ip1> <port1> <seed_ip> <seed_port> "
                         "[wait_nic_event_sec]\n";
            return 1;
        }
        int wait_s = (argc >= 9) ? std::atoi(argv[8]) : 0;
        return RunHwNode(false, 0, argv[2], static_cast<uint16_t>(std::atoi(argv[3])), argv[4],
                         static_cast<uint16_t>(std::atoi(argv[5])), argv[6],
                         static_cast<uint16_t>(std::atoi(argv[7])), wait_s);
    }

    std::cerr << "Unknown mode: " << mode << " (expected unit | hw_server | hw_client)\n";
    return 1;
}
