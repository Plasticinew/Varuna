#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "raid/core/ctrl_protocol.h"
#include "raid/core/types.h"
#include "raid/status.h"

namespace raid {
namespace core {

struct ControlMessage {
    NodeId src_node_id = 0;
    CtrlOpcode opcode = CtrlOpcode::kHeartbeat;
    uint16_t flags = 0;
    uint64_t msg_seq = 0;
    uint64_t corr_id = 0;
    uint64_t recv_steady_ns = 0;
    std::vector<uint8_t> payload;
};

struct PeerSnapshot {
    NodeId peer_node_id = 0;
    std::vector<NicDesc> remote_nics;
    std::vector<MrDesc> remote_mrs;
    size_t active_subflows = 0;
};

struct ControlMuxConfig {
    NodeId node_id = 0;
    std::vector<TcpBindSpec> binds;   // Local experimental IPs to listen on & bind outbound subflows.
    uint32_t connect_timeout_ms = 2000;
    uint32_t tcp_user_timeout_ms = 1000;
};

// Authoritative OOB TCP Control Plane with User-Space Virtual Bonding (TcpBond).
//
// Features:
//   - Zero rdma_cm dependency: bootstraps from a single Seed IP via HELLO / HELLO_ACK,
//     automatically discovers all peer NIC IPs, and establishes redundant pinned TCP subflows
//     across every local experimental NIC (or degrades cleanly to 1 subflow on single-IP OS bond0).
//   - Broadcast delivery (SendBroadcast) transmits critical events (NIC_EVENT / QP_FENCE) over
//     ALL healthy subflows simultaneously with per-peer msg_seq deduplication on the receiver.
//   - Active-Standby RPC (SendRequest) automatically fails over to surviving subflows on socket error.
//   - Hard guardrail rejecting wildcard 0.0.0.0 and cluster management IPs (128.110.x.x).
class ControlMux {
public:
    using MessageHandler = std::function<void(const ControlMessage&)>;
    using PeerConnectedCallback = std::function<void(const PeerSnapshot&)>;

    explicit ControlMux(ControlMuxConfig config);
    ~ControlMux();

    ControlMux(const ControlMux&) = delete;
    ControlMux& operator=(const ControlMux&) = delete;

    // Update local NicDesc / MrDesc advertised during HELLO handshakes.
    void SetLocalTopology(std::vector<NicDesc> nics, std::vector<MrDesc> mrs = {});

    // Register callbacks before Start().
    void SetMessageHandler(MessageHandler handler);
    void SetPeerConnectedCallback(PeerConnectedCallback cb);

    // Start listening on all configured `binds`.
    Status Start();
    void Stop();

    // Actual bound ports (in order of config_.binds; useful when port == 0).
    std::vector<uint16_t> BoundPorts() const;

    // Connect to a remote peer using a single Seed IP:port.
    // Performs HELLO/HELLO_ACK, discovers all peer NICs, and automatically establishes
    // redundant subflows across all matching local/remote NICs.
    Status ConnectPeer(const std::string& seed_ip,
                       uint16_t seed_port,
                       NodeId* peer_node_id_out,
                       std::vector<NicDesc>* peer_nics_out = nullptr);

    // Send a one-way message on the best healthy subflow.
    Status SendOneWay(NodeId peer_id,
                      CtrlOpcode opcode,
                      const std::vector<uint8_t>& payload,
                      uint64_t corr_id = 0);

    // Broadcast a critical message simultaneously across ALL healthy subflows of `peer_id`.
    // Receiver deduplicates by (src_node_id, msg_seq) and delivers it exactly once.
    Status SendBroadcast(NodeId peer_id,
                         CtrlOpcode opcode,
                         const std::vector<uint8_t>& payload);

    // Broadcast a critical message to ALL connected peers across all healthy subflows.
    void BroadcastToAllPeers(CtrlOpcode opcode, const std::vector<uint8_t>& payload);

    // Synchronous request-response RPC over TcpBond with automatic subflow failover.
    Status SendRequest(NodeId peer_id,
                       CtrlOpcode req_opcode,
                       const std::vector<uint8_t>& req_payload,
                       CtrlOpcode* resp_opcode_out,
                       std::vector<uint8_t>* resp_payload_out,
                       uint32_t timeout_ms = 2000);

    // Send a response matching a received request's `corr_id`.
    Status SendResponse(NodeId peer_id,
                        CtrlOpcode resp_opcode,
                        uint64_t corr_id,
                        const std::vector<uint8_t>& resp_payload);

