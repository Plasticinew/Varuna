#include "raid/tcp_transport.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace raid {

namespace {

constexpr uint32_t kMaxTcpPayloadBytes = 64u * 1024u * 1024u;  // 64 MiB safety cap

Status ConfigureSocket(int fd, uint32_t timeout_ms) {
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));

    if (timeout_ms > 0) {
        timeval tv{};
        tv.tv_sec = static_cast<time_t>(timeout_ms / 1000);
        tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000) * 1000);
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    return Status::Ok();
}

Status SendAll(int fd, const void* buf, size_t len) {
    const auto* p = static_cast<const uint8_t*>(buf);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return Status::Timeout("TCP send timed out");
        }
        return Status::TransportError("TCP send failed: " + std::string(std::strerror(errno)));
    }
    return Status::Ok();
}

Status RecvAll(int fd, void* buf, size_t len) {
    auto* p = static_cast<uint8_t*>(buf);
    size_t recvd = 0;
    while (recvd < len) {
        ssize_t n = ::recv(fd, p + recvd, len - recvd, 0);
        if (n > 0) {
            recvd += static_cast<size_t>(n);
            continue;
        }
        if (n == 0) {
            return Status::NotConnected("TCP peer closed connection");
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return Status::Timeout("TCP recv timed out");
        }
        return Status::TransportError("TCP recv failed: " + std::string(std::strerror(errno)));
    }
    return Status::Ok();
}

int ConnectWithTimeout(const std::string& host, uint16_t port, uint32_t timeout_ms,
                       Status* err_out) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* res = nullptr;
    const std::string port_str = std::to_string(port);
    int gai = ::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
    if (gai != 0 || res == nullptr) {
        *err_out = Status::TransportError("getaddrinfo failed for " + host + ":" + port_str +
                                          " (" + gai_strerror(gai) + ")");
        return -1;
    }

    int fd = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        *err_out = Status::TransportError("socket() failed: " + std::string(std::strerror(errno)));
        ::freeaddrinfo(res);
        return -1;
    }

    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    int rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
    ::freeaddrinfo(res);

    if (rc < 0 && errno != EINPROGRESS) {
        *err_out = Status::TransportError("connect() failed: " + std::string(std::strerror(errno)));
        ::close(fd);
        return -1;
    }

    if (rc < 0) {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        int wait_ms = timeout_ms > 0 ? static_cast<int>(timeout_ms) : 2000;
        int prc = ::poll(&pfd, 1, wait_ms);
        if (prc == 0) {
            *err_out = Status::Timeout("TCP connect timed out");
            ::close(fd);
            return -1;
        }
        if (prc < 0) {
            *err_out = Status::TransportError("poll() failed during connect");
            ::close(fd);
            return -1;
        }
        int so_err = 0;
        socklen_t so_len = sizeof(so_err);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) != 0 || so_err != 0) {
            *err_out = Status::TransportError("TCP connect error: " +
                                              std::string(std::strerror(so_err)));
            ::close(fd);
            return -1;
        }
    }

    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFL, flags);
    }
    ConfigureSocket(fd, timeout_ms);
    *err_out = Status::Ok();
    return fd;
}

}  // namespace

// ==================== TcpRmaServer ====================

TcpRmaServer::TcpRmaServer(std::shared_ptr<ServerRegionTable> regions)
    : regions_(std::move(regions)) {}

TcpRmaServer::~TcpRmaServer() { Stop(); }

Status TcpRmaServer::Start(const std::string& bind_host, uint16_t port) {
    if (running_.load()) {
        return Status::AlreadyExists("TcpRmaServer already running");
    }

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return Status::TransportError("TcpRmaServer socket() failed");
    }

    int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (bind_host.empty() || bind_host == "0.0.0.0") {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else if (::inet_pton(AF_INET, bind_host.c_str(), &addr.sin_addr) != 1) {
        ::close(fd);
        return Status::InvalidArgument("Invalid bind_host IPv4 address: " + bind_host);
    }

    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        std::string err = std::strerror(errno);
        ::close(fd);
        return Status::TransportError("TcpRmaServer bind() failed: " + err);
    }

    if (::listen(fd, 128) != 0) {
        std::string err = std::strerror(errno);
        ::close(fd);
        return Status::TransportError("TcpRmaServer listen() failed: " + err);
    }

    sockaddr_in actual{};
    socklen_t actual_len = sizeof(actual);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&actual), &actual_len) == 0) {
        bound_port_.store(ntohs(actual.sin_port));
    } else {
        bound_port_.store(port);
    }

    listen_fd_ = fd;
    running_.store(true);
    accept_thread_ = std::thread(&TcpRmaServer::AcceptLoop, this);
    return Status::Ok();
}

