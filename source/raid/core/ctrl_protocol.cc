#include "raid/core/ctrl_protocol.h"

#include <cstring>

namespace raid {
namespace core {

namespace {

class ByteWriter {
public:
    void WriteU8(uint8_t v) { buf_.push_back(v); }

    void WriteU16(uint16_t v) { WritePod(v); }
    void WriteU32(uint32_t v) { WritePod(v); }
    void WriteU64(uint64_t v) { WritePod(v); }

    void WriteBytes(const void* data, size_t len) {
        if (len == 0) {
            return;
        }
        const auto* p = static_cast<const uint8_t*>(data);
        buf_.insert(buf_.end(), p, p + len);
    }

    void WriteString(const std::string& s) {
        WriteU32(static_cast<uint32_t>(s.size()));
        WriteBytes(s.data(), s.size());
    }

    void WriteNicDesc(const NicDesc& d) {
        WriteU16(d.nic_id);
        WriteU16(d.rail_id);
        WriteU8(d.port_num);
        WriteU8(d.gid_index);
        WriteBytes(d.gid.data(), d.gid.size());
        WriteU16(d.lid);
        WriteU8(d.mtu);
        WriteU32(d.dct_num);
        WriteString(d.eth_name);
        WriteString(d.ip);
        WriteU16(d.ctrl_port);
        WriteU8(static_cast<uint8_t>(d.state));
        WriteU64(d.epoch);
    }

    void WriteMrDesc(const MrDesc& m) {
        WriteU32(m.region_id);
        WriteU64(m.addr);
        WriteU64(m.size);
        WriteU32(static_cast<uint32_t>(m.rkeys.size()));
        for (uint32_t rk : m.rkeys) {
            WriteU32(rk);
        }
    }

    void WriteQpEndpoint(const QpEndpointInfo& ep) {
        WriteU32(ep.qpn);
        WriteU32(ep.psn);
        WriteU16(ep.lid);
        WriteU8(ep.port_num);
        WriteU8(ep.gid_index);
        WriteU8(ep.mtu);
        WriteBytes(ep.gid.data(), ep.gid.size());
    }

    std::vector<uint8_t> Take() { return std::move(buf_); }

private:
    template <typename T>
    void WritePod(T v) {
        uint8_t raw[sizeof(T)];
        std::memcpy(raw, &v, sizeof(T));
        buf_.insert(buf_.end(), raw, raw + sizeof(T));
    }

    std::vector<uint8_t> buf_;
};

class ByteReader {
public:
    ByteReader(const uint8_t* data, size_t len) : data_(data), len_(len) {}

    bool ReadU8(uint8_t* out) { return ReadPod(out); }
    bool ReadU16(uint16_t* out) { return ReadPod(out); }
    bool ReadU32(uint32_t* out) { return ReadPod(out); }
    bool ReadU64(uint64_t* out) { return ReadPod(out); }

    bool ReadBytes(void* dst, size_t n) {
        if (pos_ + n > len_) {
            return false;
        }
        if (n > 0) {
            std::memcpy(dst, data_ + pos_, n);
            pos_ += n;
        }
        return true;
    }

    bool ReadString(std::string* out) {
        uint32_t n = 0;
        if (!ReadU32(&n) || n > 4096 || pos_ + n > len_) {
            return false;
        }
        out->assign(reinterpret_cast<const char*>(data_ + pos_), n);
        pos_ += n;
        return true;
    }

    bool ReadNicDesc(NicDesc* d) {
        uint8_t st = 0;
        if (!ReadU16(&d->nic_id) || !ReadU16(&d->rail_id) || !ReadU8(&d->port_num) ||
            !ReadU8(&d->gid_index) || !ReadBytes(d->gid.data(), d->gid.size()) ||
            !ReadU16(&d->lid) || !ReadU8(&d->mtu) || !ReadU32(&d->dct_num) ||
            !ReadString(&d->eth_name) || !ReadString(&d->ip) || !ReadU16(&d->ctrl_port) ||
            !ReadU8(&st) || !ReadU64(&d->epoch)) {
            return false;
        }
        d->state = static_cast<NicState>(st);
        return true;
    }

