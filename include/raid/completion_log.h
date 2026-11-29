#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "raid/status.h"
#include "raid/types.h"

namespace raid {

// Matches R-AID's compact 14-bit timestamp + 16-bit slot immediate encoding
// (see openspec/changes/imm-completion-log and include/zQP.h).
constexpr size_t kDefaultLogSlots = 1024;

inline uint32_t PackImmTag(uint16_t timestamp, uint16_t slot) {
    return (static_cast<uint32_t>(timestamp & 0x3FFFu) << 16) |
           static_cast<uint32_t>(slot & 0xFFFFu);
}

inline uint16_t UnpackImmTimestamp(uint32_t imm) {
    return static_cast<uint16_t>((imm >> 16) & 0x3FFFu);
}

inline uint16_t UnpackImmSlot(uint32_t imm) {
    return static_cast<uint16_t>(imm & 0xFFFFu);
}

// 64-bit unique claim marker for 2-phase Exactly-Once CAS and CAS-based FAA:
//   [63:46] (18 bits): Magic tag 0x2DF96 (top nibble 0xB -> bit 63 = 1, avoids 0x0000.. & 0xFFFF..)
//   [45:38] ( 8 bits): Initiator node_id & 0xFF
//   [37:26] (12 bits): Hash of queue_id
//   [25:12] (14 bits): Non-zero 14-bit timestamp (1..16383)
//   [11: 0] (12 bits): Completion log slot index (0..4095)
constexpr uint64_t kCasUidPrefixMask = 0xFFFFC00000000000ULL;
constexpr uint64_t kCasUidPrefixVal = 0xB7E5800000000000ULL;

inline uint64_t MakeCasUid(uint32_t node_id, uint64_t queue_id, uint16_t slot, uint16_t ts) {
    const uint64_t qhash = ((queue_id * 0x9e3779b97f4a7c15ull) >> 52) & 0xFFFu;
    const uint64_t nid = static_cast<uint64_t>(node_id & 0xFFu);
    return kCasUidPrefixVal | (nid << 38) | (qhash << 26) |
           (static_cast<uint64_t>(ts & 0x3FFFu) << 12) |
           static_cast<uint64_t>(slot & 0xFFFu);
}

inline bool IsCasUid(uint64_t val) {
    return (val & kCasUidPrefixMask) == kCasUidPrefixVal &&
           (((val >> 12) & 0x3FFFu) != 0);
}

// Responder-side completion log slot (shared by RDMA WRITE_WITH_IMM worker and TCP RMA worker).
// Fixed 16-byte POD layout so it can be directly RDMA-read or TCP-read during recovery.
struct CompletionLogSlot {
    uint16_t time_stamp = 0;
    uint16_t finished = 0;
    uint32_t reserved = 0;
    uint64_t cas_old_value = 0;  // Saved previous value for post-failure CAS recovery.
};
static_assert(sizeof(CompletionLogSlot) == 16, "CompletionLogSlot must be 16 bytes");

enum class FailureClass : uint8_t {
    kPreFailure = 0,   // Operation did NOT execute on responder -> must retransmit.
    kPostFailure = 1,  // Operation ALREADY executed on responder -> skip replay, recover result.
};

// Server-side registry of exposed memory regions and per-channel completion logs.
// Both the RDMA listener and the TCP RMA server operate on the exact same memory & logs,
// so a failover from RDMA -> TCP (or vice versa) sees a single consistent view.
class ServerRegionTable {
public:
    ServerRegionTable() = default;

    // Register an application memory buffer with a logical region_id.
    // If region_id == 0, an ID is automatically assigned.
    Status RegisterRegion(void* addr, size_t size, uint32_t* region_id_inout);
    Status UnregisterRegion(uint32_t region_id);
    Status LookupRegion(uint32_t region_id, RemoteRegion* out) const;
    Status GetDefaultRegion(RemoteRegion* out) const;

    // Allocate or retrieve a per-channel completion log (kDefaultLogSlots entries).
    uint32_t GetOrCreateLog(uint64_t channel_id);
    CompletionLogSlot* LogBuffer(uint64_t channel_id);

    // Optional read-only hook bridging responder-side RDMA completion logs (e.g. zQP_listener::qp_info)
    // into TCP fallback log queries when all RDMA links have failed.
    using ExternalLogReader =
        std::function<bool(uint64_t log_id, CompletionLogSlot* out_slots, size_t slot_count)>;
    void SetExternalLogReader(ExternalLogReader reader);

    // Bounds-checked memory primitives executed by the TCP RMA server worker.
    Status Read(uint32_t region_id, uint64_t offset, void* dst, uint32_t length) const;
    Status Write(uint32_t region_id, uint64_t offset, const void* src, uint32_t length,
                 uint64_t channel_id = 0, uint32_t imm_tag = 0);
    Status CompareAndSwap(uint32_t region_id, uint64_t offset, uint64_t expected,
                          uint64_t desired, uint64_t* old_out,
                          uint64_t channel_id = 0, uint32_t imm_tag = 0);
    Status FetchAndAdd(uint32_t region_id, uint64_t offset, uint64_t add_val,
                       uint64_t* old_out, uint64_t channel_id = 0, uint32_t imm_tag = 0);
    Status ReadCompletionLog(uint64_t channel_id, CompletionLogSlot* out_slots,
                             size_t slot_count) const;

private:
    struct Entry {
        uint8_t* ptr = nullptr;
        size_t size = 0;
        uint32_t region_id = 0;
    };

    struct LogArray {
        std::vector<CompletionLogSlot> slots;
        LogArray() : slots(kDefaultLogSlots) {}
    };

    void RecordLogEntryLocked(uint64_t channel_id, uint32_t imm_tag, uint64_t cas_old_value);

    mutable std::mutex mu_;
    uint32_t next_region_id_ = 1;
    std::unordered_map<uint32_t, Entry> regions_;
    std::unordered_map<uint64_t, std::unique_ptr<LogArray>> logs_;
    ExternalLogReader external_log_reader_;
};

// Client-side record of a single in-flight operation for failure-type-aware recovery.
struct InflightRecord {
    bool active = false;
    uint16_t slot = 0;
    uint16_t time_stamp = 0;
    OpDesc op{};
    std::vector<uint8_t> write_snapshot;  // Snapshot of payload bytes for safe replay.
};

// Client-side bounded ring tracker mirroring R-AID's local request log.
class InflightTracker {
public:
    explicit InflightTracker(size_t capacity = kDefaultLogSlots);

    // Reserve a slot and non-zero 14-bit timestamp for an outgoing operation.
    // Returns false only if all slots are currently occupied.
    bool Begin(const OpDesc& op,
               uint16_t* slot_out,
               uint16_t* timestamp_out,
               bool snapshot_payload = false);

    // Mark a slot completed on the normal path.
    void Complete(uint16_t slot);

    // Snapshot all currently active in-flight records (in FIFO order) for recovery.
    std::vector<InflightRecord> ActiveRecords() const;

    // Classify an in-flight record against the responder's completion log.
    static FailureClass Classify(const InflightRecord& rec,
                                 const CompletionLogSlot* remote_log,
                                 size_t log_count,
                                 uint64_t* recovered_cas_old = nullptr);

    size_t ActiveCount() const;

private:
    uint16_t NextTimestampLocked();

    mutable std::mutex mu_;
    std::vector<InflightRecord> slots_;
    size_t cursor_ = 0;
    uint16_t next_timestamp_ = 1;
    size_t active_count_ = 0;
};

}  // namespace raid
