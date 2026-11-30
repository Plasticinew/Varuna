#include "raid/core/tcp_bond.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace raid {
namespace core {

namespace {

constexpr size_t kMaxDedupeWindow = 4096;

uint64_t SteadyNowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

void ConfigureConnectedSocket(int fd, uint32_t tcp_user_timeout_ms) {
    int one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef TCP_USER_TIMEOUT
    if (tcp_user_timeout_ms > 0) {
        unsigned int ut = tcp_user_timeout_ms;
        (void)::setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &ut, sizeof(ut));
    }
#else
    (void)tcp_user_timeout_ms;
#endif
    // Prevent a dead subflow with a full send buffer from stalling multi-subflow broadcasts.
    timeval snd_tv{};
    snd_tv.tv_sec = 0;
    snd_tv.tv_usec = 100 * 1000;
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
}

Status SendAllFd(int fd, const void* buf, size_t len) {
    const auto* p = static_cast<const uint8_t*>(buf);
    size_t sent = 0;
    while (sent < len) {
        const ssize_t n = ::send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return Status::TransportError("TCP send failed: " + std::string(std::strerror(errno)));
    }
    return Status::Ok();
}

Status RecvAllFd(int fd, void* buf, size_t len) {
    auto* p = static_cast<uint8_t*>(buf);
    size_t recvd = 0;
    while (recvd < len) {
        const ssize_t n = ::recv(fd, p + recvd, len - recvd, 0);
        if (n > 0) {
            recvd += static_cast<size_t>(n);
            continue;
        }
        if (n == 0) {
            return Status::NotConnected("Peer closed TCP subflow");
        }
        if (errno == EINTR) {
            continue;
        }
        return Status::TransportError("TCP recv failed: " + std::string(std::strerror(errno)));
    }
    return Status::Ok();
}

Status RecvFrameFd(int fd, CtrlHeader* hdr_out, std::vector<uint8_t>* payload_out) {
    Status st = RecvAllFd(fd, hdr_out, sizeof(CtrlHeader));
    if (!st.ok()) {
        return st;
    }
    if (hdr_out->magic != kCtrlMagic) {
        return Status::TransportError("Invalid ControlMux frame magic");
    }
    if (hdr_out->payload_len > kMaxCtrlPayloadBytes) {
        return Status::TransportError("ControlMux frame payload exceeds limit");
    }
    payload_out->resize(hdr_out->payload_len);
    if (hdr_out->payload_len > 0) {
        st = RecvAllFd(fd, payload_out->data(), hdr_out->payload_len);
        if (!st.ok()) {
            return st;
        }
    }
#ifdef TCP_QUICKACK
    int one = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
#endif
    return Status::Ok();
}

Status SendFrameFd(int fd, const CtrlHeader& hdr, const std::vector<uint8_t>& payload) {
    if (payload.empty()) {
        return SendAllFd(fd, &hdr, sizeof(hdr));
    }
    if (payload.size() <= 4096) {
        uint8_t stack_buf[sizeof(CtrlHeader) + 4096];
        std::memcpy(stack_buf, &hdr, sizeof(hdr));
        std::memcpy(stack_buf + sizeof(hdr), payload.data(), payload.size());
        return SendAllFd(fd, stack_buf, sizeof(hdr) + payload.size());
    }
    Status st = SendAllFd(fd, &hdr, sizeof(hdr));
    if (!st.ok()) {
        return st;
    }
    return SendAllFd(fd, payload.data(), payload.size());
}

bool IsResponseOpcode(CtrlOpcode op) {
    return op == CtrlOpcode::kHelloAck || op == CtrlOpcode::kHeartbeatAck ||
           op == CtrlOpcode::kNicEventAck || op == CtrlOpcode::kQpOpenResp ||
           op == CtrlOpcode::kQpFenceAck || op == CtrlOpcode::kQpFenceBatchAck ||
           op == CtrlOpcode::kTcpRmaResp;
}

}  // namespace

ControlMux::ControlMux(ControlMuxConfig config) : config_(std::move(config)) {}

ControlMux::~ControlMux() { Stop(); }

void ControlMux::SetLocalTopology(std::vector<NicDesc> nics, std::vector<MrDesc> mrs) {
    std::lock_guard<std::mutex> lock(topo_mu_);
    local_nics_ = std::move(nics);
    local_mrs_ = std::move(mrs);
}

void ControlMux::SetMessageHandler(MessageHandler handler) {
    std::lock_guard<std::mutex> lock(cb_mu_);
    msg_handler_ = std::move(handler);
}

void ControlMux::SetPeerConnectedCallback(PeerConnectedCallback cb) {
    std::lock_guard<std::mutex> lock(cb_mu_);
    peer_cb_ = std::move(cb);
}