    bool ReadMrDesc(MrDesc* m) {
        uint32_t n = 0;
        if (!ReadU32(&m->region_id) || !ReadU64(&m->addr) || !ReadU64(&m->size) || !ReadU32(&n) ||
            n > 256) {
            return false;
        }
        m->rkeys.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            if (!ReadU32(&m->rkeys[i])) {
                return false;
            }
        }
        return true;
    }

    bool ReadQpEndpoint(QpEndpointInfo* ep) {
        return ReadU32(&ep->qpn) && ReadU32(&ep->psn) && ReadU16(&ep->lid) &&
               ReadU8(&ep->port_num) && ReadU8(&ep->gid_index) && ReadU8(&ep->mtu) &&
               ReadBytes(ep->gid.data(), ep->gid.size());
    }

private:
    template <typename T>
    bool ReadPod(T* out) {
        if (pos_ + sizeof(T) > len_) {
            return false;
        }
        std::memcpy(out, data_ + pos_, sizeof(T));
        pos_ += sizeof(T);
        return true;
    }

    const uint8_t* data_ = nullptr;
    size_t len_ = 0;
    size_t pos_ = 0;
};

}  // namespace

std::vector<uint8_t> EncodeHello(const HelloMsg& msg) {
    ByteWriter w;
    w.WriteU32(msg.node_id);
    w.WriteU32(static_cast<uint32_t>(msg.nics.size()));
    for (const auto& nic : msg.nics) {
        w.WriteNicDesc(nic);
    }
    w.WriteU32(static_cast<uint32_t>(msg.mrs.size()));
    for (const auto& mr : msg.mrs) {
        w.WriteMrDesc(mr);
    }
    w.WriteU32(static_cast<uint32_t>(msg.tcp_binds.size()));
    for (const auto& b : msg.tcp_binds) {
        w.WriteU16(b.nic_id);
        w.WriteString(b.eth_name);
        w.WriteString(b.ip);
        w.WriteU16(b.port);
    }
    return w.Take();
}

Status DecodeHello(const uint8_t* data, size_t len, HelloMsg* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("DecodeHello requires non-null out");
    }
    ByteReader r(data, len);
    uint32_t nic_count = 0;
    uint32_t mr_count = 0;
    if (!r.ReadU32(&out->node_id) || !r.ReadU32(&nic_count) || nic_count > 128) {
        return Status::InvalidArgument("Malformed HelloMsg header");
    }
    out->nics.resize(nic_count);
    for (uint32_t i = 0; i < nic_count; ++i) {
        if (!r.ReadNicDesc(&out->nics[i])) {
            return Status::InvalidArgument("Malformed NicDesc in HelloMsg");
        }
    }
    if (!r.ReadU32(&mr_count) || mr_count > 4096) {
        return Status::InvalidArgument("Malformed MR count in HelloMsg");
    }
    out->mrs.resize(mr_count);
    for (uint32_t i = 0; i < mr_count; ++i) {
        if (!r.ReadMrDesc(&out->mrs[i])) {
            return Status::InvalidArgument("Malformed MrDesc in HelloMsg");
        }
    }
    out->tcp_binds.clear();
    uint32_t bind_count = 0;
    if (r.ReadU32(&bind_count) && bind_count <= 128) {
        out->tcp_binds.resize(bind_count);
        for (uint32_t i = 0; i < bind_count; ++i) {
            if (!r.ReadU16(&out->tcp_binds[i].nic_id) ||
                !r.ReadString(&out->tcp_binds[i].eth_name) ||
                !r.ReadString(&out->tcp_binds[i].ip) ||
                !r.ReadU16(&out->tcp_binds[i].port)) {
                return Status::InvalidArgument("Malformed TcpBindSpec in HelloMsg");
            }
        }
    }
    return Status::Ok();
}

std::vector<uint8_t> EncodeNicEvent(const NicEventMsg& msg) {
    ByteWriter w;
    w.WriteU32(msg.node_id);
    w.WriteU16(msg.nic_id);
    w.WriteU8(static_cast<uint8_t>(msg.new_state));
    w.WriteU64(msg.nic_epoch);
    w.WriteU64(msg.alive_mask);
    w.WriteNicDesc(msg.desc);
    return w.Take();
}