void TcpRmaServer::Stop() {
    if (!running_.exchange(false)) {
        return;
    }

    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }

    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }

    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> lock(client_mu_);
        for (int cfd : client_fds_) {
            ::shutdown(cfd, SHUT_RDWR);
        }
        threads.swap(client_threads_);
    }

    for (auto& t : threads) {
        if (t.joinable()) {
            t.join();
        }
    }

    std::lock_guard<std::mutex> lock(client_mu_);
    client_fds_.clear();
}

void TcpRmaServer::AcceptLoop() {
    while (running_.load()) {
        pollfd pfd{};
        pfd.fd = listen_fd_;
        pfd.events = POLLIN;
        int rc = ::poll(&pfd, 1, 50);
        if (rc <= 0) {
            continue;
        }
        if (!(pfd.revents & POLLIN)) {
            continue;
        }

        sockaddr_in peer{};
        socklen_t peer_len = sizeof(peer);
        int cfd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&peer), &peer_len);
        if (cfd < 0) {
            continue;
        }

        ConfigureSocket(cfd, /*timeout_ms=*/0);
        {
            std::lock_guard<std::mutex> lock(client_mu_);
            if (!running_.load()) {
                ::close(cfd);
                break;
            }
            client_fds_.push_back(cfd);
            client_threads_.emplace_back(&TcpRmaServer::HandleClient, this, cfd);
        }
    }
}

void TcpRmaServer::HandleClient(int client_fd) {
    std::vector<uint8_t> scratch;
    while (running_.load()) {
        TcpRmaRequestHeader req{};
        Status st = RecvAll(client_fd, &req, sizeof(req));
        if (!st.ok()) {
            break;
        }
        if (req.magic != kTcpRmaMagic || req.length > kMaxTcpPayloadBytes) {
            break;
        }

        TcpRmaResponseHeader resp{};
        resp.magic = kTcpRmaMagic;
        resp.seq_id = req.seq_id;
        Status op_status = Status::Ok();
        const void* send_payload = nullptr;
        size_t send_len = 0;

        switch (static_cast<TcpRmaOpcode>(req.opcode)) {
            case TcpRmaOpcode::kProbe:
                break;

            case TcpRmaOpcode::kGetRegion: {
                RemoteRegion reg{};
                op_status = (req.region_id == 0) ? regions_->GetDefaultRegion(&reg)
                                                 : regions_->LookupRegion(req.region_id, &reg);
                if (op_status.ok()) {
                    resp.value_or_base = reg.base_addr;
                    resp.extra = reg.size;
                    resp.length = reg.region_id;  // Carry resolved region_id in length field.
                }
                break;
            }

            case TcpRmaOpcode::kRead: {
                scratch.resize(req.length);
                op_status = regions_->Read(req.region_id, req.remote_offset,
                                           scratch.data(), req.length);
                if (op_status.ok()) {
                    resp.length = req.length;
                    send_payload = scratch.data();
                    send_len = req.length;
                }
                break;
            }

            case TcpRmaOpcode::kWrite: {
                scratch.resize(req.length);
                if (req.length > 0) {
                    st = RecvAll(client_fd, scratch.data(), req.length);
                    if (!st.ok()) {
                        ::close(client_fd);
                        return;
                    }
                }
                op_status = regions_->Write(req.region_id, req.remote_offset, scratch.data(),
                                            req.length, req.channel_id, req.imm_tag);
                break;
            }

            case TcpRmaOpcode::kCas: {
                uint64_t old_val = 0;
                op_status = regions_->CompareAndSwap(req.region_id, req.remote_offset,
                                                     req.compare_or_arg, req.swap_or_add,
                                                     &old_val, req.channel_id, req.imm_tag);
                if (op_status.ok()) {
                    resp.value_or_base = old_val;
                }
                break;
            }

            case TcpRmaOpcode::kFaa: {
                uint64_t old_val = 0;
                op_status = regions_->FetchAndAdd(req.region_id, req.remote_offset,
                                                  req.swap_or_add, &old_val,
                                                  req.channel_id, req.imm_tag);
                if (op_status.ok()) {
                    resp.value_or_base = old_val;
                }
                break;
            }

            case TcpRmaOpcode::kReadLog: {
                const size_t slot_count = req.length / sizeof(CompletionLogSlot);
                if (slot_count == 0 || (req.length % sizeof(CompletionLogSlot)) != 0) {
                    op_status = Status::InvalidArgument("invalid ReadLog byte length");
                    break;
                }
                scratch.resize(req.length);
                op_status = regions_->ReadCompletionLog(
                    req.channel_id,
                    reinterpret_cast<CompletionLogSlot*>(scratch.data()),
                    slot_count);
                if (op_status.ok()) {
                    resp.length = req.length;
                    send_payload = scratch.data();
                    send_len = req.length;
                }
                break;
            }

            default:
                op_status = Status::NotSupported("unknown TCP RMA opcode");
                break;
        }

        resp.status_code = static_cast<uint32_t>(op_status.code());
        if (!SendAll(client_fd, &resp, sizeof(resp)).ok()) {
            break;
        }
        if (send_len > 0 && send_payload != nullptr) {
            if (!SendAll(client_fd, send_payload, send_len).ok()) {
                break;
            }
        }
    }
    ::close(client_fd);
}

