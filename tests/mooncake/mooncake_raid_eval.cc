// Mooncake Transfer Engine + R-AID Hardware Evaluation Suite
//
// Strictly binds all P2PHANDSHAKE, RDMA, and TcpBond traffic to the
// experimental 10.10.1.0/24 data-plane interfaces (`mlx5_2` / `ens1f0` and
// `mlx5_3` / `ens1f1`). Refuses to run on cluster management NICs.

#include <arpa/inet.h>
#include <glog/logging.h>
#include <numa.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <numeric>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "transfer_engine.h"
#include "transport/raid_transport/raid_transport.h"

namespace {

using Clock = std::chrono::steady_clock;

uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now().time_since_epoch())
            .count());
}

void EnforceExperimentalEndpoint(const std::string& host_port) {
    const auto colon = host_port.find(':');
    const std::string host =
        (colon == std::string::npos) ? host_port : host_port.substr(0, colon);
    if (host.rfind("128.110.", 0) == 0 ||
        (host.rfind("10.10.1.", 0) != 0 && host != "127.0.0.1")) {
        std::fprintf(stderr,
                     "FATAL: endpoint '%s' is outside 10.10.1.0/24 experimental "
                     "data plane!\n",
                     host_port.c_str());
        std::exit(2);
    }
}

std::pair<std::string, uint16_t> SplitHostPort(const std::string& hp) {
    EnforceExperimentalEndpoint(hp);
    const auto colon = hp.find(':');
    if (colon == std::string::npos) {
        std::fprintf(stderr, "FATAL: expected ip:port, got '%s'\n", hp.c_str());
        std::exit(2);
    }
    return {hp.substr(0, colon),
            static_cast<uint16_t>(std::stoi(hp.substr(colon + 1)))};
}

std::string BuildTwoNicMatrixJson() {
    // Primary rail: mlx5_2 (ens1f0, 10.10.1.1 / 10.10.1.3)
    // Secondary/backup rail: mlx5_3 (ens1f1, 10.10.1.2 / 10.10.1.4)
    std::ostringstream oss;
    oss << "{";
    for (int n = 0; n < 8; ++n) {
        if (n > 0) oss << ", ";
        oss << "\"cpu:" << n << "\": [[\"mlx5_2\"], [\"mlx5_3\"]]";
    }
    oss << "}";
    return oss.str();
}

constexpr size_t kPoolBytes = 256ULL * 1024ULL * 1024ULL;  // 256 MiB
constexpr uint64_t kKvSeedMagic = 0x4D435F524149445FULL;   // "MC_RAID_"

uint64_t ExpectedSlotWord(uint64_t slot_idx, uint64_t gen) {
    return kKvSeedMagic ^ (slot_idx * 0x9E3779B97F4A7C15ULL) ^
           (gen * 0xBF58476D1CE4E5B9ULL);
}

void* AllocAlignedPool(size_t bytes) {
    if (numa_available() == 0 && numa_max_node() >= 4) {
        void* p = numa_alloc_onnode(bytes, 4);
        if (p != nullptr) return p;
    }
    void* p = nullptr;
    if (posix_memalign(&p, 4096, bytes) != 0) return nullptr;
    return p;
}

void FreeAlignedPool(void* ptr, size_t bytes) {
    if (!ptr) return;
    if (numa_available() == 0 && numa_max_node() >= 4) {
        numa_free(ptr, bytes);
    } else {
        free(ptr);
    }
}

struct NicRestoreGuard {
    bool cut = false;
    void CutEns1f0() {
        cut = true;
        int rc = std::system("sudo -n ip link set ens1f0 down");
        (void)rc;
    }
    void Restore() {
        if (!cut) return;
        int r1 = std::system("sudo -n ip link set ens1f0 up");
        int r2 = std::system(
            "sudo -n ip route replace 10.10.1.3/32 dev ens1f0 src 10.10.1.1 "
            ">/dev/null 2>&1 || true");
        (void)r1;
        (void)r2;
        cut = false;
    }
    ~NicRestoreGuard() { Restore(); }
};

std::atomic<bool> g_target_running{true};
void HandleSignal(int) { g_target_running.store(false); }

