#include "raid/core/zqp_compat.h"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <sstream>
#include <thread>

namespace raid {
namespace core {

namespace {

void SkipWs(const std::string& s, size_t* pos) {
    while (*pos < s.size() && std::isspace(static_cast<unsigned char>(s[*pos]))) {
        ++(*pos);
    }
}

bool ParseQuotedString(const std::string& s, size_t* pos, std::string* out) {
    SkipWs(s, pos);
    if (*pos >= s.size() || s[*pos] != '"') {
        return false;
    }
    ++(*pos);
    std::string res;
    while (*pos < s.size()) {
        const char ch = s[(*pos)++];
        if (ch == '\\' && *pos < s.size()) {
            res.push_back(s[(*pos)++]);
        } else if (ch == '"') {
            *out = std::move(res);
            return true;
        } else {
            res.push_back(ch);
        }
    }
    return false;
}

bool FindJsonKeyPos(const std::string& json, const std::string& key, size_t* val_pos_out) {
    const std::string needle = "\"" + key + "\"";
    size_t p = 0;
    while ((p = json.find(needle, p)) != std::string::npos) {
        size_t q = p + needle.size();
        SkipWs(json, &q);
        if (q < json.size() && json[q] == ':') {
            ++q;
            SkipWs(json, &q);
            *val_pos_out = q;
            return true;
        }
        p += needle.size();
    }
    return false;
}

bool ExtractStringArray(const std::string& json,
                        const std::string& key,
                        std::vector<std::string>* out) {
    size_t p = 0;
    if (!FindJsonKeyPos(json, key, &p) || p >= json.size() || json[p] != '[') {
        return false;
    }
    ++p;
    out->clear();
    while (p < json.size()) {
        SkipWs(json, &p);
        if (p < json.size() && json[p] == ']') {
            return true;
        }
        std::string item;
        if (!ParseQuotedString(json, &p, &item)) {
            return false;
        }
        out->push_back(std::move(item));
        SkipWs(json, &p);
        if (p < json.size() && json[p] == ',') {
            ++p;
        }
    }
    return false;
}

bool ExtractUintField(const std::string& json, const std::string& key, uint32_t* out) {
    size_t p = 0;
    if (!FindJsonKeyPos(json, key, &p) || p >= json.size()) {
        return false;
    }
    if (json[p] == '"') {
        std::string s;
        if (!ParseQuotedString(json, &p, &s)) return false;
        *out = static_cast<uint32_t>(std::strtoul(s.c_str(), nullptr, 10));
        return true;
    }
    char* endp = nullptr;
    const unsigned long v = std::strtoul(json.c_str() + p, &endp, 10);
    if (endp == json.c_str() + p) {
        return false;
    }
    *out = static_cast<uint32_t>(v);
    return true;
}

}  // namespace

Status LoadNodeConfigFromZqpJson(const std::string& json_path, NodeConfig* out) {
    if (out == nullptr) {
        return Status::InvalidArgument("LoadNodeConfigFromZqpJson requires non-null out");
    }
    std::ifstream ifs(json_path);
    if (!ifs.is_open()) {
        return Status::NotFound("Cannot open zQP JSON config: " + json_path);
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string content = oss.str();

    uint32_t node_id = 0;
    if (!ExtractUintField(content, "node_id", &node_id)) {
        return Status::InvalidArgument("Missing `node_id` in " + json_path);
    }

    std::vector<std::string> mlx_names, eth_names, ips, ports;
    if (!ExtractStringArray(content, "mlx_names", &mlx_names) ||
        !ExtractStringArray(content, "eth_names", &eth_names) ||
        !ExtractStringArray(content, "ips", &ips) ||
        !ExtractStringArray(content, "ports", &ports)) {
        return Status::InvalidArgument("Missing NIC array fields in " + json_path);
    }

    const size_t n = mlx_names.size();
    if (n == 0 || eth_names.size() != n || ips.size() != n || ports.size() != n) {
        return Status::InvalidArgument("Mismatched NIC array lengths in " + json_path);
    }

    out->node_id = node_id;
    out->nics.clear();
    out->nics.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        if (IsForbiddenControlIp(ips[i])) {
            return Status::InvalidArgument("Forbidden management/wildcard IP in zQP config: " +
                                           ips[i]);
        }
        LocalNicConfig nic{};
        nic.nic_id = static_cast<NicId>(i);
        nic.rail_id = static_cast<RailId>(i);
        nic.mlx_name = mlx_names[i];
        nic.eth_name = eth_names[i];
        nic.ip = ips[i];
        nic.ctrl_port = static_cast<uint16_t>(std::strtoul(ports[i].c_str(), nullptr, 10));
        nic.port_num = 1;
        nic.require_ipv4_gid = true;
        out->nics.push_back(std::move(nic));
    }
    return Status::Ok();
}

// ==================== ZqpCompatQueue ====================

namespace {

class CompatAsyncExecutor {
public:
    explicit CompatAsyncExecutor(size_t num_threads = 8) {
        workers_.reserve(num_threads);
        for (size_t i = 0; i < num_threads; ++i) {
            workers_.emplace_back([this]() { WorkerLoop(); });
        }
    }