HelloMsg ControlMux::BuildLocalHello() const {
    HelloMsg msg{};
    msg.node_id = config_.node_id;
    std::lock_guard<std::mutex> lock(topo_mu_);
    msg.nics = local_nics_;
    msg.mrs = local_mrs_;
    // Ensure advertised ctrl_ports reflect actual bound ports when port==0 was used.
    for (auto& nic : msg.nics) {
        if (nic.ctrl_port == 0) {
            for (size_t i = 0; i < config_.binds.size() && i < bound_ports_.size(); ++i) {
                if (config_.binds[i].nic_id == nic.nic_id || config_.binds[i].ip == nic.ip) {
                    nic.ctrl_port = bound_ports_[i];
                    break;
                }
            }
        }
    }
    msg.tcp_binds = config_.binds;
    for (size_t i = 0; i < msg.tcp_binds.size() && i < bound_ports_.size(); ++i) {
        if (msg.tcp_binds[i].port == 0) {
            msg.tcp_binds[i].port = bound_ports_[i];
        }
    }
    return msg;
}

Status ControlMux::Start() {
    if (running_.exchange(true)) {
        return Status::Ok();
    }
    if (config_.binds.empty()) {
        running_.store(false);
        return Status::InvalidArgument("ControlMux::Start requires at least one TcpBindSpec");
    }

    listen_fds_.clear();
    bound_ports_.clear();

    for (size_t i = 0; i < config_.binds.size(); ++i) {
        const auto& spec = config_.binds[i];
        if (IsForbiddenControlIp(spec.ip)) {
            Stop();
            return Status::InvalidArgument("Refusing to bind ControlMux on forbidden IP: " + spec.ip);
        }

        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            Stop();
            return Status::TransportError("socket() failed: " + std::string(std::strerror(errno)));
        }

        int one = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (!spec.eth_name.empty()) {
            // Best-effort physical interface pin (succeeds with CAP_NET_RAW, harmless otherwise).
            (void)::setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE,
                               spec.eth_name.c_str(),
                               static_cast<socklen_t>(spec.eth_name.size() + 1));
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(spec.port);
        if (::inet_pton(AF_INET, spec.ip.c_str(), &addr.sin_addr) != 1) {
            ::close(fd);
            Stop();
            return Status::InvalidArgument("Invalid IPv4 bind address: " + spec.ip);
        }

        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            const std::string err = std::strerror(errno);
            ::close(fd);
            Stop();
            return Status::TransportError("bind(" + spec.ip + ":" + std::to_string(spec.port) +
                                          ") failed: " + err);
        }

        if (::listen(fd, 128) != 0) {
            const std::string err = std::strerror(errno);
            ::close(fd);
            Stop();
            return Status::TransportError("listen() failed: " + err);
        }

        sockaddr_in actual{};
        socklen_t alen = sizeof(actual);
        uint16_t actual_port = spec.port;
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&actual), &alen) == 0) {
            actual_port = ntohs(actual.sin_port);
        }

        listen_fds_.push_back(fd);
        bound_ports_.push_back(actual_port);
    }

    for (size_t i = 0; i < listen_fds_.size(); ++i) {
        accept_threads_.emplace_back(&ControlMux::AcceptLoop, this, i, listen_fds_[i]);
    }
    return Status::Ok();
}

void ControlMux::Stop() {
    running_.store(false);

    for (int fd : listen_fds_) {
        if (fd >= 0) {
            ::shutdown(fd, SHUT_RDWR);
            ::close(fd);
        }
    }
    listen_fds_.clear();

    for (auto& t : accept_threads_) {
        if (t.joinable()) {
            t.join();
        }
    }
    accept_threads_.clear();

    std::vector<std::shared_ptr<PeerBond>> all_peers;
    {
        std::lock_guard<std::mutex> lock(peers_mu_);
        for (auto& kv : peers_) {
            all_peers.push_back(kv.second);
        }
        peers_.clear();
    }

    for (auto& peer : all_peers) {
        std::vector<std::shared_ptr<Subflow>> sfs;
        {
            std::lock_guard<std::mutex> lock(peer->mu);
            sfs = peer->subflows;
        }
        for (auto& sf : sfs) {
            sf->alive.store(false);
            if (sf->fd >= 0) {
                ::shutdown(sf->fd, SHUT_RDWR);
            }
        }
        for (auto& sf : sfs) {
            if (sf->reader_thread.joinable()) {
                sf->reader_thread.join();
            }
            if (sf->fd >= 0) {
                ::close(sf->fd);
                sf->fd = -1;
            }
        }
    }
}

std::vector<uint16_t> ControlMux::BoundPorts() const { return bound_ports_; }

