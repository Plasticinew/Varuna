#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "raid/completion_log.h"
#include "raid/transport.h"

namespace raid {

// Wire header for R-AID's lightweight TCP RMA protocol (fixed 56 bytes).
constexpr uint32_t kTcpRmaMagic = 0x52414944u;  // "RAID"

enum class TcpRmaOpcode : uint8_t {
    kProbe = 1,
    kGetRegion = 2,
    kRead = 3,
    kWrite = 4,
    kCas = 5,
    kFaa = 6,
    kReadLog = 7,
};

struct TcpRmaRequestHeader {
    uint32_t magic = kTcpRmaMagic;
    uint8_t opcode = 0;
    uint8_t flags = 0;
    uint16_t reserved = 0;
    uint32_t region_id = 0;
    uint32_t imm_tag = 0;
    uint64_t channel_id = 0;
    uint64_t remote_offset = 0;
    uint64_t compare_or_arg = 0;
    uint64_t swap_or_add = 0;
    uint32_t length = 0;
    uint32_t seq_id = 0;
};
static_assert(sizeof(TcpRmaRequestHeader) == 56, "TcpRmaRequestHeader size mismatch");

struct TcpRmaResponseHeader {
    uint32_t magic = kTcpRmaMagic;
    uint32_t status_code = 0;
    uint32_t seq_id = 0;
    uint32_t length = 0;
    uint64_t value_or_base = 0;  // CAS/FAA old value, or region base_addr for kGetRegion.
    uint64_t extra = 0;          // Region size for kGetRegion, or assigned region_id.
};
static_assert(sizeof(TcpRmaResponseHeader) == 32, "TcpRmaResponseHeader size mismatch");

// Responder-side TCP RMA server operating directly on the shared ServerRegionTable.
class TcpRmaServer {
public:
    explicit TcpRmaServer(std::shared_ptr<ServerRegionTable> regions);
    ~TcpRmaServer();

    TcpRmaServer(const TcpRmaServer&) = delete;
    TcpRmaServer& operator=(const TcpRmaServer&) = delete;

    // Bind and start accepting connections. If port == 0, an ephemeral port is assigned
    // and can be retrieved via bound_port().
    Status Start(const std::string& bind_host, uint16_t port);
    void Stop();

    bool IsRunning() const { return running_.load(); }
    uint16_t bound_port() const { return bound_port_.load(); }

private:
    void AcceptLoop();
    void HandleClient(int client_fd);

    std::shared_ptr<ServerRegionTable> regions_;
    int listen_fd_ = -1;
    std::atomic<uint16_t> bound_port_{0};
    std::atomic<bool> running_{false};
    std::thread accept_thread_;

    std::mutex client_mu_;
    std::vector<int> client_fds_;
    std::vector<std::thread> client_threads_;
};

// Client-side TCP RMA backend implementing TransportBackend.
class TcpRmaClientBackend : public TransportBackend {
public:
    TcpRmaClientBackend(std::string host, uint16_t port, uint32_t timeout_ms = 2000);
    ~TcpRmaClientBackend() override;

    TcpRmaClientBackend(const TcpRmaClientBackend&) = delete;
    TcpRmaClientBackend& operator=(const TcpRmaClientBackend&) = delete;

    TransportKind Kind() const override { return TransportKind::kTcp; }
    bool IsConnected() const override;

    Status Connect() override;
    void Disconnect() override;

    Status GetRemoteRegion(uint32_t region_id, RemoteRegion* out) override;

    Status Execute(const OpDesc& op,
                   uint64_t channel_id,
                   uint32_t imm_tag,
                   uint64_t* atomic_old_out) override;

    Status ReadCompletionLog(uint64_t channel_id,
                             CompletionLogSlot* out_slots,
                             size_t slot_count) override;

    Status Probe(uint64_t* rtt_us) override;

private:
    Status SendRequestLocked(const TcpRmaRequestHeader& req,
                             const void* payload,
                             size_t payload_len,
                             TcpRmaResponseHeader* resp,
                             void* resp_buf,
                             size_t resp_buf_cap);
    void CloseFdLocked();

    std::string host_;
    uint16_t port_ = 0;
    uint32_t timeout_ms_ = 2000;

    mutable std::mutex io_mu_;
    int fd_ = -1;
    uint32_t next_seq_ = 1;
};

}  // namespace raid
