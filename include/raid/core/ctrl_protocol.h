#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "raid/core/types.h"
#include "raid/status.h"

namespace raid {
namespace core {

constexpr uint32_t kCtrlMagic = 0x52414944u;  // "RAID"
constexpr uint32_t kMaxCtrlPayloadBytes = 16u * 1024u * 1024u;

enum CtrlFlags : uint16_t {
    kCtrlFlagNone = 0,
    kCtrlFlagBroadcast = 1u << 0,
};

enum class CtrlOpcode : uint16_t {
    // Control plane primitives (0x0001 - 0x00FF)
    kHello = 0x0001,
    kHelloAck = 0x0002,
    kHeartbeat = 0x0003,
    kHeartbeatAck = 0x0004,
    kNicEvent = 0x0010,
    kNicEventAck = 0x0011,
    kQpOpenReq = 0x0020,   // Single or batched pure-Verbs full-duplex RC QP open.
    kQpOpenResp = 0x0021,
    kQpReadyAck = 0x0022,
    kQpFence = 0x0023,     // Force remote old RC QP into IBV_QPS_ERR.
    kQpFenceAck = 0x0024,
    kQpFenceBatch = 0x0025,     // Batched fence of remote old RC QPs + IMM CQ drain.
    kQpFenceBatchAck = 0x0026,
    kMrSync = 0x0030,

    // Reserved L2 TCP RMA fallback primitives (0x0100 - 0x01FF)
    kTcpRmaRead = 0x0101,
    kTcpRmaWrite = 0x0102,
    kTcpRmaCas = 0x0103,
    kTcpRmaFaa = 0x0104,
    kTcpRmaReadLog = 0x0105,
    kTcpRmaResp = 0x0180,
};

// Fixed 32-byte wire frame header.
struct CtrlHeader {
    uint32_t magic = kCtrlMagic;
    uint16_t opcode = 0;
    uint16_t flags = 0;
    uint32_t payload_len = 0;
    uint32_t src_node_id = 0;
    uint64_t msg_seq = 0;   // Per-peer monotonic sequence for multi-subflow deduplication.
    uint64_t corr_id = 0;   // Request-response correlation ID (0 for one-way messages).
};
static_assert(sizeof(CtrlHeader) == 32, "CtrlHeader must be exactly 32 bytes");

struct HelloMsg {
    NodeId node_id = 0;
    std::vector<NicDesc> nics;
    std::vector<MrDesc> mrs;
    std::vector<TcpBindSpec> tcp_binds;
};

struct NicEventMsg {
    NodeId node_id = 0;
    NicId nic_id = 0;
    NicState new_state = NicState::kDown;
    uint64_t nic_epoch = 0;
    uint64_t alive_mask = 0;
    NicDesc desc;
};

struct QpOpenEntry {
    QueueId queue_id = 0;
    uint64_t path_epoch = 0;
    NicId src_nic = 0;
    NicId dst_nic = 0;
    uint64_t src_nic_epoch = 0;
    uint64_t dst_nic_epoch = 0;
    QpEndpointInfo qp;
    uint64_t inbound_log_addr = 0;
    std::vector<uint32_t> inbound_log_rkeys;
};

struct QpOpenBatchReq {
    std::vector<QpOpenEntry> entries;
};

enum class QpOpenStatus : uint8_t {
    kOk = 0,
    kNicDown = 1,
    kStaleEpoch = 2,
    kInternalError = 3,
};

struct QpOpenResult {
    QueueId queue_id = 0;
    uint64_t path_epoch = 0;
    QpOpenStatus status = QpOpenStatus::kInternalError;
    QpEndpointInfo qp;
    uint64_t inbound_log_addr = 0;
    std::vector<uint32_t> inbound_log_rkeys;
    bool has_fresh_nic = false;
    NicDesc fresh_nic;  // Returned on kNicDown / kStaleEpoch so requester immediately converges.
};

struct QpOpenBatchResp {
    std::vector<QpOpenResult> results;
};

struct QpReadyAckMsg {
    QueueId queue_id = 0;
    uint64_t path_epoch = 0;
};

struct QpFenceMsg {
    QueueId queue_id = 0;
    uint64_t old_path_epoch = 0;
};

struct QpFenceAckMsg {
    QueueId queue_id = 0;
    uint64_t old_path_epoch = 0;
    uint8_t status = 0;  // 0 = fenced
};

struct QpFenceBatchMsg {
    std::vector<QpFenceMsg> entries;
};

struct QpFenceBatchAckMsg {
    uint32_t fenced_count = 0;
    uint8_t status = 0;  // 0 = all fenced and IMM CQs drained
};

