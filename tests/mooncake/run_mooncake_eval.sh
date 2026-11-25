#!/bin/bash
# Multi-trial Mooncake Transfer Engine + R-AID Hardware Evaluation
#
# Strictly restricts all P2PHANDSHAKE, RDMA, and TcpBond traffic to 10.10.1.0/24
# (`ens1f0`/`mlx5_2` and `ens1f1`/`mlx5_3`). Restores `ens1f0` on exit.

set -euo pipefail

ROOT=/users/X1aoyang/Varuna
MC_TEST=${ROOT}/tests/mooncake
BUILD=${MC_TEST}/build
BIN=${BUILD}/mooncake_raid_eval
RES=${MC_TEST}/results
LOG=${RES}/logs
MN_SSH=${MN_SSH:-node-1.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us}

TRIALS=${TRIALS:-5}
STEADY_SEC=${STEADY_SEC:-1.5}
FAILOVER_MS=${FAILOVER_MS:-6000}
NOTIFY_BATCHES=${NOTIFY_BATCHES:-64}

mkdir -p "${LOG}"

restore_all() {
  sudo -n ip link set ens1f0 up >/dev/null 2>&1 || true
  sudo -n ip route replace 10.10.1.3/32 dev ens1f0 src 10.10.1.1 >/dev/null 2>&1 || true
  ssh -o BatchMode=yes "${MN_SSH}" "pkill -9 -x mooncake_raid_eval >/dev/null 2>&1 || true" || true
  local i
  for i in $(seq 1 40); do
    if ibstat mlx5_2 2>/dev/null | grep -q "State: Active"; then
      break
    fi
    sleep 0.25
  done
}
trap restore_all EXIT

wait_links_healthy() {
  sudo -n ip link set ens1f0 up >/dev/null 2>&1 || true
  sudo -n ip route replace 10.10.1.3/32 dev ens1f0 src 10.10.1.1 >/dev/null 2>&1 || true
  local i
  for i in $(seq 1 40); do
    if ibstat mlx5_2 2>/dev/null | grep -q "State: Active" && \
       ibstat mlx5_3 2>/dev/null | grep -q "State: Active"; then
      return 0
    fi
    sleep 0.25
  done
  echo "ERROR: mlx5_2 or mlx5_3 not Active on node-0" >&2
  return 1
}

cmake --build "${ROOT}/third_party/Mooncake/build-raid" -j16
cmake --build "${BUILD}" -j16
cp "${ROOT}/third_party/Mooncake/build-raid/mooncake-common/libasio.so" "${BUILD}/libasio.so"

ssh -o BatchMode=yes "${MN_SSH}" "pkill -9 -x mooncake_raid_eval >/dev/null 2>&1 || true; sleep 0.3; mkdir -p /tmp/mc_eval; rm -f /tmp/mc_eval/mooncake_raid_eval"
scp -q "${BIN}" "${BUILD}/libasio.so" "${MN_SSH}:/tmp/mc_eval/"

start_target() {
  local proto=$1
  local extra_env=${2:-""}
  ssh -o BatchMode=yes "${MN_SSH}" "pkill -9 -x mooncake_raid_eval >/dev/null 2>&1 || true; sleep 0.25; rm -f /tmp/mc_target.log /tmp/mc_notifies.txt; ulimit -l unlimited; env ${extra_env} nohup /tmp/mc_eval/mooncake_raid_eval target 10.10.1.4:15200 ${proto} /tmp/mc_notifies.txt >/tmp/mc_target.log 2>&1 </dev/null &"
  local i line
  for i in $(seq 1 50); do
    line=$(ssh -o BatchMode=yes "${MN_SSH}" "grep '^TARGET_READY ' /tmp/mc_target.log 2>/dev/null || true")
    if [[ -n "${line}" ]]; then
      echo "${line}" | sed -n 's/.*endpoint=\([^ ]*\).*/\1/p'
      return 0
    fi
    sleep 0.2
  done
  echo "ERROR: target failed to start for ${proto}" >&2
  ssh -o BatchMode=yes "${MN_SSH}" "cat /tmp/mc_target.log" >&2 || true
  return 1
}

stop_target() {
  ssh -o BatchMode=yes "${MN_SSH}" "pkill -9 -x mooncake_raid_eval >/dev/null 2>&1 || true" || true
}

ulimit -l unlimited

# 1. Steady-state KV-block goodput & batch latency (5 trials x {write, read} x {4K, 16K, 64K})
STEADY_CSV="${RES}/mooncake_steady_trials.csv"
echo "trial,protocol,op,block_bytes,batch_size,gbps,GBps,kblocks_s,p50_batch_us,p99_batch_us" > "${STEADY_CSV}"

for trial in $(seq 1 "${TRIALS}"); do
  echo "=== STEADY TRIAL ${trial}/${TRIALS} ==="
  for proto in rdma raid; do
    wait_links_healthy
    ep=$(start_target "${proto}")
    for op in write read; do
      for blk in 4096 16384 65536; do
        out=$("${BIN}" steady 10.10.1.2:15201 "${ep}" "${proto}" "${op}" "${blk}" 64 "${STEADY_SEC}" 2>"${LOG}/steady_${proto}_${op}_${blk}_t${trial}.err")
        echo "${out}"
        python3 - "${trial}" "${out}" "${STEADY_CSV}" <<'PY'
