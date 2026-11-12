// Steady-state one-sided overhead of native RC versus R-AID.
//
// Each trial is one measurement window on an already-connected RC.
// Native and R-AID run back to back inside the trial, on the same QP
// and the same payload. Warmup completions are not recorded. One factor
// moves at a time:
//   pingpong   opcode, 8 bytes, one outstanding WR
//   latency    Read/Write size, one outstanding WR
//   bandwidth  Read/Write size, batch fixed at 16
//   depth      Read/Write batch, payload fixed at 4096 bytes
//   pattern    NCCL, batch, transaction, RPC at fixed shapes
//
// R-AID writes and fetch-and-add append a completion log. Reads do not.
// CAS uses the two-step extended-status path. This process does not
// bring a link down.
//
//   raid_micro <local.json> <target.json> [trials]

#include "zQP.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace zrdma;

namespace {

constexpr int kMaxWr = 64;
constexpr size_t kAlloc = 32ull << 20;

struct Samples {
    std::vector<double> us;
    void add(double value) { us.push_back(value); }
    double pct(double p) const {
        if (us.empty()) {
            return 0;
        }
        std::vector<double> sorted = us;
        std::sort(sorted.begin(), sorted.end());
        size_t index = static_cast<size_t>((sorted.size() - 1) * p);
        return sorted[index];
    }
    double mean() const {
        if (us.empty()) {
            return 0;
        }
        double sum = 0;
        for (double value : us) {
            sum += value;
        }
        return sum / static_cast<double>(us.size());
    }
    double sum() const {
        double total = 0;
        for (double value : us) {
            total += value;
        }
        return total;
    }
};

double now_us() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double, std::micro>(clock::now().time_since_epoch()).count();
}

[[noreturn]] void die(const char *what) {
    std::fprintf(stderr, "raid_micro: %s\n", what);
    std::exit(1);
}

int poll_one(ibv_cq *cq) {
    ibv_wc wc{};
    double start = now_us();
    while (true) {
        int n = ibv_poll_cq(cq, 1, &wc);
        if (n < 0) {
            return -1;
        }
        if (n > 0) {
            return wc.status == IBV_WC_SUCCESS ? 0 : -1;
        }
        if (now_us() - start > 2000000.0) {
            return -1;
        }
    }
}

struct Chain {
    ibv_send_wr wr[kMaxWr]{};
    ibv_sge sge[kMaxWr]{};
    int n = 0;
};

void link_chain(Chain *chain) {
    for (int i = 0; i < chain->n; i++) {
        chain->wr[i].next = (i + 1 < chain->n) ? &chain->wr[i + 1] : nullptr;
        chain->wr[i].sg_list = &chain->sge[i];
        chain->wr[i].num_sge = 1;
        chain->wr[i].wr_id = 1;
        chain->wr[i].send_flags = (i + 1 == chain->n) ? IBV_SEND_SIGNALED : 0;
    }
}

Chain make_rw(bool write, void *local, uint32_t lkey, uint64_t remote, uint32_t rkey, int n, size_t size) {
    Chain chain;
    chain.n = n;
    for (int i = 0; i < n; i++) {
        uint64_t off = static_cast<uint64_t>(i) * size;
        chain.sge[i].addr = reinterpret_cast<uint64_t>(local) + off;
        chain.sge[i].length = static_cast<uint32_t>(size);
        chain.sge[i].lkey = lkey;
        chain.wr[i].opcode = write ? IBV_WR_RDMA_WRITE : IBV_WR_RDMA_READ;
        chain.wr[i].wr.rdma.remote_addr = remote + off;
        chain.wr[i].wr.rdma.rkey = rkey;
    }
    link_chain(&chain);
    return chain;
}

Chain make_cas(void *local, uint32_t lkey, uint64_t remote, uint32_t rkey) {
    Chain chain;
    chain.n = 1;
    chain.sge[0].addr = reinterpret_cast<uint64_t>(local);
    chain.sge[0].length = 8;
    chain.sge[0].lkey = lkey;
    chain.wr[0].opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
    chain.wr[0].wr.atomic.remote_addr = remote;
    chain.wr[0].wr.atomic.rkey = rkey;
    chain.wr[0].wr.atomic.compare_add = 0;
    chain.wr[0].wr.atomic.swap = 0;
    link_chain(&chain);
    return chain;
}

Chain make_faa(void *local, uint32_t lkey, uint64_t remote, uint32_t rkey) {
    Chain chain;
    chain.n = 1;
    chain.sge[0].addr = reinterpret_cast<uint64_t>(local);
    chain.sge[0].length = 8;
    chain.sge[0].lkey = lkey;
    chain.wr[0].opcode = IBV_WR_ATOMIC_FETCH_AND_ADD;
    chain.wr[0].wr.atomic.remote_addr = remote;
    chain.wr[0].wr.atomic.rkey = rkey;
    chain.wr[0].wr.atomic.compare_add = 1;
    link_chain(&chain);
    return chain;
}