    ~CompatAsyncExecutor() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : workers_) {
            if (t.joinable()) {
                t.join();
            }
        }
    }

    void Enqueue(std::function<void()> task) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stop_) {
                return;
            }
            tasks_.push_back(std::move(task));
        }
        cv_.notify_one();
    }

private:
    void WorkerLoop() {
        while (true) {
            std::function<void()> fn;
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait(lock, [this]() { return stop_ || !tasks_.empty(); });
                if (tasks_.empty() && stop_) {
                    break;
                }
                fn = std::move(tasks_.front());
                tasks_.pop_front();
            }
            if (fn) {
                fn();
            }
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::deque<std::function<void()>> tasks_;
    std::vector<std::thread> workers_;
};

std::shared_ptr<CompatAsyncExecutor> AcquireCompatExecutor() {
    static std::mutex g_mu;
    static std::weak_ptr<CompatAsyncExecutor> g_exec;
    std::lock_guard<std::mutex> lock(g_mu);
    auto sp = g_exec.lock();
    if (!sp) {
        sp = std::make_shared<CompatAsyncExecutor>(8);
        g_exec = sp;
    }
    return sp;
}

}  // namespace

ZqpCompatQueue::ZqpCompatQueue(Node* node, std::shared_ptr<LogicalQueue> queue)
    : node_(node), queue_(std::move(queue)), async_executor_(AcquireCompatExecutor()) {}

ZqpCompatQueue::~ZqpCompatQueue() {
    std::vector<std::shared_ptr<AsyncOpState>> all;
    {
        std::lock_guard<std::mutex> lock(async_mu_);
        all.reserve(pending_async_.size());
        for (auto& kv : pending_async_) {
            all.push_back(std::move(kv.second));
        }
        pending_async_.clear();
    }
    for (auto& st : all) {
        if (st) {
            std::unique_lock<std::mutex> lk(st->mu);
            st->cv.wait(lk, [&]() { return st->done; });
        }
    }
    async_executor_.reset();
}

bool ZqpCompatQueue::GetRemoteBaseAddr(uint64_t* addr_out, uint32_t* rkey_out) const {
    if (!node_ || !queue_) {
        return false;
    }
    return node_->GetPeerDefaultRegion(queue_->peer_node_id(), addr_out, rkey_out);
}

bool ZqpCompatQueue::Resolve(void* remote_addr,
                             size_t length,
                             RegId* reg_out,
                             uint64_t* off_out) const {
    if (!node_ || !queue_) {
        return false;
    }
    return node_->ResolveRemoteAddress(queue_->peer_node_id(),
                                       reinterpret_cast<uintptr_t>(remote_addr),
                                       length, reg_out, off_out);
}