mooncake::Transport* SetupEngine(mooncake::TransferEngine* engine,
                                 const std::string& local_hp,
                                 const std::string& protocol) {
    auto [ip, port] = SplitHostPort(local_hp);
    int rc = engine->init("P2PHANDSHAKE", local_hp, ip, port);
    if (rc != 0) {
        std::fprintf(stderr, "engine->init failed rc=%d\n", rc);
        return nullptr;
    }
    const std::string matrix = BuildTwoNicMatrixJson();
    void* args[2] = {const_cast<char*>(matrix.c_str()), nullptr};
    mooncake::Transport* xport = engine->installTransport(protocol, args);
    if (!xport) {
        std::fprintf(stderr, "installTransport(%s) failed\n", protocol.c_str());
        return nullptr;
    }
    return xport;
}

bool WaitBatchWithTimeout(mooncake::TransferEngine* engine,
                          mooncake::BatchID bid,
                          size_t num_tasks,
                          uint64_t timeout_ms,
                          bool* timed_out_out = nullptr) {
    if (timed_out_out) *timed_out_out = false;
    const uint64_t deadline_ns = NowNs() + timeout_ms * 1000000ULL;
    std::vector<uint8_t> done(num_tasks, 0);
    size_t completed = 0;
    bool any_failed = false;

    while (completed < num_tasks) {
        for (size_t i = 0; i < num_tasks; ++i) {
            if (done[i]) continue;
            mooncake::TransferStatus st{};
            auto s = engine->getTransferStatus(bid, i, st);
            if (!s.ok()) {
                done[i] = 1;
                ++completed;
                any_failed = true;
                continue;
            }
            if (st.s == mooncake::TransferStatusEnum::COMPLETED) {
                done[i] = 1;
                ++completed;
            } else if (st.s == mooncake::TransferStatusEnum::FAILED) {
                done[i] = 1;
                ++completed;
                any_failed = true;
            }
        }
        if (completed >= num_tasks) break;
        if (NowNs() >= deadline_ns) {
            if (timed_out_out) *timed_out_out = true;
            return false;
        }
    }
    return !any_failed;
}