    struct MrSyncMsg {
    bool is_register = true;
    MrDesc mr;
};

struct TcpRmaWireReq {
    RegId region_id = 0;
    uint32_t imm_tag = 0;
    QueueId queue_id = 0;
    uint64_t remote_offset = 0;
    uint64_t compare_or_arg = 0;
    uint64_t swap_or_add = 0;
    uint32_t length = 0;
    std::vector<uint8_t> data;  // Write payload (empty for Read/CAS/FAA/ReadLog).
};

struct TcpRmaWireResp {
    uint32_t status_code = 0;
    uint64_t atomic_old_value = 0;
    std::vector<uint8_t> data;  // Read data or CompletionLogSlot[] bytes.
};

// Serialization helpers (bounds-checked, architecture-independent wire layout).
std::vector<uint8_t> EncodeHello(const HelloMsg& msg);
Status DecodeHello(const uint8_t* data, size_t len, HelloMsg* out);

std::vector<uint8_t> EncodeNicEvent(const NicEventMsg& msg);
Status DecodeNicEvent(const uint8_t* data, size_t len, NicEventMsg* out);

std::vector<uint8_t> EncodeQpOpenBatchReq(const QpOpenBatchReq& msg);
Status DecodeQpOpenBatchReq(const uint8_t* data, size_t len, QpOpenBatchReq* out);

std::vector<uint8_t> EncodeQpOpenBatchResp(const QpOpenBatchResp& msg);
Status DecodeQpOpenBatchResp(const uint8_t* data, size_t len, QpOpenBatchResp* out);

std::vector<uint8_t> EncodeQpReadyAck(const QpReadyAckMsg& msg);
Status DecodeQpReadyAck(const uint8_t* data, size_t len, QpReadyAckMsg* out);

std::vector<uint8_t> EncodeQpFence(const QpFenceMsg& msg);
Status DecodeQpFence(const uint8_t* data, size_t len, QpFenceMsg* out);

std::vector<uint8_t> EncodeQpFenceAck(const QpFenceAckMsg& msg);
Status DecodeQpFenceAck(const uint8_t* data, size_t len, QpFenceAckMsg* out);

std::vector<uint8_t> EncodeQpFenceBatch(const QpFenceBatchMsg& msg);
Status DecodeQpFenceBatch(const uint8_t* data, size_t len, QpFenceBatchMsg* out);

std::vector<uint8_t> EncodeQpFenceBatchAck(const QpFenceBatchAckMsg& msg);
Status DecodeQpFenceBatchAck(const uint8_t* data, size_t len, QpFenceBatchAckMsg* out);

std::vector<uint8_t> EncodeMrSync(const MrSyncMsg& msg);
Status DecodeMrSync(const uint8_t* data, size_t len, MrSyncMsg* out);

std::vector<uint8_t> EncodeTcpRmaReq(const TcpRmaWireReq& msg);
Status DecodeTcpRmaReq(const uint8_t* data, size_t len, TcpRmaWireReq* out);

std::vector<uint8_t> EncodeTcpRmaResp(const TcpRmaWireResp& msg);
Status DecodeTcpRmaResp(const uint8_t* data, size_t len, TcpRmaWireResp* out);

}  // namespace core
}  // namespace raid
