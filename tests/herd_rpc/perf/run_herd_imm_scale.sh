#!/bin/bash
# 5-trial multi-QP high-concurrency (depth=16 per QP) evaluation of R-AID's
# sharded inbound `imm_cq` pool (`ibv_cq_ex`):
#   1) Dual-node 25 GbE scaling (`node-0 -> node-1`, Q = 1, 2, 4, 8, 16; 16..256 in-flight)
#   2) Uncapped >20 Mops/s ConnectX-5 responder-contention ablation (`10.10.1.1`, Q = 12, 192 in-flight, K = 1 vs 2 vs 4)
#
# Strict cluster safety: ONLY experimental ConnectX-5 10.10.1.0/24 interfaces are used.

set -euo pipefail

ROOT=/users/X1aoyang/Varuna
BIN=${ROOT}/tests/herd_rpc/build/herd_rpc_bench
OUT=${ROOT}/tests/herd_rpc/perf
LOG=${OUT}/logs
IP=10.10.1.3
LOCAL_IP=10.10.1.1
PORT=18515
LOCAL_PORT=18615
DEV=mlx5_2
MN_SSH=${MN_SSH:-node-1.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us}

mkdir -p "${LOG}"
cmake --build "${ROOT}/build" -j"$(nproc)" --target raid_core raid_dc_mlx5 raid
cmake --build "${ROOT}/tests/herd_rpc/build" -j"$(nproc)" --target herd_rpc_bench

ssh -o BatchMode=yes "${MN_SSH}" 'pkill -x herd_rpc_bench >/dev/null 2>&1 || true; sleep 0.2; rm -f /tmp/herd_rpc_bench'
scp -q "${BIN}" "${MN_SSH}:/tmp/herd_rpc_bench"
ssh -o BatchMode=yes "${MN_SSH}" 'chmod +x /tmp/herd_rpc_bench'

start_remote_server() {
  local shards=$1
  ssh -o BatchMode=yes "${MN_SSH}" "pkill -x herd_rpc_bench >/dev/null 2>&1 || true; sleep 0.2; ulimit -l unlimited; RAID_IMM_SHARDS=${shards} nohup /tmp/herd_rpc_bench server ${IP} ${PORT} ${DEV} ${DEV} >/tmp/herd_bench_server.log 2>&1 </dev/null &"
  local i
  for i in $(seq 1 30); do
    if ssh -o BatchMode=yes "${MN_SSH}" 'grep -q listening /tmp/herd_bench_server.log'; then
      return 0
    fi
    sleep 0.15
  done
  ssh -o BatchMode=yes "${MN_SSH}" 'cat /tmp/herd_bench_server.log' >&2 || true
  return 1
}

stop_all_servers() {
  pkill -x herd_rpc_bench >/dev/null 2>&1 || true
  ssh -o BatchMode=yes "${MN_SSH}" 'pkill -x herd_rpc_bench >/dev/null 2>&1 || true' || true
}
trap stop_all_servers EXIT

ulimit -l unlimited
: > "${LOG}/imm_scale.log"
: > "${LOG}/imm_uncapped.log"

TRIALS=${TRIALS:-5}
SCALE_SEC=${SCALE_SEC:-0.8}
QPS_LIST=${QPS_LIST:-"1 2 4 8 16"}
SHARDS_LIST=${SHARDS_LIST:-"1 2 4"}
DEPTH=${DEPTH:-16}

# Part 1: Dual-Node 25 GbE Multi-QP Scaling (node-0 -> node-1)
for trial in $(seq 1 "${TRIALS}"); do
  for qps in ${QPS_LIST}; do
    for shards in ${SHARDS_LIST}; do
      start_remote_server "${shards}"
      which_sys="varuna"
      if [[ "${shards}" == "4" ]]; then
        which_sys="both"
      fi
      echo "SCALE_TRIAL ${trial} QPS ${qps} SHARDS ${shards}" | tee -a "${LOG}/imm_scale.log"
      "${BIN}" scale "${IP}" "${PORT}" "${DEV}" "${SCALE_SEC}" "${qps}" "${DEPTH}" "${which_sys}" "${DEV}" | tee -a "${LOG}/imm_scale.log"
      ssh -o BatchMode=yes "${MN_SSH}" 'pkill -x herd_rpc_bench >/dev/null 2>&1 || true'
    done
  done
done