void ControlMux::AcceptLoop(size_t listener_idx, int listen_fd) {
    while (running_.load()) {
        sockaddr_in peer_addr{};
        socklen_t plen = sizeof(peer_addr);
        int client_fd = ::accept(listen_fd, reinterpret_cast<sockaddr*>(&peer_addr), &plen);
        if (client_fd < 0) {
            if (!running_.load()) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        HandleAcceptedSocket(listener_idx, client_fd);
    }
}

void ControlMux::HandleAcceptedSocket(size_t listener_idx, int fd) {
    ConfigureConnectedSocket(fd, config_.tcp_user_timeout_ms);

    timeval tv{};
    tv.tv_sec = static_cast<time_t>(config_.connect_timeout_ms / 1000);
    tv.tv_usec = static_cast<suseconds_t>((config_.connect_timeout_ms % 1000) * 1000);
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    CtrlHeader hdr{};
    std::vector<uint8_t> payload;
    Status st = RecvFrameFd(fd, &hdr, &payload);
    if (!st.ok() || static_cast<CtrlOpcode>(hdr.opcode) != CtrlOpcode::kHello) {
        ::close(fd);
        return;
    }

    HelloMsg remote_hello{};
    if (!DecodeHello(payload.data(), payload.size(), &remote_hello).ok()) {
        ::close(fd);
        return;
    }

    // Clear receive timeout now that the subflow is entering long-lived blocking read mode.
    timeval no_tv{};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &no_tv, sizeof(no_tv));

    const HelloMsg local_hello = BuildLocalHello();
    const std::vector<uint8_t> ack_payload = EncodeHello(local_hello);

    CtrlHeader ack_hdr{};
    ack_hdr.magic = kCtrlMagic;
    ack_hdr.opcode = static_cast<uint16_t>(CtrlOpcode::kHelloAck);
    ack_hdr.flags = kCtrlFlagNone;
    ack_hdr.payload_len = static_cast<uint32_t>(ack_payload.size());
    ack_hdr.src_node_id = config_.node_id;
    ack_hdr.msg_seq = 0;
    ack_hdr.corr_id = hdr.corr_id;

    if (!SendFrameFd(fd, ack_hdr, ack_payload).ok()) {
        ::close(fd);
        return;
    }

    auto peer = GetOrCreatePeer(remote_hello.node_id);
    auto sf = std::make_shared<Subflow>();
    sf->fd = fd;
    if (listener_idx < config_.binds.size()) {
        sf->local_nic_id = config_.binds[listener_idx].nic_id;
        sf->local_eth = config_.binds[listener_idx].eth_name;
        sf->local_ip = config_.binds[listener_idx].ip;
    }
    sockaddr_in raddr{};
    socklen_t rlen = sizeof(raddr);
    if (::getpeername(fd, reinterpret_cast<sockaddr*>(&raddr), &rlen) == 0) {
        char ipbuf[INET_ADDRSTRLEN]{};
        if (::inet_ntop(AF_INET, &raddr.sin_addr, ipbuf, sizeof(ipbuf)) != nullptr) {
            sf->remote_ip = ipbuf;
        }
        sf->remote_port = ntohs(raddr.sin_port);
    }

    AttachSubflow(peer, sf, remote_hello);
}

Status ControlMux::DialSubflow(const TcpBindSpec* bind_spec,
                               const std::string& remote_ip,
                               uint16_t remote_port,
                               int* fd_out,
                               uint32_t timeout_override_ms) {
    if (IsForbiddenControlIp(remote_ip) || remote_port == 0) {
        return Status::InvalidArgument("Forbidden or invalid remote control endpoint: " +
                                       remote_ip + ":" + std::to_string(remote_port));
    }

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return Status::TransportError("socket() failed: " + std::string(std::strerror(errno)));
    }

    int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    if (bind_spec != nullptr) {
        if (!bind_spec->eth_name.empty()) {
            (void)::setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE,
                               bind_spec->eth_name.c_str(),
                               static_cast<socklen_t>(bind_spec->eth_name.size() + 1));
        }
        if (!bind_spec->ip.empty()) {
            if (IsForbiddenControlIp(bind_spec->ip)) {
                ::close(fd);
                return Status::InvalidArgument("Forbidden local bind IP: " + bind_spec->ip);
            }
            sockaddr_in laddr{};
            laddr.sin_family = AF_INET;
            laddr.sin_port = 0;  // Ephemeral source port
            if (::inet_pton(AF_INET, bind_spec->ip.c_str(), &laddr.sin_addr) == 1) {
                (void)::bind(fd, reinterpret_cast<sockaddr*>(&laddr), sizeof(laddr));
            }
        }
    }

    sockaddr_in raddr{};
    raddr.sin_family = AF_INET;
    raddr.sin_port = htons(remote_port);
    if (::inet_pton(AF_INET, remote_ip.c_str(), &raddr.sin_addr) != 1) {
        ::close(fd);
        return Status::InvalidArgument("Invalid remote IPv4 address: " + remote_ip);
    }

    const int orig_flags = ::fcntl(fd, F_GETFL, 0);
    if (orig_flags >= 0) {
        (void)::fcntl(fd, F_SETFL, orig_flags | O_NONBLOCK);
    }

    int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&raddr), sizeof(raddr));
    if (rc < 0 && errno != EINPROGRESS) {
        const std::string err = std::strerror(errno);
        ::close(fd);
        return Status::TransportError("connect(" + remote_ip + ":" + std::to_string(remote_port) +
                                      ") failed: " + err);
    }

    if (rc < 0) {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        const uint32_t eff_ms =
            timeout_override_ms > 0 ? timeout_override_ms : config_.connect_timeout_ms;
        const int wait_ms = eff_ms > 0 ? static_cast<int>(eff_ms) : 2000;
        const int prc = ::poll(&pfd, 1, wait_ms);
        if (prc <= 0) {
            ::close(fd);
            return prc == 0 ? Status::Timeout("TCP connect timed out to " + remote_ip)
                            : Status::TransportError("poll() failed during connect");
        }
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
            ::close(fd);
            return Status::TransportError("connect() SO_ERROR=" + std::string(std::strerror(so_err)));
        }
    }

    if (orig_flags >= 0) {
        (void)::fcntl(fd, F_SETFL, orig_flags);
    }
    ConfigureConnectedSocket(fd, config_.tcp_user_timeout_ms);
    *fd_out = fd;
    return Status::Ok();
}