int RunTarget(const std::string& local_hp, const std::string& protocol,
              const std::string& notify_log_path) {
    signal(SIGINT, HandleSignal);
    signal(SIGTERM, HandleSignal);

    auto engine = std::make_unique<mooncake::TransferEngine>(false);
    mooncake::Transport* xport = SetupEngine(engine.get(), local_hp, protocol);
    if (!xport) return 1;

    void* pool = AllocAlignedPool(kPoolBytes);
    if (!pool) return 1;

    // Seed target pool with deterministic 4 KiB KV page signatures for READs.
    const size_t num_pages = kPoolBytes / 4096;
    for (size_t p = 0; p < num_pages; ++p) {
        auto* words = reinterpret_cast<uint64_t*>(
            static_cast<uint8_t*>(pool) + p * 4096);
        const uint64_t sig = ExpectedSlotWord(p, 1);
        words[0] = sig;
        words[(4096 / sizeof(uint64_t)) - 1] = sig ^ 0xA5A5A5A55A5A5A5AULL;
    }

    int rc = engine->registerLocalMemory(pool, kPoolBytes, "cpu:4", true, true);
    if (rc != 0) {
        std::fprintf(stderr, "registerLocalMemory failed rc=%d\n", rc);
        FreeAlignedPool(pool, kPoolBytes);
        return 1;
    }

    {
        std::ofstream ofs(notify_log_path, std::ios::trunc);
    }

    const std::string actual_ep = engine->getLocalIpAndPort();
    std::printf("TARGET_READY endpoint=%s protocol=%s addr=0x%" PRIxPTR
                " bytes=%zu\n",
                actual_ep.c_str(), protocol.c_str(),
                reinterpret_cast<uintptr_t>(pool), kPoolBytes);
    std::fflush(stdout);

    size_t total_notifies = 0;
    while (g_target_running.load(std::memory_order_relaxed)) {
        std::vector<mooncake::TransferMetadata::NotifyDesc> notifies;
        if (engine->getNotifies(notifies) == 0 && !notifies.empty()) {
            std::ofstream ofs(notify_log_path, std::ios::app);
            for (const auto& nd : notifies) {
                // Parse "kv_slot=<slot>:gen=<gen>" if present and verify KV page!
                int kv_ok = 1;
                unsigned long slot = 0, gen = 0;
                if (std::sscanf(nd.notify_msg.c_str(),
                                "kv_slot=%lu:gen=%lu", &slot, &gen) == 2) {
                    const size_t byte_off = slot * 4096;
                    if (byte_off + 4096 <= kPoolBytes) {
                        const auto* w = reinterpret_cast<const uint64_t*>(
                            static_cast<const uint8_t*>(pool) + byte_off);
                        const uint64_t exp = ExpectedSlotWord(slot, gen);
                        if (w[0] != exp ||
                            w[(4096 / sizeof(uint64_t)) - 1] !=
                                (exp ^ 0xA5A5A5A55A5A5A5AULL)) {
                            kv_ok = 0;
                        }
                    }
                }
                ofs << nd.name << "," << nd.notify_msg << "," << kv_ok << "\n";
                ++total_notifies;
            }
            ofs.flush();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    std::printf("TARGET_EXIT notifies=%zu\n", total_notifies);
    std::fflush(stdout);
    engine->unregisterLocalMemory(pool);
    FreeAlignedPool(pool, kPoolBytes);
    return 0;
}

uint64_t ResolveRemoteBaseAddr(mooncake::TransferEngine* engine,
                               mooncake::SegmentHandle seg,
                               const std::string& target_hp) {
    std::vector<mooncake::SegmentBufferInfo> bufs;
    if (engine->getSegmentBuffers(seg, bufs) == 0 && !bufs.empty()) {
        return bufs[0].addr;
    }
    std::fprintf(stderr, "getSegmentBuffers(%s) returned empty\n",
                 target_hp.c_str());
    return 0;
}

int RunSteady(const std::string& local_hp, const std::string& target_hp,
              const std::string& protocol, const std::string& op_str,
              size_t block_bytes, size_t batch_size, double duration_sec) {
    auto engine = std::make_unique<mooncake::TransferEngine>(false);
    mooncake::Transport* xport = SetupEngine(engine.get(), local_hp, protocol);
    if (!xport) return 1;

    void* local_pool = AllocAlignedPool(kPoolBytes);
    if (!local_pool) return 1;
    std::memset(local_pool, 0x5A, kPoolBytes);

    if (engine->registerLocalMemory(local_pool, kPoolBytes, "cpu:4", true,
                                    true) != 0) {
        FreeAlignedPool(local_pool, kPoolBytes);
        return 1;
    }

    auto seg = engine->openSegment(target_hp);
    if (seg == static_cast<mooncake::SegmentHandle>(-1)) {
        std::fprintf(stderr, "openSegment(%s) failed\n", target_hp.c_str());
        engine->unregisterLocalMemory(local_pool);
        FreeAlignedPool(local_pool, kPoolBytes);
        return 1;
    }
    const uint64_t remote_base =
        ResolveRemoteBaseAddr(engine.get(), seg, target_hp);
    if (remote_base == 0) return 1;

    const auto opcode = (op_str == "read")
                            ? mooncake::TransferRequest::READ
                            : mooncake::TransferRequest::WRITE;
    const size_t max_slots =
        std::max<size_t>(1, (kPoolBytes / 2) / block_bytes);

    auto run_one_batch = [&](size_t cursor, uint64_t* lat_ns_out) -> bool {
        const uint64_t t0 = NowNs();
        mooncake::BatchID bid = engine->allocateBatchID(batch_size);
        std::vector<mooncake::TransferRequest> reqs(batch_size);
        for (size_t i = 0; i < batch_size; ++i) {
            const size_t slot = (cursor + i) % max_slots;
            reqs[i].opcode = opcode;
            reqs[i].source =
                static_cast<uint8_t*>(local_pool) + slot * block_bytes;
            reqs[i].target_id = seg;
            reqs[i].target_offset = remote_base + slot * block_bytes;
            reqs[i].length = block_bytes;
        }
        auto s = engine->submitTransfer(bid, reqs);
        if (!s.ok()) {
            engine->freeBatchID(bid);
            return false;
        }
        bool ok = WaitBatchWithTimeout(engine.get(), bid, batch_size, 5000);
        engine->freeBatchID(bid);
        if (lat_ns_out) *lat_ns_out = NowNs() - t0;
        return ok;
    };

    // Warmup 250 ms
    const uint64_t warm_end = NowNs() + 250000000ULL;
    size_t cursor = 0;
    while (NowNs() < warm_end) {
        if (!run_one_batch(cursor, nullptr)) {
            std::fprintf(stderr, "Warmup batch failed\n");
            return 1;
        }
        cursor += batch_size;
    }

    // Pipeline depth = 2 batches for throughput + batch RTT measurement
    static constexpr int kPipe = 2;
    struct PipeSlot {
        mooncake::BatchID bid = mooncake::INVALID_BATCH_ID;
        uint64_t t_start_ns = 0;
        bool active = false;
    };
    PipeSlot pipe[kPipe]{};
    std::vector<uint64_t> batch_lats_ns;
    batch_lats_ns.reserve(65536);

    auto submit_slot = [&](PipeSlot& ps) -> bool {
        ps.t_start_ns = NowNs();
        ps.bid = engine->allocateBatchID(batch_size);
        std::vector<mooncake::TransferRequest> reqs(batch_size);
        for (size_t i = 0; i < batch_size; ++i) {
            const size_t slot = (cursor + i) % max_slots;
            reqs[i].opcode = opcode;
            reqs[i].source =
                static_cast<uint8_t*>(local_pool) + slot * block_bytes;
            reqs[i].target_id = seg;
            reqs[i].target_offset = remote_base + slot * block_bytes;
            reqs[i].length = block_bytes;
        }
        cursor += batch_size;
        auto s = engine->submitTransfer(ps.bid, reqs);
        if (!s.ok()) {
            engine->freeBatchID(ps.bid);
            ps.active = false;
            return false;
        }
        ps.active = true;
        return true;
    };

    const uint64_t t_begin = NowNs();
    const uint64_t t_end =
        t_begin + static_cast<uint64_t>(duration_sec * 1e9);
    uint64_t completed_batches = 0;

    for (int p = 0; p < kPipe; ++p) {
        if (!submit_slot(pipe[p])) return 1;
    }

    int idx = 0;
    while (NowNs() < t_end) {
        PipeSlot& ps = pipe[idx];
        if (!WaitBatchWithTimeout(engine.get(), ps.bid, batch_size, 5000)) {
            std::fprintf(stderr, "Timed batch failed\n");
            return 1;
        }
        batch_lats_ns.push_back(NowNs() - ps.t_start_ns);
        engine->freeBatchID(ps.bid);
        ps.active = false;
        ++completed_batches;
        if (NowNs() < t_end) {
            if (!submit_slot(ps)) return 1;
        }
        idx = (idx + 1) % kPipe;
    }

    for (int p = 0; p < kPipe; ++p) {
        if (pipe[p].active) {
            if (WaitBatchWithTimeout(engine.get(), pipe[p].bid, batch_size,
                                     5000)) {
                batch_lats_ns.push_back(NowNs() - pipe[p].t_start_ns);
                ++completed_batches;
            }
            engine->freeBatchID(pipe[p].bid);
            pipe[p].active = false;
        }
    }

    const double elapsed_s = (NowNs() - t_begin) * 1e-9;
    const double total_bytes =
        static_cast<double>(completed_batches) * batch_size * block_bytes;
    const double gbps = (total_bytes * 8.0) / (elapsed_s * 1e9);
    const double GBps = total_bytes / (elapsed_s * 1e9);
    const double kblocks_s =
        (static_cast<double>(completed_batches) * batch_size) /
        (elapsed_s * 1e3);

    std::sort(batch_lats_ns.begin(), batch_lats_ns.end());
    auto pct_us = [&](double q) -> double {
        if (batch_lats_ns.empty()) return 0.0;
        const size_t pos = std::min<size_t>(
            batch_lats_ns.size() - 1,
            static_cast<size_t>(q * batch_lats_ns.size()));
        return batch_lats_ns[pos] * 1e-3;
    };

    std::printf(
        "STEADY protocol=%s op=%s block_bytes=%zu batch_size=%zu "
        "gbps=%.3f GBps=%.3f kblocks_s=%.2f p50_batch_us=%.2f "
        "p99_batch_us=%.2f\n",
        protocol.c_str(), op_str.c_str(), block_bytes, batch_size, gbps, GBps,
        kblocks_s, pct_us(0.50), pct_us(0.99));
    std::fflush(stdout);

    engine->unregisterLocalMemory(local_pool);
    FreeAlignedPool(local_pool, kPoolBytes);
    return 0;
}

int RunFailover(const std::string& local_hp, const std::string& target_hp,
                const std::string& protocol, const std::string& mode,
                uint64_t duration_ms) {
    NicRestoreGuard nic_guard;
    auto engine = std::make_unique<mooncake::TransferEngine>(false);
    mooncake::Transport* xport = SetupEngine(engine.get(), local_hp, protocol);
    if (!xport) return 1;

    auto* raid_xport = dynamic_cast<mooncake::RaidTransport*>(xport);
    if (raid_xport) {
        raid_xport->setBlindRetransmit(mode == "blind");
    }

    void* local_pool = AllocAlignedPool(kPoolBytes);
    if (!local_pool) return 1;

    constexpr size_t kBlockBytes = 16384;  // 16 KiB KV block
    constexpr size_t kBatchSize = 32;      // 512 KiB per batch
    constexpr size_t kVerifySlots = 4096;  // 64 MiB verified region
    const size_t client_id =
        std::getenv("MC_CLIENT_ID") ? std::stoull(std::getenv("MC_CLIENT_ID")) : 0;
    const bool ext_cut = (std::getenv("MC_EXTERNAL_CUT") != nullptr);
    const size_t remote_slice_off = (client_id % 4) * (kVerifySlots * kBlockBytes);

    for (size_t s = 0; s < kVerifySlots; ++s) {
        auto* w = reinterpret_cast<uint64_t*>(
            static_cast<uint8_t*>(local_pool) + s * kBlockBytes);
        const uint64_t sig = ExpectedSlotWord(client_id * kVerifySlots + s, 77);
        w[0] = sig;
        w[(kBlockBytes / sizeof(uint64_t)) - 1] =
            sig ^ 0xA5A5A5A55A5A5A5AULL;
    }

    if (engine->registerLocalMemory(local_pool, kPoolBytes, "cpu:4", true,
                                    true) != 0) {
        FreeAlignedPool(local_pool, kPoolBytes);
        return 1;
    }

    auto seg = engine->openSegment(target_hp);
    if (seg == static_cast<mooncake::SegmentHandle>(-1)) return 1;
    const uint64_t remote_base =
        ResolveRemoteBaseAddr(engine.get(), seg, target_hp) + remote_slice_off;
    if (remote_base == remote_slice_off) return 1;

    // Warmup 200 ms so QPs on mlx5_2 are hot.
    for (int w = 0; w < 32; ++w) {
        mooncake::BatchID bid = engine->allocateBatchID(kBatchSize);
        std::vector<mooncake::TransferRequest> reqs(kBatchSize);
        for (size_t i = 0; i < kBatchSize; ++i) {
            const size_t slot = (w * kBatchSize + i) % kVerifySlots;
            reqs[i].opcode = mooncake::TransferRequest::WRITE;
            reqs[i].source =
                static_cast<uint8_t*>(local_pool) + slot * kBlockBytes;
            reqs[i].target_id = seg;
            reqs[i].target_offset = remote_base + slot * kBlockBytes;
            reqs[i].length = kBlockBytes;
        }
        if (engine->submitTransfer(bid, reqs).ok()) {
            (void)WaitBatchWithTimeout(engine.get(), bid, kBatchSize, 3000);
        }
        engine->freeBatchID(bid);
    }

    constexpr uint64_t kBucketMs = 10;
    const size_t num_buckets =
        std::max<size_t>(1, duration_ms / kBucketMs + 600);
    std::vector<uint64_t> bucket_bytes(num_buckets, 0);

    const uint64_t t_start = NowNs();
    const uint64_t cut_at_ns = t_start + 800ULL * 1000000ULL;  // Cut at 800 ms
    const uint64_t t_stop = t_start + duration_ms * 1000000ULL;

    std::atomic<bool> stop_cutter{false};
    std::atomic<uint64_t> actual_cut_ns{0};
    std::thread cutter([&]() {
        while (!stop_cutter.load(std::memory_order_relaxed)) {
            const uint64_t now = NowNs();
            if (now >= cut_at_ns) {
                actual_cut_ns.store(now, std::memory_order_release);
                if (!ext_cut) {
                    nic_guard.CutEns1f0();
                }
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    size_t cursor = 0;
    uint64_t ok_batches = 0;
    uint64_t failed_batches = 0;
    uint64_t max_batch_lat_ns_after_cut = 0;
    uint64_t first_ok_after_cut_ns = 0;

    while (NowNs() < t_stop) {
        const uint64_t bt0 = NowNs();
        mooncake::BatchID bid = engine->allocateBatchID(kBatchSize);
        std::vector<mooncake::TransferRequest> reqs(kBatchSize);
        for (size_t i = 0; i < kBatchSize; ++i) {
            const size_t slot = (cursor + i) % kVerifySlots;
            reqs[i].opcode = mooncake::TransferRequest::WRITE;
            reqs[i].source =
                static_cast<uint8_t*>(local_pool) + slot * kBlockBytes;
            reqs[i].target_id = seg;
            reqs[i].target_offset = remote_base + slot * kBlockBytes;
            reqs[i].length = kBlockBytes;
        }
        cursor += kBatchSize;

        bool batch_ok = false;
        if (engine->submitTransfer(bid, reqs).ok()) {
            bool timed_out = false;
            batch_ok = WaitBatchWithTimeout(engine.get(), bid, kBatchSize, 6000,
                                            &timed_out);
        }
        const uint64_t bt1 = NowNs();
        engine->freeBatchID(bid);

        const uint64_t cut_ts = actual_cut_ns.load(std::memory_order_acquire);
        if (batch_ok) {
            ++ok_batches;
            const size_t bidx =
                static_cast<size_t>((bt1 - t_start) / (kBucketMs * 1000000ULL));
            if (bidx < bucket_bytes.size()) {
                bucket_bytes[bidx] += kBatchSize * kBlockBytes;
            }
            if (cut_ts != 0 && bt1 > cut_ts) {
                if (first_ok_after_cut_ns == 0 && bt0 >= cut_ts) {
                    first_ok_after_cut_ns = bt1;
                }
                max_batch_lat_ns_after_cut =
                    std::max(max_batch_lat_ns_after_cut, bt1 - bt0);
            }
        } else {
            ++failed_batches;
            if (cut_ts != 0) {
                max_batch_lat_ns_after_cut =
                    std::max(max_batch_lat_ns_after_cut, bt1 - bt0);
            }
        }
    }

    stop_cutter.store(true);
    if (cutter.joinable()) cutter.join();

    // Verify KV payload integrity on surviving path (if engine can still READ).
    uint64_t kv_corrupt = 0;
    void* read_buf = static_cast<uint8_t*>(local_pool) + (kPoolBytes / 2);
    std::memset(read_buf, 0, 64 * kBlockBytes);
    {
        mooncake::BatchID vbid = engine->allocateBatchID(64);
        std::vector<mooncake::TransferRequest> vreqs(64);
        for (size_t i = 0; i < 64; ++i) {
            vreqs[i].opcode = mooncake::TransferRequest::READ;
            vreqs[i].source = static_cast<uint8_t*>(read_buf) + i * kBlockBytes;
            vreqs[i].target_id = seg;
            vreqs[i].target_offset = remote_base + i * kBlockBytes;
            vreqs[i].length = kBlockBytes;
        }
        if (engine->submitTransfer(vbid, vreqs).ok() &&
            WaitBatchWithTimeout(engine.get(), vbid, 64, 2000)) {
            for (size_t i = 0; i < 64; ++i) {
                const auto* w = reinterpret_cast<const uint64_t*>(
                    static_cast<const uint8_t*>(read_buf) + i * kBlockBytes);
                const uint64_t exp = ExpectedSlotWord(client_id * kVerifySlots + i, 77);
                if (w[0] != exp ||
                    w[(kBlockBytes / sizeof(uint64_t)) - 1] !=
                        (exp ^ 0xA5A5A5A55A5A5A5AULL)) {
                    ++kv_corrupt;
                }
            }
        } else {
            kv_corrupt = 64;
        }
        engine->freeBatchID(vbid);
    }

    mooncake::RaidTransport::StatsSnapshot rstats{};
    if (raid_xport) {
        rstats = raid_xport->collectStats();
    }

    const size_t report_buckets =
        std::min<size_t>(bucket_bytes.size(), duration_ms / kBucketMs);
    for (size_t b = 0; b < report_buckets; ++b) {
        const double gbps =
            (static_cast<double>(bucket_bytes[b]) * 8.0) /
            (static_cast<double>(kBucketMs) * 1e6);
        std::printf("TIMELINE_ROW mode=%s t_ms=%zu gbps=%.3f\n", mode.c_str(),
                    b * kBucketMs, gbps);
    }

    const double max_stall_ms = max_batch_lat_ns_after_cut * 1e-6;
    std::printf(
        "FAILOVER_SUMMARY protocol=%s mode=%s ok_batches=%" PRIu64
        " failed_batches=%" PRIu64 " max_stall_ms=%.3f kv_corrupt=%" PRIu64
        " failovers=%" PRIu64 " ops_dc=%" PRIu64
        " retransmits=%" PRIu64 " skipped=%" PRIu64 "\n",
        protocol.c_str(), mode.c_str(), ok_batches, failed_batches,
        max_stall_ms, kv_corrupt, rstats.failovers, rstats.ops_rdma_dc,
        rstats.pre_failure_retransmits, rstats.post_failure_skipped);
    std::fflush(stdout);

    nic_guard.Restore();
    engine->unregisterLocalMemory(local_pool);
    FreeAlignedPool(local_pool, kPoolBytes);
    return 0;
}

int RunNotifyFault(const std::string& local_hp, const std::string& target_hp,
                   const std::string& protocol, size_t total_batches) {
    NicRestoreGuard nic_guard;
    setenv("MC_ENABLE_RDMA_NOTIFY", "1", 1);
    setenv("MC_RDMA_NOTIFY_OOB_FALLBACK", "0", 1);

    auto engine = std::make_unique<mooncake::TransferEngine>(false);
    mooncake::Transport* xport = SetupEngine(engine.get(), local_hp, protocol);
    if (!xport) return 1;

    void* local_pool = AllocAlignedPool(kPoolBytes);
    if (!local_pool) return 1;

    constexpr size_t kPageBytes = 4096;
    const size_t client_id =
        std::getenv("MC_CLIENT_ID") ? std::stoull(std::getenv("MC_CLIENT_ID")) : 0;
    const bool ext_cut = (std::getenv("MC_EXTERNAL_CUT") != nullptr);
    const uint64_t pace_ms =
        std::getenv("MC_NOTIFY_PACE_MS") ? std::stoull(std::getenv("MC_NOTIFY_PACE_MS")) : 0;
    const size_t slot_base = client_id * 1024;
    for (size_t b = 0; b < total_batches; ++b) {
        const size_t slot = slot_base + b;
        auto* w = reinterpret_cast<uint64_t*>(
            static_cast<uint8_t*>(local_pool) + b * kPageBytes);
        const uint64_t exp = ExpectedSlotWord(slot, 99);
        w[0] = exp;
        w[(kPageBytes / sizeof(uint64_t)) - 1] =
            exp ^ 0xA5A5A5A55A5A5A5AULL;
    }

    if (engine->registerLocalMemory(local_pool, kPoolBytes, "cpu:4", true,
                                    true) != 0) {
        FreeAlignedPool(local_pool, kPoolBytes);
        return 1;
    }

    auto seg = engine->openSegment(target_hp);
    if (seg == static_cast<mooncake::SegmentHandle>(-1)) return 1;
    const uint64_t remote_base =
        ResolveRemoteBaseAddr(engine.get(), seg, target_hp);
    if (remote_base == 0) return 1;

    size_t submit_ok = 0;
    size_t batch_completed = 0;
    size_t batch_failed = 0;
    const size_t cut_batch = total_batches / 3;

    for (size_t b = 0; b < total_batches; ++b) {
        if (!ext_cut && b == cut_batch) {
            nic_guard.CutEns1f0();
        }
        const size_t slot = slot_base + b;
        mooncake::BatchID bid = engine->allocateBatchID(1);
        std::vector<mooncake::TransferRequest> reqs(1);
        reqs[0].opcode = mooncake::TransferRequest::WRITE;
        reqs[0].source = static_cast<uint8_t*>(local_pool) + b * kPageBytes;
        reqs[0].target_id = seg;
        reqs[0].target_offset = remote_base + slot * kPageBytes;
        reqs[0].length = kPageBytes;

        mooncake::TransferMetadata::NotifyDesc nd{};
        nd.name = "c" + std::to_string(client_id) + "_kv_block_" + std::to_string(b);
        nd.notify_msg = "kv_slot=" + std::to_string(slot) + ":gen=99";

        auto st = engine->submitTransferWithNotify(bid, reqs, nd);
        if (st.ok()) {
            ++submit_ok;
            if (WaitBatchWithTimeout(engine.get(), bid, 1, 4500)) {
                ++batch_completed;
            } else {
                ++batch_failed;
            }
        } else {
            ++batch_failed;
        }
        engine->freeBatchID(bid);
        if (pace_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(pace_ms));
        }
    }

    // Give target 150 ms to flush notify log file before harness inspects it.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    nic_guard.Restore();

    std::printf(
        "NOTIFY_CLIENT protocol=%s total=%zu submit_ok=%zu completed=%zu "
        "failed=%zu\n",
        protocol.c_str(), total_batches, submit_ok, batch_completed,
        batch_failed);
    std::fflush(stdout);

    engine->unregisterLocalMemory(local_pool);
    FreeAlignedPool(local_pool, kPoolBytes);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    FLAGS_logtostderr = 1;
    FLAGS_minloglevel = 2;  // ERROR only during timed runs unless overridden
    google::InitGoogleLogging(argv[0]);

    if (argc < 2) {
        std::fprintf(stderr,
                     "Usage:\n"
                     "  %s target <local_ip:port> <rdma|raid> [notify_log]\n"
                     "  %s steady <local_ip:port> <target_ip:port> <rdma|raid> "
                     "<write|read> <block_bytes> <batch_size> <duration_sec>\n"
                     "  %s failover <local_ip:port> <target_ip:port> "
                     "<rdma|raid> <selective|blind|stock> <duration_ms>\n"
                     "  %s notify_fault <local_ip:port> <target_ip:port> "
                     "<rdma|raid> <total_batches>\n",
                     argv[0], argv[0], argv[0], argv[0]);
        return 1;
    }

    const std::string cmd = argv[1];
    if (cmd == "target" && argc >= 4) {
        const std::string log_path =
            (argc >= 5) ? argv[4] : "/tmp/mooncake_target_notifies.txt";
        return RunTarget(argv[2], argv[3], log_path);
    }
    if (cmd == "steady" && argc >= 9) {
        return RunSteady(argv[2], argv[3], argv[4], argv[5],
                         std::stoull(argv[6]), std::stoull(argv[7]),
                         std::stod(argv[8]));
    }
    if (cmd == "failover" && argc >= 7) {
        return RunFailover(argv[2], argv[3], argv[4], argv[5],
                           std::stoull(argv[6]));
    }
    if (cmd == "notify_fault" && argc >= 6) {
        return RunNotifyFault(argv[2], argv[3], argv[4], std::stoull(argv[5]));
    }

    std::fprintf(stderr, "Invalid arguments for '%s'\n", cmd.c_str());
    return 1;
}