int ZqpCompatQueue::Read(void* local_addr,
                         uint32_t /*lkey*/,
                         uint64_t length,
                         void* remote_addr,
                         uint32_t /*rkey*/) {
    RegId reg = 0;
    uint64_t off = 0;
    if (!Resolve(remote_addr, static_cast<size_t>(length), &reg, &off)) {
        return -1;
    }
    return queue_->Read(local_addr, off, static_cast<uint32_t>(length), reg).ok() ? 0 : -1;
}

int ZqpCompatQueue::Write(void* local_addr,
                          uint32_t /*lkey*/,
                          uint64_t length,
                          void* remote_addr,
                          uint32_t /*rkey*/) {
    RegId reg = 0;
    uint64_t off = 0;
    if (!Resolve(remote_addr, static_cast<size_t>(length), &reg, &off)) {
        return -1;
    }
    return queue_
               ->Write(local_addr, off, static_cast<uint32_t>(length),
                       OpSemantics::kExactlyOnce, reg)
               .ok()
               ? 0
               : -1;
}

int ZqpCompatQueue::CAS(void* local_addr,
                        uint32_t /*lkey*/,
                        uint64_t new_val,
                        void* remote_addr,
                        uint32_t /*rkey*/) {
    if (local_addr == nullptr) {
        return -1;
    }
    RegId reg = 0;
    uint64_t off = 0;
    if (!Resolve(remote_addr, sizeof(uint64_t), &reg, &off)) {
        return -1;
    }
    uint64_t expected = 0;
    std::memcpy(&expected, local_addr, sizeof(uint64_t));
    uint64_t old_val = 0;
    if (!queue_->CompareAndSwap(&old_val, off, expected, new_val, reg).ok()) {
        return -1;
    }
    std::memcpy(local_addr, &old_val, sizeof(uint64_t));
    return 0;
}

int ZqpCompatQueue::FAA(void* local_addr,
                        uint32_t /*lkey*/,
                        uint64_t add_val,
                        void* remote_addr,
                        uint32_t /*rkey*/,
                        FaaMode mode) {
    if (local_addr == nullptr) {
        return -1;
    }
    RegId reg = 0;
    uint64_t off = 0;
    if (!Resolve(remote_addr, sizeof(uint64_t), &reg, &off)) {
        return -1;
    }
    uint64_t old_val = 0;
    if (!queue_->FetchAndAdd(&old_val, off, add_val, mode, reg).ok()) {
        return -1;
    }
    std::memcpy(local_addr, &old_val, sizeof(uint64_t));
    return 0;
}

uint64_t ZqpCompatQueue::SubmitAsync(std::function<int()> fn) {
    const uint64_t id = next_wr_id_.fetch_add(1, std::memory_order_relaxed);
    auto state = std::make_shared<AsyncOpState>();
    {
        std::lock_guard<std::mutex> lock(async_mu_);
        pending_async_[id] = state;
    }
    auto* exec = static_cast<CompatAsyncExecutor*>(async_executor_.get());
    if (exec != nullptr) {
        exec->Enqueue([state, fn = std::move(fn)]() mutable {
            const int rc = fn();
            {
                std::lock_guard<std::mutex> lk(state->mu);
                state->rc = rc;
                state->done = true;
            }
            state->cv.notify_all();
        });
    } else {
        const int rc = fn();
        std::lock_guard<std::mutex> lk(state->mu);
        state->rc = rc;
        state->done = true;
    }
    return id;
}

int ZqpCompatQueue::ReadAsync(void* local_addr,
                              uint32_t lkey,
                              uint64_t length,
                              void* remote_addr,
                              uint32_t rkey,
                              std::vector<uint64_t>* wr_ids) {
    const uint64_t id = SubmitAsync([=]() { return Read(local_addr, lkey, length, remote_addr, rkey); });
    if (wr_ids != nullptr) {
        wr_ids->push_back(id);
    }
    return 0;
}

