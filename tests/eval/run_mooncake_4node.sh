#!/bin/bash
# 4-Node Mooncake Disaggregated LLM PD Serving Evaluation (3 Prefill Nodes -> 1 Decode Node)
#
# Topology (STRICTLY 10.10.1.0/24 experimental data plane; NEVER touch management NIC enp1s0f0):
#   node-0 (Decode Target): ens1f0=10.10.1.1, ens1f1=10.10.1.2 (P2P listen 10.10.1.2:15200)
#   node-1 (Prefill 0):     ens1f0=10.10.1.3, ens1f1=10.10.1.4
#   node-2 (Prefill 1):     ens1f0=10.10.1.5, ens1f1=10.10.1.6
#   node-3 (Prefill 2):     ens1f0=10.10.1.7, ens1f1=10.10.1.8

set -euo pipefail

ROOT=/users/X1aoyang/Varuna
MC_BUILD=${ROOT}/tests/mooncake/build
BIN=${MC_BUILD}/mooncake_raid_eval
OUT=${ROOT}/tests/eval/results/cluster4n/mooncake
LOG=${OUT}/logs
mkdir -p "${OUT}" "${LOG}"

PREFILL_SSH=(
  "node-1.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us"
  "node-2.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us"
  "node-3.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us"
)
PREFILL_IP1=("10.10.1.4" "10.10.1.6" "10.10.1.8")

TRIALS=${TRIALS:-3}
FAILOVER_MS=${FAILOVER_MS:-5000}
NOTIFY_BATCHES=${NOTIFY_BATCHES:-64}

restore_all() {
  sudo -n ip link set ens1f0 up >/dev/null 2>&1 || true
  sudo -n ip link set ens1f1 up >/dev/null 2>&1 || true
  for p in 3 5 7; do sudo -n ip route replace "10.10.1.${p}/32" dev ens1f0 src 10.10.1.1 >/dev/null 2>&1 || true; done
  for p in 4 6 8; do sudo -n ip route replace "10.10.1.${p}/32" dev ens1f1 src 10.10.1.2 >/dev/null 2>&1 || true; done
  pkill -9 -x mooncake_raid_e >/dev/null 2>&1 || true
  for h in "${PREFILL_SSH[@]}"; do
    ssh -o BatchMode=yes "$h" "pkill -9 -x mooncake_raid_e >/dev/null 2>&1 || true" || true
  done
  for _ in $(seq 1 40); do
    if ibstat mlx5_2 2>/dev/null | grep -q "State: Active"; then break; fi
    sleep 0.25
  done
}
trap restore_all EXIT

wait_decode_healthy() {
  sudo -n ip link set ens1f0 up >/dev/null 2>&1 || true
  for p in 3 5 7; do sudo -n ip route replace "10.10.1.${p}/32" dev ens1f0 src 10.10.1.1 >/dev/null 2>&1 || true; done
  for p in 4 6 8; do sudo -n ip route replace "10.10.1.${p}/32" dev ens1f1 src 10.10.1.2 >/dev/null 2>&1 || true; done
  for _ in $(seq 1 40); do
    if ibstat mlx5_2 2>/dev/null | grep -q "State: Active" && \
       ibstat mlx5_3 2>/dev/null | grep -q "State: Active"; then
      ping -c 1 -W 1 -I ens1f0 10.10.1.3 >/dev/null 2>&1 || true
      ping -c 1 -W 1 -I ens1f0 10.10.1.5 >/dev/null 2>&1 || true
      ping -c 1 -W 1 -I ens1f0 10.10.1.7 >/dev/null 2>&1 || true
      ping -c 1 -W 1 -I ens1f1 10.10.1.4 >/dev/null 2>&1 || true
      ping -c 1 -W 1 -I ens1f1 10.10.1.6 >/dev/null 2>&1 || true
      ping -c 1 -W 1 -I ens1f1 10.10.1.8 >/dev/null 2>&1 || true
      return 0
    fi
    sleep 0.25
  done
  echo "ERROR: Decode mlx5_2/mlx5_3 not Active" >&2
  return 1
}

echo "=== Deploying mooncake_raid_eval + runtime libs to node-1, node-2, node-3 ==="
EXTRA_LIBS=(
  "/lib/x86_64-linux-gnu/libglog.so.0"
  "/lib/x86_64-linux-gnu/libyaml-cpp.so.0.6"
  "/lib/x86_64-linux-gnu/libgflags.so.2.2"
)
for h in "${PREFILL_SSH[@]}"; do
  ssh -o BatchMode=yes "$h" "pkill -9 -x mooncake_raid_e >/dev/null 2>&1 || true; sleep 0.2; mkdir -p /tmp/mc_eval; rm -f /tmp/mc_eval/mooncake_raid_eval"
  scp -q "${BIN}" "${MC_BUILD}/libasio.so" "${EXTRA_LIBS[@]}" "${h}:/tmp/mc_eval/"