// ==================== TcpRmaClientBackend ====================

TcpRmaClientBackend::TcpRmaClientBackend(std::string host, uint16_t port, uint32_t timeout_ms)
    : host_(std::move(host)), port_(port), timeout_ms_(timeout_ms) {}

TcpRmaClientBackend::~TcpRmaClientBackend() { Disconnect(); }

bool TcpRmaClientBackend::IsConnected() const {
    std::lock_guard<std::mutex> lock(io_mu_);
    return fd_ >= 0;
}

Status TcpRmaClientBackend::Connect() {
    std::lock_guard<std::mutex> lock(io_mu_);
    if (fd_ >= 0) {
        return Status::Ok();
    }
    Status st;
    int fd = ConnectWithTimeout(host_, port_, timeout_ms_, &st);
    if (fd < 0) {
        return st;
    }
    fd_ = fd;
    return Status::Ok();
}

void TcpRmaClientBackend::Disconnect() {
    std::lock_guard<std::mutex> lock(io_mu_);
    CloseFdLocked();
}

void TcpRmaClientBackend::CloseFdLocked() {
    if (fd_ >= 0) {
        ::shutdown(fd_, SHUT_RDWR);
        ::close(fd_);
        fd_ = -1;
    }
}

Status TcpRmaClientBackend::SendRequestLocked(const TcpRmaRequestHeader& req,
                                              const void* payload,
                                              size_t payload_len,
                                              TcpRmaResponseHeader* resp,
                                              void* resp_buf,
                                              size_t resp_buf_cap) {
    if (fd_ < 0) {
        Status st;
        fd_ = ConnectWithTimeout(host_, port_, timeout_ms_, &st);
        if (fd_ < 0) {
            return st;
        }
    }

    Status st = SendAll(fd_, &req, sizeof(req));
    if (!st.ok()) {
        CloseFdLocked();
        return st;
    }
    if (payload_len > 0 && payload != nullptr) {
        st = SendAll(fd_, payload, payload_len);
        if (!st.ok()) {
            CloseFdLocked();
            return st;
        }
    }

    st = RecvAll(fd_, resp, sizeof(*resp));
    if (!st.ok()) {
        CloseFdLocked();
        return st;
    }
    if (resp->magic != kTcpRmaMagic || resp->seq_id != req.seq_id) {
        CloseFdLocked();
        return Status::TransportError("TCP RMA response framing mismatch");
    }

    const bool has_payload = (req.opcode == static_cast<uint8_t>(TcpRmaOpcode::kRead) ||
                              req.opcode == static_cast<uint8_t>(TcpRmaOpcode::kReadLog)) &&
                             resp->status_code == static_cast<uint32_t>(StatusCode::kOk) &&
                             resp->length > 0;
    if (has_payload) {
        if (resp->length > resp_buf_cap || resp_buf == nullptr) {
            CloseFdLocked();
            return Status::OutOfBounds("TCP RMA response payload exceeds caller buffer");
        }
        st = RecvAll(fd_, resp_buf, resp->length);
        if (!st.ok()) {
            CloseFdLocked();
            return st;
        }
    }

    if (resp->status_code != static_cast<uint32_t>(StatusCode::kOk)) {
        return Status(static_cast<StatusCode>(resp->status_code), "remote TCP RMA error");
    }
    return Status::Ok();
}