Status ControlMux::ConnectPeer(const std::string& seed_ip,
                               uint16_t seed_port,
                               NodeId* peer_node_id_out,
                               std::vector<NicDesc>* peer_nics_out) {
    if (IsForbiddenControlIp(seed_ip) || seed_port == 0) {
        return Status::InvalidArgument("Forbidden or invalid seed endpoint");
    }

    int fd = -1;
    const TcpBindSpec* chosen_bind = nullptr;
    Status dial_st = Status::NotConnected("No local bind succeeded");

    if (config_.binds.empty()) {
        dial_st = DialSubflow(nullptr, seed_ip, seed_port, &fd);
    } else {
        const uint32_t per_bind_ms = config_.binds.size() > 1 ? 350 : config_.connect_timeout_ms;
        for (const auto& b : config_.binds) {
            dial_st = DialSubflow(&b, seed_ip, seed_port, &fd, per_bind_ms);
            if (dial_st.ok()) {
                chosen_bind = &b;
                break;
            }
        }
    }
    if (!dial_st.ok()) {
        return dial_st;
    }

    const HelloMsg local_hello = BuildLocalHello();
    const std::vector<uint8_t> req_payload = EncodeHello(local_hello);

    CtrlHeader hdr{};
    hdr.magic = kCtrlMagic;
    hdr.opcode = static_cast<uint16_t>(CtrlOpcode::kHello);
    hdr.flags = kCtrlFlagNone;
    hdr.payload_len = static_cast<uint32_t>(req_payload.size());
    hdr.src_node_id = config_.node_id;
    hdr.msg_seq = 0;
    hdr.corr_id = next_corr_id_.fetch_add(1);

    Status st = SendFrameFd(fd, hdr, req_payload);
    if (!st.ok()) {
        ::close(fd);
        return st;
    }

    timeval tv{};
    tv.tv_sec = static_cast<time_t>(config_.connect_timeout_ms / 1000);
    tv.tv_usec = static_cast<suseconds_t>((config_.connect_timeout_ms % 1000) * 1000);
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    CtrlHeader resp_hdr{};
    std::vector<uint8_t> resp_payload;
    st = RecvFrameFd(fd, &resp_hdr, &resp_payload);
    if (!st.ok() || static_cast<CtrlOpcode>(resp_hdr.opcode) != CtrlOpcode::kHelloAck) {
        ::close(fd);
        return st.ok() ? Status::TransportError("Expected kHelloAck") : st;
    }

    timeval no_tv{};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &no_tv, sizeof(no_tv));

    HelloMsg remote_hello{};
    st = DecodeHello(resp_payload.data(), resp_payload.size(), &remote_hello);
    if (!st.ok()) {
        ::close(fd);
        return st;
    }

    auto peer = GetOrCreatePeer(remote_hello.node_id);
    auto sf = std::make_shared<Subflow>();
    sf->fd = fd;
    if (chosen_bind != nullptr) {
        sf->local_nic_id = chosen_bind->nic_id;
        sf->local_eth = chosen_bind->eth_name;
        sf->local_ip = chosen_bind->ip;
    }
    sf->remote_ip = seed_ip;
    sf->remote_port = seed_port;

    AttachSubflow(peer, sf, remote_hello);
    EstablishRedundantSubflows(peer, seed_ip, seed_port);

    if (peer_node_id_out != nullptr) {
        *peer_node_id_out = remote_hello.node_id;
    }
    if (peer_nics_out != nullptr) {
        *peer_nics_out = remote_hello.nics;
    }
    return Status::Ok();
}

