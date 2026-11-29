#include "raid/completion_log.h"

#include <cstring>

namespace raid {

// ==================== ServerRegionTable ====================

Status ServerRegionTable::RegisterRegion(void* addr, size_t size, uint32_t* region_id_inout) {
    if (addr == nullptr || size == 0 || region_id_inout == nullptr) {
        return Status::InvalidArgument("RegisterRegion requires non-null addr, size > 0, and region_id ptr");
    }

    std::lock_guard<std::mutex> lock(mu_);
    uint32_t id = *region_id_inout;
    if (id == 0) {
        id = next_region_id_++;
        while (id == 0 || regions_.count(id) > 0) {
            id = next_region_id_++;
        }
    } else if (regions_.count(id) > 0) {
        return Status::AlreadyExists("region_id already registered");
    }

    Entry entry;
    entry.ptr = static_cast<uint8_t*>(addr);
    entry.size = size;
    entry.region_id = id;
    regions_[id] = entry;
    *region_id_inout = id;
    return Status::Ok();
}

Status ServerRegionTable::UnregisterRegion(uint32_t region_id) {
    std::lock_guard<std::mutex> lock(mu_);
    if (regions_.erase(region_id) == 0) {
        return Status::NotFound("region_id not found");
    }
    return Status::Ok();
}

Status ServerRegionTable::LookupRegion(uint32_t region_id, RemoteRegion* out) const {
    if (out == nullptr) {
        return Status::InvalidArgument("LookupRegion requires non-null output");
    }
    std::lock_guard<std::mutex> lock(mu_);
    auto it = regions_.find(region_id);
    if (it == regions_.end()) {
        return Status::NotFound("region_id not found");
    }
    out->base_addr = reinterpret_cast<uint64_t>(it->second.ptr);
    out->size = it->second.size;
    out->region_id = it->second.region_id;
    return Status::Ok();
}

Status ServerRegionTable::GetDefaultRegion(RemoteRegion* out) const {
    if (out == nullptr) {
        return Status::InvalidArgument("GetDefaultRegion requires non-null output");
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (regions_.empty()) {
        return Status::NotFound("no registered regions");
    }
    // Prefer the lowest region_id deterministically.
    const Entry* best = nullptr;
    for (const auto& kv : regions_) {
        if (best == nullptr || kv.first < best->region_id) {
            best = &kv.second;
        }
    }
    out->base_addr = reinterpret_cast<uint64_t>(best->ptr);
    out->size = best->size;
    out->region_id = best->region_id;
    return Status::Ok();
}

uint32_t ServerRegionTable::GetOrCreateLog(uint64_t channel_id) {
    std::lock_guard<std::mutex> lock(mu_);
    if (logs_.find(channel_id) == logs_.end()) {
        logs_[channel_id] = std::make_unique<LogArray>();
    }
    return static_cast<uint32_t>(kDefaultLogSlots);
}

CompletionLogSlot* ServerRegionTable::LogBuffer(uint64_t channel_id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto& ptr = logs_[channel_id];
    if (!ptr) {
        ptr = std::make_unique<LogArray>();
    }
    return ptr->slots.data();
}

Status ServerRegionTable::Read(uint32_t region_id, uint64_t offset, void* dst,
                               uint32_t length) const {
    if (dst == nullptr && length > 0) {
        return Status::InvalidArgument("Read requires non-null dst");
    }
    std::lock_guard<std::mutex> lock(mu_);
    auto it = (region_id == 0 && !regions_.empty()) ? regions_.begin() : regions_.find(region_id);
    if (region_id == 0 && !regions_.empty()) {
        for (auto iter = regions_.begin(); iter != regions_.end(); ++iter) {
            if (iter->first < it->first) {
                it = iter;
            }
        }
    }
    if (it == regions_.end()) {
        return Status::NotFound("region_id not found");
    }
    if (offset > it->second.size || length > it->second.size - offset) {
        return Status::OutOfBounds("Read range exceeds registered region");
    }
    if (length > 0) {
        std::memcpy(dst, it->second.ptr + offset, length);
    }
    return Status::Ok();
}

Status ServerRegionTable::Write(uint32_t region_id, uint64_t offset, const void* src,
                                uint32_t length, uint64_t channel_id, uint32_t imm_tag) {
    if (src == nullptr && length > 0) {
        return Status::InvalidArgument("Write requires non-null src");
    }
    std::lock_guard<std::mutex> lock(mu_);
    auto it = (region_id == 0 && !regions_.empty()) ? regions_.begin() : regions_.find(region_id);
    if (region_id == 0 && !regions_.empty()) {
        for (auto iter = regions_.begin(); iter != regions_.end(); ++iter) {
            if (iter->first < it->first) {
                it = iter;
            }
        }
    }
    if (it == regions_.end()) {
        return Status::NotFound("region_id not found");
    }
    if (offset > it->second.size || length > it->second.size - offset) {
        return Status::OutOfBounds("Write range exceeds registered region");
    }
    if (length > 0) {
        std::memcpy(it->second.ptr + offset, src, length);
    }
    if (imm_tag != 0) {
        RecordLogEntryLocked(channel_id, imm_tag, 0);
    }
    return Status::Ok();
}

Status ServerRegionTable::CompareAndSwap(uint32_t region_id, uint64_t offset, uint64_t expected,
                                         uint64_t desired, uint64_t* old_out,
                                         uint64_t channel_id, uint32_t imm_tag) {
    if (old_out == nullptr) {
        return Status::InvalidArgument("CompareAndSwap requires non-null old_out");
    }
    std::lock_guard<std::mutex> lock(mu_);
    auto it = (region_id == 0 && !regions_.empty()) ? regions_.begin() : regions_.find(region_id);
    if (region_id == 0 && !regions_.empty()) {
        for (auto iter = regions_.begin(); iter != regions_.end(); ++iter) {
            if (iter->first < it->first) {
                it = iter;
            }
        }
    }
    if (it == regions_.end()) {
        return Status::NotFound("region_id not found");
    }
    if (offset > it->second.size || sizeof(uint64_t) > it->second.size - offset) {
        return Status::OutOfBounds("CAS range exceeds registered region");
    }
    if ((reinterpret_cast<uintptr_t>(it->second.ptr + offset) % alignof(uint64_t)) != 0) {
        return Status::InvalidArgument("CAS target must be 8-byte aligned");
    }

    auto* target = reinterpret_cast<uint64_t*>(it->second.ptr + offset);
    if (!IsCasUid(expected)) {
        const uint64_t cur = __atomic_load_n(target, __ATOMIC_SEQ_CST);
        if (IsCasUid(cur)) {
            return Status::Again("CAS target temporarily claimed by in-flight 2-phase CAS UID");
        }
    }
    uint64_t exp = expected;
    __atomic_compare_exchange_n(target, &exp, desired, /*weak=*/false,
                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    *old_out = exp;

    if (imm_tag != 0) {
        RecordLogEntryLocked(channel_id, imm_tag, exp);
    }
    return Status::Ok();
}

Status ServerRegionTable::FetchAndAdd(uint32_t region_id, uint64_t offset, uint64_t add_val,
                                      uint64_t* old_out, uint64_t channel_id, uint32_t imm_tag) {
    if (old_out == nullptr) {
        return Status::InvalidArgument("FetchAndAdd requires non-null old_out");
    }
    std::lock_guard<std::mutex> lock(mu_);
    auto it = (region_id == 0 && !regions_.empty()) ? regions_.begin() : regions_.find(region_id);
    if (region_id == 0 && !regions_.empty()) {
        for (auto iter = regions_.begin(); iter != regions_.end(); ++iter) {
            if (iter->first < it->first) {
                it = iter;
            }
        }
    }
    if (it == regions_.end()) {
        return Status::NotFound("region_id not found");
    }
    if (offset > it->second.size || sizeof(uint64_t) > it->second.size - offset) {
        return Status::OutOfBounds("FAA range exceeds registered region");
    }
    if ((reinterpret_cast<uintptr_t>(it->second.ptr + offset) % alignof(uint64_t)) != 0) {
        return Status::InvalidArgument("FAA target must be 8-byte aligned");
    }

    auto* target = reinterpret_cast<uint64_t*>(it->second.ptr + offset);
    uint64_t cur = __atomic_load_n(target, __ATOMIC_SEQ_CST);
    while (true) {
        if (IsCasUid(cur)) {
            return Status::Again("FAA target temporarily claimed by in-flight 2-phase CAS UID");
        }
        const uint64_t desired = cur + add_val;
        if (__atomic_compare_exchange_n(target, &cur, desired, /*weak=*/false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            break;
        }
    }
    *old_out = cur;

    if (imm_tag != 0) {
        RecordLogEntryLocked(channel_id, imm_tag, cur);
    }
    return Status::Ok();
}

void ServerRegionTable::SetExternalLogReader(ExternalLogReader reader) {
    std::lock_guard<std::mutex> lock(mu_);
    external_log_reader_ = std::move(reader);
}

Status ServerRegionTable::ReadCompletionLog(uint64_t channel_id, CompletionLogSlot* out_slots,
                                            size_t slot_count) const {
    if (out_slots == nullptr || slot_count == 0) {
        return Status::InvalidArgument("ReadCompletionLog requires non-null buffer");
    }
    ExternalLogReader ext_reader;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = logs_.find(channel_id);
        if (it != logs_.end()) {
            const size_t copy_n = std::min(slot_count, it->second->slots.size());
            std::memcpy(out_slots, it->second->slots.data(), copy_n * sizeof(CompletionLogSlot));
            if (slot_count > copy_n) {
                std::memset(out_slots + copy_n, 0,
                            (slot_count - copy_n) * sizeof(CompletionLogSlot));
            }
            return Status::Ok();
        }
        ext_reader = external_log_reader_;
    }
    if (ext_reader && ext_reader(channel_id, out_slots, slot_count)) {
        return Status::Ok();
    }
    std::memset(out_slots, 0, slot_count * sizeof(CompletionLogSlot));
    return Status::Ok();
}

void ServerRegionTable::RecordLogEntryLocked(uint64_t channel_id, uint32_t imm_tag,
                                             uint64_t cas_old_value) {
    auto& ptr = logs_[channel_id];
    if (!ptr) {
        ptr = std::make_unique<LogArray>();
    }
    const uint16_t slot = UnpackImmSlot(imm_tag);
    const uint16_t ts = UnpackImmTimestamp(imm_tag);
    if (slot < ptr->slots.size()) {
        ptr->slots[slot].time_stamp = ts;
        ptr->slots[slot].finished = 1;
        ptr->slots[slot].cas_old_value = cas_old_value;
    }
}

// ==================== InflightTracker ====================

InflightTracker::InflightTracker(size_t capacity) : slots_(capacity > 0 ? capacity : kDefaultLogSlots) {}

bool InflightTracker::Begin(const OpDesc& op,
                            uint16_t* slot_out,
                            uint16_t* timestamp_out,
                            bool snapshot_payload) {
    if (slot_out == nullptr || timestamp_out == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    const size_t n = slots_.size();
    for (size_t i = 0; i < n; ++i) {
        const size_t idx = (cursor_ + i) % n;
        if (!slots_[idx].active) {
            InflightRecord& rec = slots_[idx];
            rec.active = true;
            rec.slot = static_cast<uint16_t>(idx);
            rec.time_stamp = NextTimestampLocked();
            rec.op = op;
            if (snapshot_payload && op.op == OpType::kWrite &&
                op.semantics == OpSemantics::kExactlyOnce && op.local_buf != nullptr &&
                op.length > 0) {
                rec.write_snapshot.resize(op.length);
                std::memcpy(rec.write_snapshot.data(), op.local_buf, op.length);
            } else if (!rec.write_snapshot.empty()) {
                rec.write_snapshot.clear();
            }
            cursor_ = (idx + 1) % n;
            ++active_count_;
            *slot_out = rec.slot;
            *timestamp_out = rec.time_stamp;
            return true;
        }
    }
    return false;
}

void InflightTracker::Complete(uint16_t slot) {
    std::lock_guard<std::mutex> lock(mu_);
    if (slot < slots_.size() && slots_[slot].active) {
        slots_[slot].active = false;
        if (!slots_[slot].write_snapshot.empty()) {
            slots_[slot].write_snapshot.clear();
        }
        if (active_count_ > 0) {
            --active_count_;
        }
    }
}

std::vector<InflightRecord> InflightTracker::ActiveRecords() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<InflightRecord> result;
    result.reserve(active_count_);
    for (const auto& rec : slots_) {
        if (rec.active) {
            result.push_back(rec);
        }
    }
    return result;
}

FailureClass InflightTracker::Classify(const InflightRecord& rec,
                                       const CompletionLogSlot* remote_log,
                                       size_t log_count,
                                       uint64_t* recovered_cas_old) {
    if (remote_log != nullptr && rec.slot < log_count) {
        const CompletionLogSlot& remote = remote_log[rec.slot];
        if (remote.finished != 0 && remote.time_stamp != 0 &&
            remote.time_stamp == rec.time_stamp) {
            if (recovered_cas_old != nullptr) {
                *recovered_cas_old = remote.cas_old_value;
            }
            return FailureClass::kPostFailure;
        }
    }
    return FailureClass::kPreFailure;
}

size_t InflightTracker::ActiveCount() const {
    std::lock_guard<std::mutex> lock(mu_);
    return active_count_;
}

uint16_t InflightTracker::NextTimestampLocked() {
    uint16_t ts = next_timestamp_++;
    if (next_timestamp_ > 0x3FFFu) {
        next_timestamp_ = 1;
    }
    if (ts == 0) {
        ts = 1;
    }
    return ts;
}

}  // namespace raid