Status TcpRmaClientBackend::GetRemoteRegion(uint32_t region_id, RemoteRegion* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("GetRemoteRegion requires non-null out");
    }
    std::lock_guard<std::mutex> lock(io_mu_);
    TcpRmaRequestHeader req{};
    req.opcode = static_cast<uint8_t>(TcpRmaOpcode::kGetRegion);
    req.region_id = region_id;
    req.seq_id = next_seq_++;

    TcpRmaResponseHeader resp{};
    Status st = SendRequestLocked(req, nullptr, 0, &resp, nullptr, 0);
    if (!st.ok()) {
        return st;
    }
    out->base_addr = resp.value_or_base;
    out->size = static_cast<size_t>(resp.extra);
    out->region_id = resp.length;
    return Status::Ok();
}

Status TcpRmaClientBackend::Execute(const OpDesc& op,
                                    uint64_t channel_id,
                                    uint32_t imm_tag,
                                    uint64_t* atomic_old_out) {
    std::lock_guard<std::mutex> lock(io_mu_);
    TcpRmaRequestHeader req{};
    req.region_id = op.region_id;
    req.channel_id = channel_id;
    req.imm_tag = imm_tag;
    req.remote_offset = op.remote_offset;
    req.seq_id = next_seq_++;

    const void* payload = nullptr;
    size_t payload_len = 0;
    void* resp_buf = nullptr;
    size_t resp_cap = 0;

    switch (op.op) {
        case OpType::kRead:
            req.opcode = static_cast<uint8_t>(TcpRmaOpcode::kRead);
            req.length = op.length;
            resp_buf = op.local_buf;
            resp_cap = op.length;
            break;
        case OpType::kWrite:
            req.opcode = static_cast<uint8_t>(TcpRmaOpcode::kWrite);
            req.length = op.length;
            payload = op.local_buf;
            payload_len = op.length;
            break;
        case OpType::kCas:
            req.opcode = static_cast<uint8_t>(TcpRmaOpcode::kCas);
            req.compare_or_arg = op.compare_val;
            req.swap_or_add = op.swap_or_add;
            break;
        case OpType::kFaa:
            req.opcode = static_cast<uint8_t>(TcpRmaOpcode::kFaa);
            req.swap_or_add = op.swap_or_add;
            break;
    }

    TcpRmaResponseHeader resp{};
    Status st = SendRequestLocked(req, payload, payload_len, &resp, resp_buf, resp_cap);
    if (!st.ok()) {
        return st;
    }

    if (op.op == OpType::kCas || op.op == OpType::kFaa) {
        if (atomic_old_out != nullptr) {
            *atomic_old_out = resp.value_or_base;
        }
        if (op.local_buf != nullptr) {
            std::memcpy(op.local_buf, &resp.value_or_base, sizeof(uint64_t));
        }
    }
    return Status::Ok();
}

Status TcpRmaClientBackend::ReadCompletionLog(uint64_t channel_id,
                                              CompletionLogSlot* out_slots,
                                              size_t slot_count) {
    if (out_slots == nullptr || slot_count == 0) {
        return Status::InvalidArgument("ReadCompletionLog requires non-null buffer");
    }
    std::lock_guard<std::mutex> lock(io_mu_);
    TcpRmaRequestHeader req{};
    req.opcode = static_cast<uint8_t>(TcpRmaOpcode::kReadLog);
    req.channel_id = channel_id;
    req.length = static_cast<uint32_t>(slot_count * sizeof(CompletionLogSlot));
    req.seq_id = next_seq_++;

    TcpRmaResponseHeader resp{};
    return SendRequestLocked(req, nullptr, 0, &resp, out_slots,
                             slot_count * sizeof(CompletionLogSlot));
}

Status TcpRmaClientBackend::Probe(uint64_t* rtt_us) {
    std::lock_guard<std::mutex> lock(io_mu_);
    const auto t0 = std::chrono::steady_clock::now();
    TcpRmaRequestHeader req{};
    req.opcode = static_cast<uint8_t>(TcpRmaOpcode::kProbe);
    req.seq_id = next_seq_++;

    TcpRmaResponseHeader resp{};
    Status st = SendRequestLocked(req, nullptr, 0, &resp, nullptr, 0);
    if (st.ok() && rtt_us != nullptr) {
        const auto t1 = std::chrono::steady_clock::now();
        *rtt_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
    }
    return st;
}

}  // namespace raid