done

TARGET_PID=""
start_decode_target() {
  local proto=$1
  local notify_file=$2
  local extra_env=${3:-""}
  pkill -9 -x mooncake_raid_e >/dev/null 2>&1 || true
  sleep 0.3
  rm -f /tmp/mc_decode_target.log "${notify_file}"
  ulimit -l unlimited
  env ${extra_env} LD_LIBRARY_PATH="${MC_BUILD}:${LD_LIBRARY_PATH:-}" \
    "${BIN}" target 10.10.1.2:15200 "${proto}" "${notify_file}" \
    >/tmp/mc_decode_target.log 2>&1 &
  TARGET_PID=$!
  for _ in $(seq 1 50); do
    local line
    line=$(grep '^TARGET_READY ' /tmp/mc_decode_target.log 2>/dev/null || true)
    if [[ -n "${line}" ]]; then
      echo "${line}" | sed -n 's/.*endpoint=\([^ ]*\).*/\1/p'
      return 0
    fi
    sleep 0.15
  done
  echo "ERROR: Decode target failed to start" >&2
  cat /tmp/mc_decode_target.log >&2 || true
  return 1
}

stop_decode_target() {
  if [[ -n "${TARGET_PID}" ]]; then
    kill "${TARGET_PID}" >/dev/null 2>&1 || true
    wait "${TARGET_PID}" >/dev/null 2>&1 || true
    TARGET_PID=""
  fi
  pkill -9 -x mooncake_raid_e >/dev/null 2>&1 || true
}

# 1. 3-Prefill -> 1-Decode Live Failover (Decode node-0 ens1f0 link cut)
FAIL_CSV="${OUT}/mooncake_4n_failover.csv"
TL_CSV="${OUT}/mooncake_4n_timelines.csv"
echo "trial,protocol,mode,client_id,ok_batches,failed_batches,max_stall_ms,kv_corrupt,failovers,ops_dc,retransmits,skipped" > "${FAIL_CSV}"
echo "trial,protocol,mode,client_id,t_ms,gbps" > "${TL_CSV}"