void ControlMux::EstablishRedundantSubflows(const std::shared_ptr<PeerBond>& peer,
                                            const std::string& /*seed_ip*/,
                                            uint16_t /*seed_port*/) {
    if (!peer || !running_.load()) {
        return;
    }
    std::lock_guard<std::mutex> dial_lock(peer->dial_mu);

    std::vector<NicDesc> remote_nics;
    std::vector<TcpBindSpec> remote_binds;
    std::unordered_set<std::string> existing_pairs;
    std::unordered_set<std::string> covered_local_binds;
    std::unordered_set<std::string> covered_remote_eps;
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        remote_nics = peer->remote_nics;
        remote_binds = peer->remote_tcp_binds;
        for (const auto& sf : peer->subflows) {
            if (sf->alive.load()) {
                const std::string l_key = std::to_string(sf->local_nic_id) + ":" + sf->local_ip;
                const std::string r_ep = sf->remote_ip + ":" + std::to_string(sf->remote_port);
                existing_pairs.insert(l_key + "->" + r_ep);
                covered_local_binds.insert(l_key);
                covered_remote_eps.insert(r_ep);
            }
        }
    }

    // Merge TCP-only binds from remote_binds into candidate endpoints so multi-NIC TCP Bond
    // works even when fewer RDMA NICs (or 0 RDMA NICs) are configured!
    for (const auto& rb : remote_binds) {
        if (rb.ip.empty() || rb.port == 0) continue;
        bool already = false;
        for (const auto& rn : remote_nics) {
            if (rn.ip == rb.ip && rn.ctrl_port == rb.port) {
                already = true;
                break;
            }
        }
        if (!already) {
            NicDesc synth{};
            synth.nic_id = rb.nic_id;
            synth.rail_id = static_cast<RailId>(rb.nic_id);
            synth.eth_name = rb.eth_name;
            synth.ip = rb.ip;
            synth.ctrl_port = rb.port;
            synth.state = NicState::kUp;
            remote_nics.push_back(std::move(synth));
        }
    }

    if (remote_nics.empty() || config_.binds.empty()) {
        return;
    }

    std::vector<NicDesc> local_nics;
    {
        std::lock_guard<std::mutex> lock(topo_mu_);
        local_nics = local_nics_;
    }

    auto is_local_bind_down = [&](const TcpBindSpec& b) -> bool {
        for (const auto& ln : local_nics) {
            if ((!b.ip.empty() && ln.ip == b.ip) || ln.nic_id == b.nic_id) {
                return ln.state == NicState::kDown;
            }
        }
        return false;
    };

    auto find_local_rail = [&](const TcpBindSpec& b) -> RailId {
        for (const auto& ln : local_nics) {
            if (ln.nic_id == b.nic_id || (!b.ip.empty() && ln.ip == b.ip)) {
                return ln.rail_id;
            }
        }
        return static_cast<RailId>(b.nic_id);
    };

    // Ensure every healthy local bind has an independent TCP subflow, preferring healthy
    // matching-rail remote NICs first and automatically dialing cross-NIC paths on faults!
    for (size_t i = 0; i < config_.binds.size(); ++i) {
        const auto& b = config_.binds[i];
        const std::string l_key = std::to_string(b.nic_id) + ":" + b.ip;
        if (covered_local_binds.count(l_key) > 0 || is_local_bind_down(b)) {
            continue;
        }
        const RailId b_rail = find_local_rail(b);

        std::vector<const NicDesc*> ordered_targets;
        for (int pass = 0; pass < 4; ++pass) {
            for (const auto& rnic : remote_nics) {
                if (rnic.ip.empty() || rnic.ctrl_port == 0) continue;
                const bool r_up = (rnic.state != NicState::kDown);
                if (pass < 3 && !r_up) continue;
                const std::string r_ep = rnic.ip + ":" + std::to_string(rnic.ctrl_port);
                const bool unused_remote = (covered_remote_eps.count(r_ep) == 0);
                const bool match_rail = (rnic.rail_id == b_rail);
                const bool ok = (pass == 0 && match_rail && unused_remote) ||
                                (pass == 1 && (match_rail || unused_remote)) ||
                                (pass == 2) || (pass == 3);
                if (!ok) continue;
                bool dup = false;
                for (const auto* existing : ordered_targets) {
                    if (existing == &rnic) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) ordered_targets.push_back(&rnic);
            }
        }

        for (const NicDesc* target : ordered_targets) {
            const std::string r_ep = target->ip + ":" + std::to_string(target->ctrl_port);
            const std::string key = l_key + "->" + r_ep;
            if (existing_pairs.count(key) > 0) {
                continue;
            }

            int fd = -1;
            if (!DialSubflow(&b, target->ip, target->ctrl_port, &fd, 250).ok()) {
                continue;
            }

            const HelloMsg local_hello = BuildLocalHello();
            const std::vector<uint8_t> req_payload = EncodeHello(local_hello);
            CtrlHeader hdr{};
            hdr.magic = kCtrlMagic;
            hdr.opcode = static_cast<uint16_t>(CtrlOpcode::kHello);
            hdr.flags = kCtrlFlagNone;
            hdr.payload_len = static_cast<uint32_t>(req_payload.size());
            hdr.src_node_id = config_.node_id;
            hdr.msg_seq = 0;
            hdr.corr_id = next_corr_id_.fetch_add(1);

            if (!SendFrameFd(fd, hdr, req_payload).ok()) {
                ::close(fd);
                continue;
            }

            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 300 * 1000;
            (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

            CtrlHeader resp_hdr{};
            std::vector<uint8_t> resp_payload;
            HelloMsg remote_hello{};
            if (!RecvFrameFd(fd, &resp_hdr, &resp_payload).ok() ||
                static_cast<CtrlOpcode>(resp_hdr.opcode) != CtrlOpcode::kHelloAck ||
                !DecodeHello(resp_payload.data(), resp_payload.size(), &remote_hello).ok()) {
                ::close(fd);
                continue;
            }

            timeval no_tv{};
            (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &no_tv, sizeof(no_tv));

            auto sf = std::make_shared<Subflow>();
            sf->fd = fd;
            sf->local_nic_id = b.nic_id;
            sf->local_eth = b.eth_name;
            sf->local_ip = b.ip;
            sf->remote_ip = target->ip;
            sf->remote_port = target->ctrl_port;
            AttachSubflow(peer, sf, remote_hello);
            existing_pairs.insert(key);
            covered_local_binds.insert(l_key);
            covered_remote_eps.insert(r_ep);
            break;
        }
    }
}