import re, sys
trial, line, csv_path = sys.argv[1:]
m = re.search(
    r"STEADY protocol=(\S+) op=(\S+) block_bytes=(\d+) batch_size=(\d+) "
    r"gbps=([0-9.]+) GBps=([0-9.]+) kblocks_s=([0-9.]+) "
    r"p50_batch_us=([0-9.]+) p99_batch_us=([0-9.]+)",
    line,
)
if not m:
    raise SystemExit(f"failed to parse STEADY line: {line}")
with open(csv_path, "a", encoding="utf-8") as f:
    f.write(f"{trial}," + ",".join(m.groups()) + "\n")
PY
      done
    done
    stop_target
  done
done

# 2. Live ens1f0 link-cut failover timeline & selective slice replay (5 trials)
FAILOVER_CSV="${RES}/mooncake_failover_trials.csv"
TIMELINE_CSV="${RES}/mooncake_failover_timelines.csv"
echo "trial,protocol,mode,ok_batches,failed_batches,max_stall_ms,kv_corrupt,failovers,ops_dc,retransmits,skipped" > "${FAILOVER_CSV}"
echo "trial,mode,t_ms,gbps" > "${TIMELINE_CSV}"

for trial in $(seq 1 "${TRIALS}"); do
  echo "=== FAILOVER TRIAL ${trial}/${TRIALS} ==="
  for spec in "raid:selective" "raid:blind" "rdma:stock"; do
    proto="${spec%%:*}"
    mode="${spec##*:}"
    wait_links_healthy
    ep=$(start_target "${proto}")
    log_file="${LOG}/failover_${mode}_t${trial}.log"
    "${BIN}" failover 10.10.1.2:15201 "${ep}" "${proto}" "${mode}" "${FAILOVER_MS}" > "${log_file}" 2>"${LOG}/failover_${mode}_t${trial}.err"
    stop_target
    wait_links_healthy
    grep '^FAILOVER_SUMMARY ' "${log_file}"
    python3 - "${trial}" "${log_file}" "${FAILOVER_CSV}" "${TIMELINE_CSV}" <<'PY'
import pathlib, re, sys
trial, log_path, fail_csv, tl_csv = sys.argv[1:]
lines = pathlib.Path(log_path).read_text().splitlines()
with open(tl_csv, "a", encoding="utf-8") as tf:
    for ln in lines:
        tm = re.match(r"TIMELINE_ROW mode=(\S+) t_ms=(\d+) gbps=([0-9.]+)", ln)
        if tm:
            tf.write(f"{trial},{tm.group(1)},{tm.group(2)},{tm.group(3)}\n")
for ln in lines:
    sm = re.match(
        r"FAILOVER_SUMMARY protocol=(\S+) mode=(\S+) ok_batches=(\d+) "
        r"failed_batches=(\d+) max_stall_ms=([0-9.]+) kv_corrupt=(\d+) "
        r"failovers=(\d+) ops_dc=(\d+) retransmits=(\d+) skipped=(\d+)",
        ln,
    )
    if sm:
        with open(fail_csv, "a", encoding="utf-8") as ff:
            ff.write(f"{trial}," + ",".join(sm.groups()) + "\n")
PY
  done
done

# 3. Witnessed Exactly-Once submitTransferWithNotify under link cut (5 trials)
NOTIFY_CSV="${RES}/mooncake_notify_trials.csv"
echo "trial,protocol,total,client_completed,client_failed,target_unique_delivered,target_lost,target_duplicated,kv_corrupt" > "${NOTIFY_CSV}"

for trial in $(seq 1 "${TRIALS}"); do
  echo "=== NOTIFY FAULT TRIAL ${trial}/${TRIALS} ==="
  for proto in raid rdma; do
    wait_links_healthy
    ep=$(start_target "${proto}" "MC_ENABLE_RDMA_NOTIFY=1 MC_RDMA_NOTIFY_OOB_FALLBACK=0")
    cline=$("${BIN}" notify_fault 10.10.1.2:15201 "${ep}" "${proto}" "${NOTIFY_BATCHES}" 2>"${LOG}/notify_${proto}_t${trial}.err")
    scp -q "${MN_SSH}:/tmp/mc_notifies.txt" "${LOG}/notifies_${proto}_t${trial}.txt" || : > "${LOG}/notifies_${proto}_t${trial}.txt"
    stop_target
    wait_links_healthy
    python3 - "${trial}" "${proto}" "${cline}" "${LOG}/notifies_${proto}_t${trial}.txt" "${NOTIFY_CSV}" <<'PY'
import pathlib, re, sys
trial, proto, cline, nfile, out_csv = sys.argv[1:]
m = re.search(r"total=(\d+) submit_ok=(\d+) completed=(\d+) failed=(\d+)", cline)
total = int(m.group(1))
completed = int(m.group(3))
failed = int(m.group(4))
seen = {}
corrupt = 0
if pathlib.Path(nfile).is_file():
    for ln in pathlib.Path(nfile).read_text().splitlines():
        if not ln.strip():
            continue
        parts = ln.split(",")
        name = parts[0]
        kv_ok = int(parts[2]) if len(parts) >= 3 else 1
        seen[name] = seen.get(name, 0) + 1
        if kv_ok == 0:
            corrupt += 1
unique_deliv = len(seen)
dups = sum(c - 1 for c in seen.values() if c > 1)
lost = max(0, total - unique_deliv)
row = f"{trial},{proto},{total},{completed},{failed},{unique_deliv},{lost},{dups},{corrupt}"
print("NOTIFY_ROW", row)
with open(out_csv, "a", encoding="utf-8") as f:
    f.write(row + "\n")
PY
  done
done

python3 "${MC_TEST}/plot_mooncake.py"
echo "ALL MOONCAKE EVALUATIONS COMPLETED!"