for trial in $(seq 1 "${TRIALS}"); do
  echo "=== [Mooncake 4N Failover] Trial ${trial}/${TRIALS} ==="
  for spec in "raid:selective" "raid:blind" "rdma:stock"; do
    proto=${spec%%:*}
    mode=${spec##*:}
    wait_decode_healthy
    ep=$(start_decode_target "${proto}" "/tmp/mc_4n_dummy.txt")
    echo "  -> proto=${proto} mode=${mode} decode_ep=${ep}"

    # Launch 3 Prefill clients concurrently on node-1, node-2, node-3
    pids=()
    for c in 0 1 2; do
      h="${PREFILL_SSH[$c]}"
      cip="${PREFILL_IP1[$c]}"
      cport=$((15300 + c))
      clog="${LOG}/failover_${mode}_c${c}_t${trial}.log"
      cerr="${LOG}/failover_${mode}_c${c}_t${trial}.err"
      ssh -o BatchMode=yes "$h" "ulimit -l unlimited; MC_CLIENT_ID=${c} MC_EXTERNAL_CUT=1 LD_LIBRARY_PATH=/tmp/mc_eval /tmp/mc_eval/mooncake_raid_eval failover ${cip}:${cport} ${ep} ${proto} ${mode} ${FAILOVER_MS}" \
        >"${clog}" 2>"${cerr}" &
      pids+=($!)
    done

    # Wait 1.2s so all 3 Prefill nodes finish warmup and are streaming at full speed, then cut Decode ens1f0!
    sleep 1.2
    echo "  [FAULT] Cutting Decode node-0 ens1f0 (10.10.1.1) affecting all 3 Prefill nodes..."
    sudo -n ip link set ens1f0 down

    for pid in "${pids[@]}"; do
      wait "${pid}" || true
    done
    stop_decode_target
    wait_decode_healthy

    for c in 0 1 2; do
      clog="${LOG}/failover_${mode}_c${c}_t${trial}.log"
      python3 - "${trial}" "${proto}" "${mode}" "${c}" "${clog}" "${FAIL_CSV}" "${TL_CSV}" <<'PY'
import pathlib, re, sys
trial, proto, mode, cid, logp, fcsv, tlcsv = sys.argv[1:]
txt = pathlib.Path(logp).read_text(errors="replace")
with open(tlcsv, "a") as tf:
    for m in re.finditer(r"TIMELINE_ROW mode=(\S+) t_ms=(\d+) gbps=([0-9.]+)", txt):
        tf.write(f"{trial},{proto},{mode},{cid},{m.group(2)},{m.group(3)}\n")
ms = re.search(
    r"FAILOVER_SUMMARY protocol=(\S+) mode=(\S+) ok_batches=(\d+) failed_batches=(\d+) "
    r"max_stall_ms=([0-9.]+) kv_corrupt=(\d+) failovers=(\d+) ops_dc=(\d+) "
    r"retransmits=(\d+) skipped=(\d+)", txt
)
if ms:
    row = f"{trial},{proto},{mode},{cid}," + ",".join(ms.groups()[2:])
    with open(fcsv, "a") as ff: ff.write(row + "\n")
    print("  FAILOVER_4N", row)
else:
    print(f"  WARN: missing FAILOVER_SUMMARY in {logp}")
PY
    done
  done
done

# 2. 3-Prefill -> 1-Decode submitTransferWithNotify Fault-Injection (Decode ens1f0 cut!)
NOTIFY_CSV="${OUT}/mooncake_4n_notify.csv"
echo "trial,protocol,total_sent,completed_clients,delivered_notifies,kv_verified,delivery_pct" > "${NOTIFY_CSV}"

for trial in $(seq 1 "${TRIALS}"); do
  echo "=== [Mooncake 4N Notify] Trial ${trial}/${TRIALS} ==="
  for proto in raid rdma; do
    wait_decode_healthy
    nfile="${LOG}/notifies_4n_${proto}_t${trial}.txt"
    ep=$(start_decode_target "${proto}" "${nfile}" "MC_ENABLE_RDMA_NOTIFY=1 MC_RDMA_NOTIFY_OOB_FALLBACK=0")

    pids=()
    for c in 0 1 2; do
      h="${PREFILL_SSH[$c]}"
      cip="${PREFILL_IP1[$c]}"
      cport=$((15400 + c))
      clog="${LOG}/notify_${proto}_c${c}_t${trial}.log"
      cerr="${LOG}/notify_${proto}_c${c}_t${trial}.err"
      ssh -o BatchMode=yes "$h" "ulimit -l unlimited; MC_CLIENT_ID=${c} MC_EXTERNAL_CUT=1 MC_NOTIFY_PACE_MS=15 LD_LIBRARY_PATH=/tmp/mc_eval timeout 15 /tmp/mc_eval/mooncake_raid_eval notify_fault ${cip}:${cport} ${ep} ${proto} ${NOTIFY_BATCHES}" \
        >"${clog}" 2>"${cerr}" &
      pids+=($!)
    done

    # Cut Decode ens1f0 after ~400ms (approx 1/3 through the 64 paced batches)
    sleep 0.45
    echo "  [FAULT] Cutting Decode node-0 ens1f0 during 3-Prefill submitTransferWithNotify (${proto})..."
    sudo -n ip link set ens1f0 down

    for pid in "${pids[@]}"; do
      wait "${pid}" || true
    done
    sleep 0.3
    stop_decode_target
    wait_decode_healthy

    python3 - "${trial}" "${proto}" "${NOTIFY_BATCHES}" "${LOG}" "${nfile}" "${NOTIFY_CSV}" <<'PY'
import pathlib, re, sys
trial, proto, per_c, logdir, nfile, ncsv = sys.argv[1:]
per_c = int(per_c)
total_sent = 3 * per_c
completed = 0
for c in range(3):
    p = pathlib.Path(logdir) / f"notify_{proto}_c{c}_t{trial}.log"
    txt = p.read_text(errors="replace") if p.exists() else ""
    m = re.search(r"completed=(\d+)", txt)
    if m: completed += int(m.group(1))
delivered = 0
verified = 0
seen = set()
if pathlib.Path(nfile).exists():
    for line in pathlib.Path(nfile).read_text(errors="replace").splitlines():
        parts = line.strip().split(",")
        if len(parts) == 3 and parts[0] not in seen:
            seen.add(parts[0])
            delivered += 1
            if parts[2] == "1": verified += 1
pct = 100.0 * verified / total_sent if total_sent else 0.0
row = f"{trial},{proto},{total_sent},{completed},{delivered},{verified},{pct:.2f}"
with open(ncsv, "a") as f: f.write(row + "\n")
print("  NOTIFY_4N", row)
PY
  done
done

echo "=== 4-Node Mooncake Evaluation Completed! Results in ${OUT} ==="