std::shared_ptr<ControlMux::PeerBond> ControlMux::GetOrCreatePeer(NodeId peer_id) {
    std::lock_guard<std::mutex> lock(peers_mu_);
    auto it = peers_.find(peer_id);
    if (it != peers_.end()) {
        return it->second;
    }
    auto peer = std::make_shared<PeerBond>();
    peer->peer_node_id = peer_id;
    peers_[peer_id] = peer;
    return peer;
}

std::shared_ptr<ControlMux::PeerBond> ControlMux::FindPeer(NodeId peer_id) const {
    std::lock_guard<std::mutex> lock(peers_mu_);
    auto it = peers_.find(peer_id);
    return it == peers_.end() ? nullptr : it->second;
}

void ControlMux::AttachSubflow(const std::shared_ptr<PeerBond>& peer,
                               const std::shared_ptr<Subflow>& sf,
                               const HelloMsg& remote_hello) {
    PeerSnapshot snap{};
    bool notify = false;
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        if (!remote_hello.nics.empty()) {
            peer->remote_nics = remote_hello.nics;
        }
        if (!remote_hello.mrs.empty()) {
            peer->remote_mrs = remote_hello.mrs;
        }
        if (!remote_hello.tcp_binds.empty()) {
            peer->remote_tcp_binds = remote_hello.tcp_binds;
        }
        sf->reader_thread = std::thread(&ControlMux::SubflowReadLoop, this, peer, sf);
        peer->subflows.push_back(sf);

        snap.peer_node_id = peer->peer_node_id;
        snap.remote_nics = peer->remote_nics;
        snap.remote_mrs = peer->remote_mrs;
        for (const auto& s : peer->subflows) {
            if (s->alive.load()) {
                snap.active_subflows++;
            }
        }
        notify = true;
    }

    if (notify) {
        PeerConnectedCallback cb;
        {
            std::lock_guard<std::mutex> lock(cb_mu_);
            cb = peer_cb_;
        }
        if (cb) {
            cb(snap);
        }
    }
}

bool ControlMux::RecordMsgSeqIfNew(const std::shared_ptr<PeerBond>& peer, uint64_t msg_seq) {
    if (msg_seq == 0) {
        return true;
    }
    std::lock_guard<std::mutex> lock(peer->mu);
    if (peer->seen_seqs.count(msg_seq) > 0) {
        return false;
    }
    peer->seen_seqs.insert(msg_seq);
    peer->seen_order.push_back(msg_seq);
    while (peer->seen_order.size() > kMaxDedupeWindow) {
        peer->seen_seqs.erase(peer->seen_order.front());
        peer->seen_order.pop_front();
    }
    return true;
}

void ControlMux::SubflowReadLoop(std::shared_ptr<PeerBond> peer, std::shared_ptr<Subflow> sf) {
    while (running_.load() && sf->alive.load()) {
        CtrlHeader hdr{};
        std::vector<uint8_t> payload;
        Status st = RecvFrameFd(sf->fd, &hdr, &payload);
        if (!st.ok()) {
            break;
        }

        if (!RecordMsgSeqIfNew(peer, hdr.msg_seq)) {
            // Duplicate copy of a multi-subflow broadcast: drop silently.
            continue;
        }

        ControlMessage msg{};
        msg.src_node_id = hdr.src_node_id;
        msg.opcode = static_cast<CtrlOpcode>(hdr.opcode);
        msg.flags = hdr.flags;
        msg.msg_seq = hdr.msg_seq;
        msg.corr_id = hdr.corr_id;
        msg.recv_steady_ns = SteadyNowNs();
        msg.payload = std::move(payload);

        DispatchMessage(msg);
    }
    sf->alive.store(false);
}

void ControlMux::DispatchMessage(const ControlMessage& msg) {
    // Route RPC responses directly to waiting SendRequest callers.
    if (msg.corr_id != 0 && IsResponseOpcode(msg.opcode)) {
        std::shared_ptr<PendingRpc> pending;
        {
            std::lock_guard<std::mutex> lock(rpc_mu_);
            auto it = pending_rpcs_.find(msg.corr_id);
            if (it != pending_rpcs_.end()) {
                pending = it->second;
                pending_rpcs_.erase(it);
            }
        }
        if (pending) {
            {
                std::lock_guard<std::mutex> lock(pending->mu);
                pending->resp_opcode = msg.opcode;
                pending->resp_payload = msg.payload;
                pending->done = true;
            }
            pending->cv.notify_all();
            return;
        }
    }

    MessageHandler handler;
    {
        std::lock_guard<std::mutex> lock(cb_mu_);
        handler = msg_handler_;
    }
    if (handler) {
        handler(msg);
    }
}