Chain make_txn(void *local, uint32_t lkey, uint64_t remote, uint32_t rkey) {
    Chain chain;
    chain.n = 4;
    chain.sge[0].addr = reinterpret_cast<uint64_t>(local);
    chain.sge[0].length = 8;
    chain.sge[0].lkey = lkey;
    chain.wr[0].opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
    chain.wr[0].wr.atomic.remote_addr = remote;
    chain.wr[0].wr.atomic.rkey = rkey;
    // compare == swap, so every iteration hits. A one-shot 0->1 CAS would
    // miss after the first call and change the operation under test.
    chain.wr[0].wr.atomic.compare_add = 0;
    chain.wr[0].wr.atomic.swap = 0;
    for (int i = 1; i < 4; i++) {
        uint64_t off = 4096ull * static_cast<uint64_t>(i);
        chain.sge[i].addr = reinterpret_cast<uint64_t>(local) + off;
        chain.sge[i].length = 64;
        chain.sge[i].lkey = lkey;
        chain.wr[i].opcode = IBV_WR_RDMA_READ;
        chain.wr[i].wr.rdma.remote_addr = remote + off;
        chain.wr[i].wr.rdma.rkey = rkey;
    }
    link_chain(&chain);
    return chain;
}

int post_native(zQP *qp, Chain *chain) {
    ibv_qp *verbs = qp->m_requestors[0]->qp_;
    ibv_send_wr *bad = nullptr;
    if (ibv_post_send(verbs, chain->wr, &bad) != 0) {
        return -1;
    }
    return poll_one(qp->m_requestors[0]->cq_);
}

int post_raid(zQP *qp, Chain *chain, bool logged) {
    ibv_send_wr *bad = nullptr;
    return z_post_send(qp, chain->wr, &bad, logged, 0, false, -1);
}

void emit(const char *kind, const char *op, const char *system, size_t bytes, int batch, int trial,
          const Samples &samples, double payload_bytes) {
    double total_us = samples.sum();
    double gbps = 0;
    double kops = 0;
    if (total_us > 0) {
        kops = static_cast<double>(samples.us.size()) * batch * 1000.0 / total_us;
        gbps = payload_bytes * 8.0 / total_us / 1000.0;
    }
    std::printf(
        "RESULT kind=%s op=%s system=%s bytes=%zu batch=%d trial=%d n=%zu "
        "p25_us=%.3f p50_us=%.3f p75_us=%.3f p99_us=%.3f mean_us=%.3f kops=%.3f gbps=%.4f\n",
        kind, op, system, bytes, batch, trial, samples.us.size(), samples.pct(0.25), samples.pct(0.50),
        samples.pct(0.75), samples.pct(0.99), samples.mean(), kops, gbps);
    std::fflush(stdout);
}

void run_repeat(const char *kind, const char *op, const char *system, size_t bytes, int batch, int warmup, int iters,
                double payload_per_iter, Chain chain, zQP *qp, bool raid, bool logged, int trial) {
    link_chain(&chain);
    for (int i = 0; i < warmup; i++) {
        int rc = raid ? post_raid(qp, &chain, logged) : post_native(qp, &chain);
        if (rc != 0) {
            die("warmup post failed");
        }
    }
    Samples samples;
    samples.us.reserve(static_cast<size_t>(iters));
    for (int i = 0; i < iters; i++) {
        double t0 = now_us();
        int rc = raid ? post_raid(qp, &chain, logged) : post_native(qp, &chain);
        double t1 = now_us();
        if (rc != 0) {
            die("measured post failed");
        }
        samples.add(t1 - t0);
    }
    emit(kind, op, system, bytes, batch, trial, samples, payload_per_iter * iters);
}

struct Ends {
    zEndpoint *ep = nullptr;
    zPD *pd = nullptr;
    zQP *rpc = nullptr;
    zQP *qp = nullptr;
    void *local = nullptr;
    ibv_mr *mr = nullptr;
    uint64_t remote = 0;
    uint32_t rkey = 0;
};

Ends connect(const char *local_cfg, const char *remote_cfg) {
    Ends ends;
    rkeyTable *table = new rkeyTable();
    ends.ep = zEP_create(local_cfg);
    if (ends.ep == nullptr) {
        die("zEP_create");
    }
    ends.pd = zPD_create(ends.ep, 1);
    if (ends.pd == nullptr) {
        die("zPD_create");
    }
    zTargetConfig target;
    if (load_config(remote_cfg, &target) != 0) {
        die("load target");
    }
    ends.rpc = zQP_create(ends.pd, ends.ep, table, ZQP_RPC);
    if (zQP_connect(ends.rpc, 0, target.target_ips[0], target.target_ports[0]) != 0) {
        die("rpc connect");
    }
    ends.qp = zQP_create(ends.pd, ends.ep, table, ZQP_ONESIDED);
    if (zQP_connect(ends.qp, 0, target.target_ips[0], target.target_ports[0]) != 0) {
        die("data connect");
    }
    zQP_RPC_Alloc(ends.rpc, &ends.remote, &ends.rkey, kAlloc);
    if (ends.remote == 0) {
        die("remote alloc");
    }
    uint64_t local_addr = 0;
    ends.mr = mr_malloc_create(ends.pd, local_addr, kAlloc);
    if (ends.mr == nullptr) {
        die("local alloc");
    }
    ends.local = reinterpret_cast<void *>(local_addr);
    std::memset(ends.local, 0, kAlloc);
    return ends;
}