Status DecodeNicEvent(const uint8_t* data, size_t len, NicEventMsg* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("DecodeNicEvent requires non-null out");
    }
    ByteReader r(data, len);
    uint8_t st = 0;
    if (!r.ReadU32(&out->node_id) || !r.ReadU16(&out->nic_id) || !r.ReadU8(&st) ||
        !r.ReadU64(&out->nic_epoch) || !r.ReadU64(&out->alive_mask) || !r.ReadNicDesc(&out->desc)) {
        return Status::InvalidArgument("Malformed NicEventMsg");
    }
    out->new_state = static_cast<NicState>(st);
    return Status::Ok();
}

std::vector<uint8_t> EncodeQpOpenBatchReq(const QpOpenBatchReq& msg) {
    ByteWriter w;
    w.WriteU32(static_cast<uint32_t>(msg.entries.size()));
    for (const auto& e : msg.entries) {
        w.WriteU64(e.queue_id);
        w.WriteU64(e.path_epoch);
        w.WriteU16(e.src_nic);
        w.WriteU16(e.dst_nic);
        w.WriteU64(e.src_nic_epoch);
        w.WriteU64(e.dst_nic_epoch);
        w.WriteQpEndpoint(e.qp);
        w.WriteU64(e.inbound_log_addr);
        w.WriteU32(static_cast<uint32_t>(e.inbound_log_rkeys.size()));
        for (uint32_t rk : e.inbound_log_rkeys) {
            w.WriteU32(rk);
        }
    }
    return w.Take();
}

Status DecodeQpOpenBatchReq(const uint8_t* data, size_t len, QpOpenBatchReq* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("DecodeQpOpenBatchReq requires non-null out");
    }
    ByteReader r(data, len);
    uint32_t count = 0;
    if (!r.ReadU32(&count) || count > 4096) {
        return Status::InvalidArgument("Malformed QpOpenBatchReq count");
    }
    out->entries.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        auto& e = out->entries[i];
        uint32_t rk_n = 0;
        if (!r.ReadU64(&e.queue_id) || !r.ReadU64(&e.path_epoch) || !r.ReadU16(&e.src_nic) ||
            !r.ReadU16(&e.dst_nic) || !r.ReadU64(&e.src_nic_epoch) || !r.ReadU64(&e.dst_nic_epoch) ||
            !r.ReadQpEndpoint(&e.qp) || !r.ReadU64(&e.inbound_log_addr) || !r.ReadU32(&rk_n) ||
            rk_n > 128) {
            return Status::InvalidArgument("Malformed QpOpenEntry");
        }
        e.inbound_log_rkeys.resize(rk_n);
        for (uint32_t j = 0; j < rk_n; ++j) {
            if (!r.ReadU32(&e.inbound_log_rkeys[j])) {
                return Status::InvalidArgument("Malformed QpOpenEntry rkeys");
            }
        }
    }
    return Status::Ok();
}

std::vector<uint8_t> EncodeQpOpenBatchResp(const QpOpenBatchResp& msg) {
    ByteWriter w;
    w.WriteU32(static_cast<uint32_t>(msg.results.size()));
    for (const auto& res : msg.results) {
        w.WriteU64(res.queue_id);
        w.WriteU64(res.path_epoch);
        w.WriteU8(static_cast<uint8_t>(res.status));
        w.WriteQpEndpoint(res.qp);
        w.WriteU64(res.inbound_log_addr);
        w.WriteU32(static_cast<uint32_t>(res.inbound_log_rkeys.size()));
        for (uint32_t rk : res.inbound_log_rkeys) {
            w.WriteU32(rk);
        }
        w.WriteU8(res.has_fresh_nic ? 1 : 0);
        if (res.has_fresh_nic) {
            w.WriteNicDesc(res.fresh_nic);
        }
    }
    return w.Take();
}