Status ControlMux::SendFrameOnSubflow(const std::shared_ptr<Subflow>& sf,
                                      const CtrlHeader& hdr,
                                      const std::vector<uint8_t>& payload) {
    if (!sf || !sf->alive.load() || sf->fd < 0) {
        return Status::NotConnected("Subflow is not alive");
    }
    std::lock_guard<std::mutex> lock(sf->write_mu);
    if (!sf->alive.load() || sf->fd < 0) {
        return Status::NotConnected("Subflow closed before write");
    }
    Status st = SendFrameFd(sf->fd, hdr, payload);
    if (!st.ok()) {
        sf->alive.store(false);
        ::shutdown(sf->fd, SHUT_RDWR);
    }
    return st;
}

Status ControlMux::SendOneWay(NodeId peer_id,
                              CtrlOpcode opcode,
                              const std::vector<uint8_t>& payload,
                              uint64_t corr_id) {
    auto peer = FindPeer(peer_id);
    if (!peer) {
        return Status::NotConnected("Unknown peer node_id=" + std::to_string(peer_id));
    }

    std::vector<std::shared_ptr<Subflow>> sfs;
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        sfs = peer->subflows;
    }

    CtrlHeader hdr{};
    hdr.magic = kCtrlMagic;
    hdr.opcode = static_cast<uint16_t>(opcode);
    hdr.flags = kCtrlFlagNone;
    hdr.payload_len = static_cast<uint32_t>(payload.size());
    hdr.src_node_id = config_.node_id;
    hdr.msg_seq = peer->next_msg_seq.fetch_add(1);
    hdr.corr_id = corr_id;

    Status last_err = Status::NotConnected("No alive TCP subflow to peer");
    for (int retry = 0; retry < 2; ++retry) {
        for (const auto& sf : sfs) {
            if (!sf->alive.load()) {
                continue;
            }
            last_err = SendFrameOnSubflow(sf, hdr, payload);
            if (last_err.ok()) {
                return Status::Ok();
            }
        }
        if (retry == 0) {
            EstablishRedundantSubflows(peer, "", 0);
            std::lock_guard<std::mutex> lock(peer->mu);
            sfs = peer->subflows;
        }
    }
    return last_err;
}

Status ControlMux::SendBroadcast(NodeId peer_id,
                                 CtrlOpcode opcode,
                                 const std::vector<uint8_t>& payload) {
    return SendBroadcastWithCorr(peer_id, opcode, payload, /*corr_id=*/0);
}

Status ControlMux::SendBroadcastWithCorr(NodeId peer_id,
                                         CtrlOpcode opcode,
                                         const std::vector<uint8_t>& payload,
                                         uint64_t corr_id) {
    auto peer = FindPeer(peer_id);
    if (!peer) {
        return Status::NotConnected("Unknown peer node_id=" + std::to_string(peer_id));
    }

    std::vector<std::shared_ptr<Subflow>> sfs;
    {
        std::lock_guard<std::mutex> lock(peer->mu);
        sfs = peer->subflows;
    }

    CtrlHeader hdr{};
    hdr.magic = kCtrlMagic;
    hdr.opcode = static_cast<uint16_t>(opcode);
    hdr.flags = kCtrlFlagBroadcast;
    hdr.payload_len = static_cast<uint32_t>(payload.size());
    hdr.src_node_id = config_.node_id;
    hdr.msg_seq = peer->next_msg_seq.fetch_add(1);
    hdr.corr_id = corr_id;

    size_t sent_ok = 0;
    Status last_err = Status::NotConnected("No alive TCP subflow to peer");
    for (int retry = 0; retry < 2 && sent_ok == 0; ++retry) {
        for (const auto& sf : sfs) {
            if (!sf->alive.load()) {
                continue;
            }
            Status st = SendFrameOnSubflow(sf, hdr, payload);
            if (st.ok()) {
                ++sent_ok;
            } else {
                last_err = st;
            }
        }
        if (sent_ok == 0 && retry == 0) {
            EstablishRedundantSubflows(peer, "", 0);
            std::lock_guard<std::mutex> lock(peer->mu);
            sfs = peer->subflows;
        }
    }
    return sent_ok > 0 ? Status::Ok() : last_err;
}

void ControlMux::BroadcastToAllPeers(CtrlOpcode opcode, const std::vector<uint8_t>& payload) {
    const auto peers = ConnectedPeers();
    for (NodeId pid : peers) {
        (void)SendBroadcast(pid, opcode, payload);
    }
}