    // Diagnostics / testing hooks.
    bool GetPeerSnapshot(NodeId peer_id, PeerSnapshot* out) const;
    std::vector<NodeId> ConnectedPeers() const;

    // Test-only fault injection: forcibly close one subflow belonging to `local_nic_id`.
    size_t DropSubflowsForLocalNicForTest(NodeId peer_id, NicId local_nic_id);

    // Proactively retire subflows bound to a failed local NIC or failed remote IP so
    // subsequent broadcasts/RPCs route exclusively over surviving subflows with zero send-buffer stall.
    void RetireSubflowsForFault(int local_nic_id, const std::string& remote_ip);
    void UpdateRemoteNicState(NodeId peer_id, const NicDesc& desc);
    void ReplenishAllSubflows();

private:
    struct Subflow {
        int fd = -1;
        NicId local_nic_id = 0;
        std::string local_eth;
        std::string local_ip;
        std::string remote_ip;
        uint16_t remote_port = 0;
        std::atomic<bool> alive{true};
        std::mutex write_mu;
        std::thread reader_thread;
    };

    struct PeerBond {
        NodeId peer_node_id = 0;
        std::atomic<uint64_t> next_msg_seq{1};

        std::mutex dial_mu;
        mutable std::mutex mu;
        std::vector<NicDesc> remote_nics;
        std::vector<MrDesc> remote_mrs;
        std::vector<TcpBindSpec> remote_tcp_binds;
        std::vector<std::shared_ptr<Subflow>> subflows;

        // Bounded deduplication state for multi-subflow broadcasts.
        std::unordered_set<uint64_t> seen_seqs;
        std::deque<uint64_t> seen_order;
    };

    struct PendingRpc {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        CtrlOpcode resp_opcode = CtrlOpcode::kHeartbeat;
        std::vector<uint8_t> resp_payload;
    };

    void AcceptLoop(size_t listener_idx, int listen_fd);
    void HandleAcceptedSocket(size_t listener_idx, int fd);
    void SubflowReadLoop(std::shared_ptr<PeerBond> peer, std::shared_ptr<Subflow> sf);

    HelloMsg BuildLocalHello() const;
    std::shared_ptr<PeerBond> GetOrCreatePeer(NodeId peer_id);
    std::shared_ptr<PeerBond> FindPeer(NodeId peer_id) const;
    void AttachSubflow(const std::shared_ptr<PeerBond>& peer,
                       const std::shared_ptr<Subflow>& sf,
                       const HelloMsg& remote_hello);
    void EstablishRedundantSubflows(const std::shared_ptr<PeerBond>& peer,
                                    const std::string& seed_ip,
                                    uint16_t seed_port);

    Status SendFrameOnSubflow(const std::shared_ptr<Subflow>& sf,
                              const CtrlHeader& hdr,
                              const std::vector<uint8_t>& payload);
    Status SendBroadcastWithCorr(NodeId peer_id,
                                 CtrlOpcode opcode,
                                 const std::vector<uint8_t>& payload,
                                 uint64_t corr_id);
    Status DialSubflow(const TcpBindSpec* bind_spec,
                       const std::string& remote_ip,
                       uint16_t remote_port,
                       int* fd_out,
                       uint32_t timeout_override_ms = 0);
    bool RecordMsgSeqIfNew(const std::shared_ptr<PeerBond>& peer, uint64_t msg_seq);
    void DispatchMessage(const ControlMessage& msg);

    ControlMuxConfig config_;

    mutable std::mutex topo_mu_;
    std::vector<NicDesc> local_nics_;
    std::vector<MrDesc> local_mrs_;

    mutable std::mutex cb_mu_;
    MessageHandler msg_handler_;
    PeerConnectedCallback peer_cb_;

    std::atomic<bool> running_{false};
    std::vector<int> listen_fds_;
    std::vector<uint16_t> bound_ports_;
    std::vector<std::thread> accept_threads_;

    mutable std::mutex peers_mu_;
    std::unordered_map<NodeId, std::shared_ptr<PeerBond>> peers_;

    std::atomic<uint64_t> next_corr_id_{1};
    std::mutex rpc_mu_;
    std::unordered_map<uint64_t, std::shared_ptr<PendingRpc>> pending_rpcs_;
};

}  // namespace core
}  // namespace raid
