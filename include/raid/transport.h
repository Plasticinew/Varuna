#pragma once

#include <cstddef>
#include <cstdint>

#include "raid/completion_log.h"
#include "raid/status.h"
#include "raid/types.h"

namespace raid {

// Pluggable transport backend interface implemented by:
//   - RdmaRaidBackend (RCQP + DCQP via R-AID zQP)
//   - TcpRmaClientBackend (persistent framed TCP RMA channel)
//   - Fault-injecting test doubles for deterministic verification
class TransportBackend {
public:
    virtual ~TransportBackend() = default;

    virtual TransportKind Kind() const = 0;
    virtual bool IsConnected() const = 0;

    virtual Status Connect() = 0;
    virtual void Disconnect() = 0;

    // Fetch metadata for a remote registered memory region (region_id == 0 means default).
    virtual Status GetRemoteRegion(uint32_t region_id, RemoteRegion* out) = 0;

    // Execute a single RMA operation synchronously on this backend.
    // - imm_tag != 0 requests the responder to log completion into channel_id's completion log.
    // - For kCas / kFaa, the previous 64-bit value is written to *atomic_old_out (and op.local_buf).
    virtual Status Execute(const OpDesc& op,
                           uint64_t channel_id,
                           uint32_t imm_tag,
                           uint64_t* atomic_old_out) = 0;

    // Identifier used to fetch this backend's responder-side completion log via a fallback transport.
    virtual uint64_t RemoteLogId(uint64_t fallback_channel_id) const {
        return fallback_channel_id;
    }

    // Optional hook for RDMA backends that allocate their own internal completion-log
    // slot/timestamp (e.g., R-AID zQP): returns the last op's responder log coordinates
    // and (for 2-phase CAS) its expected UID marker.
    virtual bool GetLastOpLogInfo(uint16_t* /*slot*/,
                                  uint16_t* /*timestamp*/,
                                  uint64_t* /*cas_uid*/) const {
        return false;
    }

    // Fetch the responder's completion log array for failure-type-aware recovery.
    virtual Status ReadCompletionLog(uint64_t channel_id,
                                     CompletionLogSlot* out_slots,
                                     size_t slot_count) = 0;

    // Lightweight health probe. On success, writes measured round-trip latency to *rtt_us.
    virtual Status Probe(uint64_t* rtt_us) = 0;
};

}  // namespace raid