int ZqpCompatQueue::WriteAsync(void* local_addr,
                               uint32_t lkey,
                               uint64_t length,
                               void* remote_addr,
                               uint32_t rkey,
                               std::vector<uint64_t>* wr_ids) {
    // Copy caller payload immediately so coroutine reuse of `local_addr` before replay is safe!
    std::vector<uint8_t> copy;
    if (local_addr != nullptr && length > 0) {
        const auto* p = static_cast<const uint8_t*>(local_addr);
        copy.assign(p, p + length);
    }
    const uint64_t id = SubmitAsync([this, copy = std::move(copy), lkey, length, remote_addr, rkey]() mutable {
        return Write(copy.empty() ? nullptr : copy.data(), lkey, length, remote_addr, rkey);
    });
    if (wr_ids != nullptr) {
        wr_ids->push_back(id);
    }
    return 0;
}

int ZqpCompatQueue::CASAsync(void* local_addr,
                             uint32_t /*lkey*/,
                             uint64_t new_val,
                             void* remote_addr,
                             uint32_t /*rkey*/,
                             std::vector<uint64_t>* wr_ids) {
    if (local_addr == nullptr) {
        return -1;
    }
    uint64_t expected = 0;
    std::memcpy(&expected, local_addr, sizeof(uint64_t));
    const uint64_t id = SubmitAsync([this, local_addr, expected, new_val, remote_addr]() {
        RegId reg = 0;
        uint64_t off = 0;
        if (!Resolve(remote_addr, sizeof(uint64_t), &reg, &off)) {
            return -1;
        }
        uint64_t old_val = 0;
        if (!queue_->CompareAndSwap(&old_val, off, expected, new_val, reg).ok()) {
            return -1;
        }
        std::memcpy(local_addr, &old_val, sizeof(uint64_t));
        return 0;
    });
    if (wr_ids != nullptr) {
        wr_ids->push_back(id);
    }
    return 0;
}

int ZqpCompatQueue::FAAAsync(void* local_addr,
                             uint32_t /*lkey*/,
                             uint64_t add_val,
                             void* remote_addr,
                             uint32_t /*rkey*/,
                             std::vector<uint64_t>* wr_ids,
                             FaaMode mode) {
    if (local_addr == nullptr) {
        return -1;
    }
    const uint64_t id = SubmitAsync([this, local_addr, add_val, remote_addr, mode]() {
        RegId reg = 0;
        uint64_t off = 0;
        if (!Resolve(remote_addr, sizeof(uint64_t), &reg, &off)) {
            return -1;
        }
        uint64_t old_val = 0;
        if (!queue_->FetchAndAdd(&old_val, off, add_val, mode, reg).ok()) {
            return -1;
        }
        std::memcpy(local_addr, &old_val, sizeof(uint64_t));
        return 0;
    });
    if (wr_ids != nullptr) {
        wr_ids->push_back(id);
    }
    return 0;
}

int ZqpCompatQueue::PollCompletion(uint64_t wr_id) {
    std::shared_ptr<AsyncOpState> state;
    {
        std::lock_guard<std::mutex> lock(async_mu_);
        auto it = pending_async_.find(wr_id);
        if (it == pending_async_.end()) {
            return 0;
        }
        state = std::move(it->second);
        pending_async_.erase(it);
    }
    if (!state) {
        return 0;
    }
    std::unique_lock<std::mutex> lk(state->mu);
    state->cv.wait(lk, [&]() { return state->done; });
    return state->rc;
}

int ZqpCompatQueue::PollCompletion(std::vector<uint64_t>* wr_ids) {
    if (wr_ids == nullptr) {
        return 0;
    }
    int rc = 0;
    for (uint64_t id : *wr_ids) {
        if (PollCompletion(id) != 0) {
            rc = -1;
        }
    }
    wr_ids->clear();
    return rc;
}

}  // namespace core
}  // namespace raid