Status DecodeQpOpenBatchResp(const uint8_t* data, size_t len, QpOpenBatchResp* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("DecodeQpOpenBatchResp requires non-null out");
    }
    ByteReader r(data, len);
    uint32_t count = 0;
    if (!r.ReadU32(&count) || count > 4096) {
        return Status::InvalidArgument("Malformed QpOpenBatchResp count");
    }
    out->results.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        auto& res = out->results[i];
        uint8_t st = 0;
        uint32_t rk_n = 0;
        uint8_t has_nic = 0;
        if (!r.ReadU64(&res.queue_id) || !r.ReadU64(&res.path_epoch) || !r.ReadU8(&st) ||
            !r.ReadQpEndpoint(&res.qp) || !r.ReadU64(&res.inbound_log_addr) || !r.ReadU32(&rk_n) ||
            rk_n > 128) {
            return Status::InvalidArgument("Malformed QpOpenResult");
        }
        res.status = static_cast<QpOpenStatus>(st);
        res.inbound_log_rkeys.resize(rk_n);
        for (uint32_t j = 0; j < rk_n; ++j) {
            if (!r.ReadU32(&res.inbound_log_rkeys[j])) {
                return Status::InvalidArgument("Malformed QpOpenResult rkeys");
            }
        }
        if (!r.ReadU8(&has_nic)) {
            return Status::InvalidArgument("Malformed QpOpenResult fresh_nic flag");
        }
        res.has_fresh_nic = (has_nic != 0);
        if (res.has_fresh_nic && !r.ReadNicDesc(&res.fresh_nic)) {
            return Status::InvalidArgument("Malformed QpOpenResult fresh_nic");
        }
    }
    return Status::Ok();
}

std::vector<uint8_t> EncodeQpReadyAck(const QpReadyAckMsg& msg) {
    ByteWriter w;
    w.WriteU64(msg.queue_id);
    w.WriteU64(msg.path_epoch);
    return w.Take();
}

Status DecodeQpReadyAck(const uint8_t* data, size_t len, QpReadyAckMsg* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("DecodeQpReadyAck requires non-null out");
    }
    ByteReader r(data, len);
    if (!r.ReadU64(&out->queue_id) || !r.ReadU64(&out->path_epoch)) {
        return Status::InvalidArgument("Malformed QpReadyAckMsg");
    }
    return Status::Ok();
}

std::vector<uint8_t> EncodeQpFence(const QpFenceMsg& msg) {
    ByteWriter w;
    w.WriteU64(msg.queue_id);
    w.WriteU64(msg.old_path_epoch);
    return w.Take();
}

Status DecodeQpFence(const uint8_t* data, size_t len, QpFenceMsg* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("DecodeQpFence requires non-null out");
    }
    ByteReader r(data, len);
    if (!r.ReadU64(&out->queue_id) || !r.ReadU64(&out->old_path_epoch)) {
        return Status::InvalidArgument("Malformed QpFenceMsg");
    }
    return Status::Ok();
}

std::vector<uint8_t> EncodeQpFenceAck(const QpFenceAckMsg& msg) {
    ByteWriter w;
    w.WriteU64(msg.queue_id);
    w.WriteU64(msg.old_path_epoch);
    w.WriteU8(msg.status);
    return w.Take();
}

Status DecodeQpFenceAck(const uint8_t* data, size_t len, QpFenceAckMsg* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("DecodeQpFenceAck requires non-null out");
    }
    ByteReader r(data, len);
    if (!r.ReadU64(&out->queue_id) || !r.ReadU64(&out->old_path_epoch) || !r.ReadU8(&out->status)) {
        return Status::InvalidArgument("Malformed QpFenceAckMsg");
    }
    return Status::Ok();
}

std::vector<uint8_t> EncodeQpFenceBatch(const QpFenceBatchMsg& msg) {
    ByteWriter w;
    w.WriteU32(static_cast<uint32_t>(msg.entries.size()));
    for (const auto& ent : msg.entries) {
        w.WriteU64(ent.queue_id);
        w.WriteU64(ent.old_path_epoch);
    }
    return w.Take();
}

Status DecodeQpFenceBatch(const uint8_t* data, size_t len, QpFenceBatchMsg* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("DecodeQpFenceBatch requires non-null out");
    }
    ByteReader r(data, len);
    uint32_t count = 0;
    if (!r.ReadU32(&count) || count > 16384u) {
        return Status::InvalidArgument("Malformed QpFenceBatchMsg count");
    }
    out->entries.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (!r.ReadU64(&out->entries[i].queue_id) ||
            !r.ReadU64(&out->entries[i].old_path_epoch)) {
            return Status::InvalidArgument("Malformed QpFenceBatchMsg entry");
        }
    }
    return Status::Ok();
}