Status ControlMux::SendRequest(NodeId peer_id,
                               CtrlOpcode req_opcode,
                               const std::vector<uint8_t>& req_payload,
                               CtrlOpcode* resp_opcode_out,
                               std::vector<uint8_t>* resp_payload_out,
                               uint32_t timeout_ms) {
    const uint64_t corr_id = next_corr_id_.fetch_add(1);
    auto pending = std::make_shared<PendingRpc>();
    {
        std::lock_guard<std::mutex> lock(rpc_mu_);
        pending_rpcs_[corr_id] = pending;
    }

    // Broadcast control RPCs over all alive subflows with a single msg_seq:
    // receiver deduplicates to execute strictly once, while any dead/half-open subflow
    // cannot stall the RPC!
    Status send_st = SendBroadcastWithCorr(peer_id, req_opcode, req_payload, corr_id);
    if (!send_st.ok()) {
        std::lock_guard<std::mutex> lock(rpc_mu_);
        pending_rpcs_.erase(corr_id);
        return send_st;
    }

    std::unique_lock<std::mutex> lock(pending->mu);
    const bool ok = pending->cv.wait_for(
        lock, std::chrono::milliseconds(timeout_ms), [&]() { return pending->done; });
    if (!ok) {
        lock.unlock();
        std::lock_guard<std::mutex> rlock(rpc_mu_);
        pending_rpcs_.erase(corr_id);
        return Status::Timeout("ControlMux SendRequest timed out");
    }

    if (resp_opcode_out != nullptr) {
        *resp_opcode_out = pending->resp_opcode;
    }
    if (resp_payload_out != nullptr) {
        *resp_payload_out = std::move(pending->resp_payload);
    }
    return Status::Ok();
}

Status ControlMux::SendResponse(NodeId peer_id,
                                CtrlOpcode resp_opcode,
                                uint64_t corr_id,
                                const std::vector<uint8_t>& resp_payload) {
    return SendBroadcastWithCorr(peer_id, resp_opcode, resp_payload, corr_id);
}

bool ControlMux::GetPeerSnapshot(NodeId peer_id, PeerSnapshot* out) const {
    auto peer = FindPeer(peer_id);
    if (!peer || out == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(peer->mu);
    out->peer_node_id = peer->peer_node_id;
    out->remote_nics = peer->remote_nics;
    out->remote_mrs = peer->remote_mrs;
    out->active_subflows = 0;
    for (const auto& sf : peer->subflows) {
        if (sf->alive.load()) {
            out->active_subflows++;
        }
    }
    return true;
}

std::vector<NodeId> ControlMux::ConnectedPeers() const {
    std::lock_guard<std::mutex> lock(peers_mu_);
    std::vector<NodeId> out;
    out.reserve(peers_.size());
    for (const auto& kv : peers_) {
        out.push_back(kv.first);
    }
    return out;
}

size_t ControlMux::DropSubflowsForLocalNicForTest(NodeId peer_id, NicId local_nic_id) {
    auto peer = FindPeer(peer_id);
    if (!peer) {
        return 0;
    }
    size_t dropped = 0;
    std::lock_guard<std::mutex> lock(peer->mu);
    for (auto& sf : peer->subflows) {
        if (sf->local_nic_id == local_nic_id && sf->alive.exchange(false)) {
            if (sf->fd >= 0) {
                ::shutdown(sf->fd, SHUT_RDWR);
            }
            ++dropped;
        }
    }
    return dropped;
}

void ControlMux::RetireSubflowsForFault(int local_nic_id, const std::string& remote_ip) {
    std::vector<std::shared_ptr<PeerBond>> peers;
    {
        std::lock_guard<std::mutex> lock(peers_mu_);
        for (const auto& kv : peers_) {
            peers.push_back(kv.second);
        }
    }
    for (const auto& peer : peers) {
        size_t alive_left = 0;
        {
            std::lock_guard<std::mutex> plock(peer->mu);
            for (auto& sf : peer->subflows) {
                const bool match_local =
                    (local_nic_id >= 0 && static_cast<int>(sf->local_nic_id) == local_nic_id);
                const bool match_remote = (!remote_ip.empty() && sf->remote_ip == remote_ip);
                if ((match_local || match_remote) && sf->alive.exchange(false)) {
                    if (sf->fd >= 0) {
                        ::shutdown(sf->fd, SHUT_RDWR);
                    }
                } else if (sf->alive.load()) {
                    ++alive_left;
                }
            }
        }
        if (alive_left == 0) {
            EstablishRedundantSubflows(peer, "", 0);
        }
    }
}

void ControlMux::UpdateRemoteNicState(NodeId peer_id, const NicDesc& desc) {
    auto peer = FindPeer(peer_id);
    if (!peer) return;
    std::lock_guard<std::mutex> lock(peer->mu);
    for (auto& rn : peer->remote_nics) {
        if (rn.nic_id == desc.nic_id || (!desc.ip.empty() && rn.ip == desc.ip)) {
            if (desc.epoch >= rn.epoch) {
                rn = desc;
            }
            return;
        }
    }
    peer->remote_nics.push_back(desc);
}

void ControlMux::ReplenishAllSubflows() {
    std::vector<std::shared_ptr<PeerBond>> peers;
    {
        std::lock_guard<std::mutex> lock(peers_mu_);
        for (const auto& kv : peers_) {
            peers.push_back(kv.second);
        }
    }
    for (const auto& peer : peers) {
        EstablishRedundantSubflows(peer, "", 0);
    }
}

}  // namespace core
}  // namespace raid