# Part 2: Uncapped >20 Mops/s ConnectX-5 Responder-Contention Ablation (10.10.1.1, Q=12, depth=16)
for trial in $(seq 1 "${TRIALS}"); do
  for shards in ${SHARDS_LIST}; do
    pkill -x herd_rpc_bench >/dev/null 2>&1 || true
    sleep 0.2
    RAID_IMM_SHARDS="${shards}" "${BIN}" server "${LOCAL_IP}" "${LOCAL_PORT}" "${DEV}" "${DEV}" >/tmp/local_herd_srv.log 2>&1 &
    for i in $(seq 1 30); do
      grep -q listening /tmp/local_herd_srv.log 2>/dev/null && break
      sleep 0.1
    done
    which_sys="varuna"
    if [[ "${shards}" == "4" ]]; then
      which_sys="both"
    fi
    echo "UNCAPPED_TRIAL ${trial} QPS 12 SHARDS ${shards}" | tee -a "${LOG}/imm_uncapped.log"
    "${BIN}" scale "${LOCAL_IP}" "${LOCAL_PORT}" "${DEV}" "${SCALE_SEC}" 12 "${DEPTH}" "${which_sys}" "${DEV}" | tee -a "${LOG}/imm_uncapped.log"
    pkill -x herd_rpc_bench >/dev/null 2>&1 || true
  done
done

python3 - "${OUT}" <<'PY'
import pathlib, re, sys

out = pathlib.Path(sys.argv[1])
logs = out / "logs"

def median(vals):
    s = sorted(vals)
    mid = len(s) // 2
    return s[mid] if len(s) % 2 else 0.5 * (s[mid - 1] + s[mid])

def parse_scale_log(log_path, marker_re):
    rows = ["system,imm_shards,qps,depth,inflight,trial,mops,kops,p50_us,p99_us"]
    groups = {}
    trial = 0
    for line in log_path.read_text().splitlines():
        mt = re.search(marker_re, line)
        if mt:
            trial = int(mt.group(1))
        m = re.search(
            r"SCALE system=(\S+) imm_shards=(\d+) qps=(\d+) depth=(\d+) inflight=(\d+) "
            r"mops=([0-9.]+) kops=([0-9.]+) p50_ns=(\d+) p99_ns=(\d+)",
            line,
        )
        if m:
            raw_sys = m.group(1)
            shards = int(m.group(2))
            qps = int(m.group(3))
            depth = int(m.group(4))
            inflight = int(m.group(5))
            mops = float(m.group(6))
            kops = float(m.group(7))
            p50_us = int(m.group(8)) / 1000.0
            p99_us = int(m.group(9)) / 1000.0
            sys_key = "herd_native" if raw_sys == "herd_native" else f"raid_k{shards}"
            rows.append(
                f"{sys_key},{shards},{qps},{depth},{inflight},{trial},"
                f"{mops:.4f},{kops:.2f},{p50_us:.3f},{p99_us:.3f}"
            )
            groups.setdefault((sys_key, qps, inflight), []).append((mops, kops, p50_us, p99_us))
    return rows, groups

rows1, groups1 = parse_scale_log(logs / "imm_scale.log", r"SCALE_TRIAL (\d+)")
(out / "herd_imm_scale_trials.csv").write_text("\n".join(rows1) + "\n")

sum1 = ["system,qps,inflight,trials,median_mops,median_kops,median_p50_us,median_p99_us"]
for (sys_key, qps, inflight), vals in sorted(groups1.items(), key=lambda x: (x[0][1], x[0][0])):
    sum1.append(
        f"{sys_key},{qps},{inflight},{len(vals)},"
        f"{median([v[0] for v in vals]):.4f},{median([v[1] for v in vals]):.2f},"
        f"{median([v[2] for v in vals]):.3f},{median([v[3] for v in vals]):.3f}"
    )
(out / "herd_imm_scale_summary.csv").write_text("\n".join(sum1) + "\n")

rows2, groups2 = parse_scale_log(logs / "imm_uncapped.log", r"UNCAPPED_TRIAL (\d+)")
(out / "herd_imm_uncapped_trials.csv").write_text("\n".join(rows2) + "\n")

sum2 = ["system,qps,inflight,trials,median_mops,median_kops,median_p50_us,median_p99_us"]
for (sys_key, qps, inflight), vals in sorted(groups2.items(), key=lambda x: x[0][0]):
    sum2.append(
        f"{sys_key},{qps},{inflight},{len(vals)},"
        f"{median([v[0] for v in vals]):.4f},{median([v[1] for v in vals]):.2f},"
        f"{median([v[2] for v in vals]):.3f},{median([v[3] for v in vals]):.3f}"
    )
(out / "herd_imm_uncapped_summary.csv").write_text("\n".join(sum2) + "\n")
print(f"wrote scale ({len(rows1)-1} rows) and uncapped ({len(rows2)-1} rows) CSVs")
PY