std::vector<uint8_t> EncodeQpFenceBatchAck(const QpFenceBatchAckMsg& msg) {
    ByteWriter w;
    w.WriteU32(msg.fenced_count);
    w.WriteU8(msg.status);
    return w.Take();
}

Status DecodeQpFenceBatchAck(const uint8_t* data, size_t len, QpFenceBatchAckMsg* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("DecodeQpFenceBatchAck requires non-null out");
    }
    ByteReader r(data, len);
    if (!r.ReadU32(&out->fenced_count) || !r.ReadU8(&out->status)) {
        return Status::InvalidArgument("Malformed QpFenceBatchAckMsg");
    }
    return Status::Ok();
}

std::vector<uint8_t> EncodeMrSync(const MrSyncMsg& msg) {
    ByteWriter w;
    w.WriteU8(msg.is_register ? 1 : 0);
    w.WriteMrDesc(msg.mr);
    return w.Take();
}

Status DecodeMrSync(const uint8_t* data, size_t len, MrSyncMsg* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("DecodeMrSync requires non-null out");
    }
    ByteReader r(data, len);
    uint8_t reg = 0;
    if (!r.ReadU8(&reg) || !r.ReadMrDesc(&out->mr)) {
        return Status::InvalidArgument("Malformed MrSyncMsg");
    }
    out->is_register = (reg != 0);
    return Status::Ok();
}

std::vector<uint8_t> EncodeTcpRmaReq(const TcpRmaWireReq& msg) {
    ByteWriter w;
    w.WriteU32(msg.region_id);
    w.WriteU32(msg.imm_tag);
    w.WriteU64(msg.queue_id);
    w.WriteU64(msg.remote_offset);
    w.WriteU64(msg.compare_or_arg);
    w.WriteU64(msg.swap_or_add);
    w.WriteU32(msg.length);
    w.WriteU32(static_cast<uint32_t>(msg.data.size()));
    if (!msg.data.empty()) {
        w.WriteBytes(msg.data.data(), msg.data.size());
    }
    return w.Take();
}

Status DecodeTcpRmaReq(const uint8_t* data, size_t len, TcpRmaWireReq* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("DecodeTcpRmaReq requires non-null out");
    }
    ByteReader r(data, len);
    uint32_t dlen = 0;
    if (!r.ReadU32(&out->region_id) || !r.ReadU32(&out->imm_tag) || !r.ReadU64(&out->queue_id) ||
        !r.ReadU64(&out->remote_offset) || !r.ReadU64(&out->compare_or_arg) ||
        !r.ReadU64(&out->swap_or_add) || !r.ReadU32(&out->length) || !r.ReadU32(&dlen) ||
        dlen > kMaxCtrlPayloadBytes) {
        return Status::InvalidArgument("Malformed TcpRmaWireReq header");
    }
    out->data.resize(dlen);
    if (dlen > 0 && !r.ReadBytes(out->data.data(), dlen)) {
        return Status::InvalidArgument("Malformed TcpRmaWireReq payload");
    }
    return Status::Ok();
}

std::vector<uint8_t> EncodeTcpRmaResp(const TcpRmaWireResp& msg) {
    ByteWriter w;
    w.WriteU32(msg.status_code);
    w.WriteU64(msg.atomic_old_value);
    w.WriteU32(static_cast<uint32_t>(msg.data.size()));
    if (!msg.data.empty()) {
        w.WriteBytes(msg.data.data(), msg.data.size());
    }
    return w.Take();
}

Status DecodeTcpRmaResp(const uint8_t* data, size_t len, TcpRmaWireResp* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("DecodeTcpRmaResp requires non-null out");
    }
    ByteReader r(data, len);
    uint32_t dlen = 0;
    if (!r.ReadU32(&out->status_code) || !r.ReadU64(&out->atomic_old_value) || !r.ReadU32(&dlen) ||
        dlen > kMaxCtrlPayloadBytes) {
        return Status::InvalidArgument("Malformed TcpRmaWireResp header");
    }
    out->data.resize(dlen);
    if (dlen > 0 && !r.ReadBytes(out->data.data(), dlen)) {
        return Status::InvalidArgument("Malformed TcpRmaWireResp payload");
    }
    return Status::Ok();
}

}  // namespace core
}  // namespace raid