// Native immediately followed by R-AID, same chain shape, same trial id.
void cell(Ends *ends, int trial, const char *kind, const char *op, size_t bytes, int batch, int warmup, int iters,
          double payload_per_iter, Chain chain, bool logged) {
    run_repeat(kind, op, "native", bytes, batch, warmup, iters, payload_per_iter, chain, ends->qp, false, false,
               trial);
    run_repeat(kind, op, "raid", bytes, batch, warmup, iters, payload_per_iter, chain, ends->qp, true, logged, trial);
}

void measure(Ends *ends, int trial) {
    void *local = ends->local;
    uint32_t lkey = ends->mr->lkey;
    uint64_t remote = ends->remote;
    uint32_t rkey = ends->rkey;

    cell(ends, trial, "pingpong", "READ", 8, 1, 200, 3000, 8, make_rw(false, local, lkey, remote, rkey, 1, 8), false);
    cell(ends, trial, "pingpong", "WRITE", 8, 1, 200, 3000, 8, make_rw(true, local, lkey, remote, rkey, 1, 8), true);
    cell(ends, trial, "pingpong", "CAS", 8, 1, 200, 3000, 8, make_cas(local, lkey, remote, rkey), true);
    cell(ends, trial, "pingpong", "FAA", 8, 1, 200, 3000, 8, make_faa(local, lkey, remote + 64, rkey), true);

    const size_t lat_sizes[] = {8, 64, 256, 1024, 4096, 16384, 65536};
    for (size_t size : lat_sizes) {
        int iters = size >= 16384 ? 500 : 1000;
        double payload = static_cast<double>(size);
        cell(ends, trial, "latency", "READ", size, 1, 50, iters, payload,
             make_rw(false, local, lkey, remote, rkey, 1, size), false);
        cell(ends, trial, "latency", "WRITE", size, 1, 50, iters, payload,
             make_rw(true, local, lkey, remote, rkey, 1, size), true);
    }

    const size_t bw_sizes[] = {64, 256, 1024, 4096, 16384, 65536, 262144, 1048576};
    for (size_t size : bw_sizes) {
        int iters = size >= 262144 ? 24 : size >= 16384 ? 48 : 80;
        double payload = static_cast<double>(size) * 16.0;
        cell(ends, trial, "bandwidth", "READ", size, 16, 8, iters, payload,
             make_rw(false, local, lkey, remote, rkey, 16, size), false);
        cell(ends, trial, "bandwidth", "WRITE", size, 16, 8, iters, payload,
             make_rw(true, local, lkey, remote, rkey, 16, size), true);
    }

    const int depths[] = {1, 4, 16, 64};
    for (int depth : depths) {
        int iters = depth >= 64 ? 60 : 80;
        double payload = 4096.0 * static_cast<double>(depth);
        cell(ends, trial, "depth", "READ", 4096, depth, 8, iters, payload,
             make_rw(false, local, lkey, remote, rkey, depth, 4096), false);
        cell(ends, trial, "depth", "WRITE", 4096, depth, 8, iters, payload,
             make_rw(true, local, lkey, remote, rkey, depth, 4096), true);
    }

    cell(ends, trial, "pattern", "NCCL", 8, 1, 100, 3000, 8, make_rw(true, local, lkey, remote, rkey, 1, 8), true);
    cell(ends, trial, "pattern", "batch", 64ull * 4096, 64, 20, 120, 64.0 * 4096,
         make_rw(true, local, lkey, remote, rkey, 64, 4096), true);
    cell(ends, trial, "pattern", "transaction", 8 + 3 * 64, 4, 50, 1500, static_cast<double>(8 + 3 * 64),
         make_txn(local, lkey, remote + (1ull << 20), rkey), true);
    cell(ends, trial, "pattern", "RPC", 64, 1, 100, 3000, 64, make_rw(true, local, lkey, remote, rkey, 1, 64), true);
}

}  // namespace

int main(int argc, char **argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: %s <local.json> <target.json> [trials]\n", argv[0]);
        return 1;
    }
    int trials = 10;
    if (argc >= 4) {
        trials = std::atoi(argv[3]);
        if (trials < 1) {
            std::fprintf(stderr, "trials must be >= 1\n");
            return 1;
        }
    }
    Ends ends = connect(argv[1], argv[2]);
    std::printf("CONNECTED remote=0x%lx rkey=%u trials=%d\n", static_cast<unsigned long>(ends.remote), ends.rkey,
                trials);
    std::fflush(stdout);
    for (int trial = 1; trial <= trials; ++trial) {
        std::printf("TRIAL %d/%d\n", trial, trials);
        std::fflush(stdout);
        measure(&ends, trial);
    }
    std::printf("DONE\n");
    return 0;
}
