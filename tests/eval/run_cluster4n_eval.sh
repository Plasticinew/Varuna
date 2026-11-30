#!/bin/bash
# 4-Node Cluster & Dual-NIC RoutingPolicy Evaluation (raid_cluster_eval)
#
# Experiment A: Dual-NIC 2x25GbE (50GbE) Aggregation & Graceful 50% Degradation
#   - Compares HashSpread vs PreferSameRail vs StrictRail (16 QPs, 64 KiB writes)
#   - 0..1.5s steady, 1.5s ens1f0 cut on node-1, 3.5s ens1f0 restore -> Sticky rebalance!
#
# Experiment B: 4-Node 3-to-1 Bilateral Broadcast Fan-in (node-1, node-2, node-3 -> node-0)
#   - 3 concurrent clients (each 32 QPs = 96 total QPs) running WRITE_WITH_IMM + 2-phase UID-CAS
#   - Cut node-0 (server) ens1f0 at t=1.2s
#   - Compares:
#       1) Unilateral RC Timeout (push=0, rc_to=17)
#       2) Bilateral Push + Pure RC (push=1, dc=disabled)
#       3) Bilateral Push + Adaptive DcBridgePlugin (push=1, dc=auto, thr=16)
#
# STRICT RULE: Exclusively uses 10.10.1.0/24 experimental NICs. NEVER touches enp1s0f0!

set -euo pipefail

ROOT=/users/X1aoyang/Varuna
BIN=${ROOT}/build/source/raid_cluster_eval
OUT=${ROOT}/tests/eval/results/cluster4n/routing_fanin
LOG=${OUT}/logs
mkdir -p "${OUT}" "${LOG}"

SSH_N1=node-1.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us
SSH_N2=node-2.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us
SSH_N3=node-3.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us
PEERS=("${SSH_N1}" "${SSH_N2}" "${SSH_N3}")
PEER_IP0=("10.10.1.3" "10.10.1.5" "10.10.1.7")
PEER_IP1=("10.10.1.4" "10.10.1.6" "10.10.1.8")

STAGE=${1:-all}
TRIALS=${TRIALS:-5}

restore_node_net() {
  local idx=$1
  local ip0=$((idx * 2 + 1))
  local ip1=$((idx * 2 + 2))
  local cmd="
    sudo -n ip link set ens1f0 up >/dev/null 2>&1 || true
    sudo -n ip link set ens1f1 up >/dev/null 2>&1 || true
    sudo -n sysctl -qw net.ipv4.conf.all.arp_ignore=1 net.ipv4.conf.ens1f0.arp_ignore=1 net.ipv4.conf.ens1f1.arp_ignore=1 || true
    sudo -n sysctl -qw net.ipv4.conf.ens1f0.rp_filter=0 net.ipv4.conf.ens1f1.rp_filter=0 || true
    for j in 0 1 2 3; do
      if [ \$j -ne ${idx} ]; then
        p0=\$((j * 2 + 1))
        p1=\$((j * 2 + 2))
        sudo -n ip route replace 10.10.1.\${p0}/32 dev ens1f0 src 10.10.1.${ip0} >/dev/null 2>&1 || true
        sudo -n ip route replace 10.10.1.\${p1}/32 dev ens1f1 src 10.10.1.${ip1} >/dev/null 2>&1 || true
      fi
    done
  "
  if [[ "$idx" -eq 0 ]]; then
    bash -c "$cmd"
  else
    ssh -o BatchMode=yes "node-${idx}.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us" "$cmd" || true
  fi
}

restore_all() {
  pkill -9 -x raid_cluster_ev >/dev/null 2>&1 || true
  for h in "${PEERS[@]}"; do
    ssh -o BatchMode=yes "$h" "pkill -9 -x raid_cluster_ev >/dev/null 2>&1 || true" || true
  done
  for i in 0 1 2 3; do restore_node_net "$i"; done
}
trap restore_all EXIT

wait_all_active() {
  restore_all
  sleep 1.2
  for p in 3 5 7; do ping -c 1 -W 1 -I ens1f0 "10.10.1.${p}" >/dev/null 2>&1 || true; done
  for p in 4 6 8; do ping -c 1 -W 1 -I ens1f1 "10.10.1.${p}" >/dev/null 2>&1 || true; done
}

echo "=== Deploying raid_cluster_eval to node-1, node-2, node-3 ==="
for h in "${PEERS[@]}"; do
  ssh -o BatchMode=yes "$h" "pkill -9 -x raid_cluster_ev >/dev/null 2>&1 || true; mkdir -p /tmp/raid_4n; rm -f /tmp/raid_4n/raid_cluster_eval"
  scp -q "${BIN}" "${h}:/tmp/raid_4n/raid_cluster_eval"
done

# ============================================================================
# Experiment A: Dual-NIC 50 GbE Aggregation & Graceful Degradation
# ============================================================================
if [[ "${STAGE}" == "all" || "${STAGE}" == "agg" ]]; then
echo "=== [Exp A] Dual-NIC RoutingPolicy Aggregation (HashSpread vs PreferSameRail vs StrictRail) ==="
AGG_CSV="${OUT}/routing_agg_summary.csv"
AGG_TL="${OUT}/routing_agg_timeline.csv"
echo "policy,qps,steady_gbps,degraded_gbps,recovered_gbps,sw_failover,sw_rebalance,sw_p50_us,sw_max_us,total_ops,errors" > "${AGG_CSV}"
echo "policy,t_ms,gbps" > "${AGG_TL}"

PORT=20100
for policy in hash prefer strict; do
  wait_all_active
  P0=${PORT}; P1=$((PORT + 1)); PORT=$((PORT + 4))
  echo "  -> policy=${policy} (16 QPs, 64 KiB writes, fault at 1.5s, restore at 3.5s)"
  ssh -f -o BatchMode=yes "${SSH_N1}" "ulimit -l unlimited; /tmp/raid_4n/raid_cluster_eval agg_server ${policy} 10.10.1.3 ${P0} 10.10.1.4 ${P1} 8500 >/tmp/raid_4n/agg_srv_${policy}.log 2>&1"
  sleep 0.8

  # External fault + restore injector on node-1 ens1f0
  (
    sleep 1.5
    echo "    [FAULT] Cutting node-1 ens1f0 (10.10.1.3)..."
    ssh -o BatchMode=yes "${SSH_N1}" "sudo -n ip link set ens1f0 down"
    sleep 2.0
    echo "    [RESTORE] Restoring node-1 ens1f0 (10.10.1.3)..."
    ssh -o BatchMode=yes "${SSH_N1}" "sudo -n ip link set ens1f0 up && sleep 0.4 && sudo -n ip route replace 10.10.1.1/32 dev ens1f0 src 10.10.1.3"
  ) &
  FPID=$!

  ulimit -l unlimited
  clog="${LOG}/agg_${policy}.log"
  "${BIN}" agg_client "${policy}" 10.10.1.1 "${P0}" 10.10.1.2 "${P1}" 10.10.1.3 "${P0}" 16 6000 >"${clog}" 2>&1 || true
  wait "${FPID}" || true

  python3 - "${policy}" "${clog}" "${AGG_CSV}" "${AGG_TL}" <<'PY'
import pathlib, re, sys
pol, logp, scsv, tlcsv = sys.argv[1:]
txt = pathlib.Path(logp).read_text(errors="replace")
with open(tlcsv, "a") as tf:
    for m in re.finditer(r"TIMELINE_AGG policy=(\S+) t_ms=(\d+) gbps=([0-9.]+)", txt):
        tf.write(f"{m.group(1)},{m.group(2)},{m.group(3)}\n")
ms = re.search(
    r"AGG_SUMMARY policy=(\S+) qps=(\d+) steady_gbps=([0-9.]+) degraded_gbps=([0-9.]+) "
    r"recovered_gbps=([0-9.]+) sw_failover=(\d+) sw_rebalance=(\d+) "
    r"sw_p50_us=([0-9.]+) sw_max_us=([0-9.]+) total_ops=(\d+) errors=(\d+)", txt
)
if ms:
    row = ",".join(ms.groups())
    with open(scsv, "a") as sf: sf.write(row + "\n")
    print("  AGG_RESULT", row)
else:
    print(f"  WARN: missing AGG_SUMMARY in {logp}")
    print(txt[-600:])
PY
done
fi

# ============================================================================
# Experiment B: 4-Node 3-to-1 Bilateral Broadcast Fan-in (node-1,2,3 -> node-0)
# ============================================================================
if [[ "${STAGE}" == "all" || "${STAGE}" == "fanin" ]]; then
echo "=== [Exp B] 4-Node 3-to-1 Bilateral Broadcast Fan-in (3 clients x 32 QPs = 96 QPs -> node-0, ${TRIALS} trials) ==="
FAN_CSV="${OUT}/fanin_4n_summary.csv"
FAN_TL="${OUT}/fanin_4n_timeline.csv"
echo "case_name,client_id,dc_mode,push,rc_to,qps,sw_count,sw_p50_us,sw_p99_us,sw_max_us,op_p50_us,op_p99_us,op_max_us,ops_rc,ops_dc,ops_tcp,errors,trial" > "${FAN_CSV}"
echo "case_name,client_id,t_ms,kops_s,trial" > "${FAN_TL}"

PORT=20200
for trial in $(seq 1 "${TRIALS}"); do
for spec in "bilateral_auto:auto:1:14" "bilateral_rc:disabled:1:14" "unilateral_to14:disabled:0:14" "unilateral_to17:disabled:0:17"; do
  IFS=: read -r cname dcmode push rcto <<< "${spec}"
  wait_all_active
  P0=${PORT}; P1=$((PORT + 1)); PORT=$((PORT + 4))
  echo "  -> [trial ${trial}/${TRIALS}] case=${cname} (dc=${dcmode} push=${push} rc_to=${rcto}, 3 clients x 32 QPs)"

  # Start fanin_server on node-0
  ulimit -l unlimited
  "${BIN}" fanin_server "${dcmode}" "${push}" "${rcto}" 10.10.1.1 "${P0}" 10.10.1.2 "${P1}" 14000 \
    >"${LOG}/fanin_srv_${cname}_t${trial}.log" 2>&1 &
  SPID=$!
  sleep 0.8

  # Launch 3 fanin_clients concurrently on node-1, node-2, node-3
  cpids=()
  for c in 0 1 2; do
    h="${PEERS[$c]}"
    ip0="${PEER_IP0[$c]}"
    ip1="${PEER_IP1[$c]}"
    cid=$((c + 1))
    clog="${LOG}/fanin_${cname}_c${cid}_t${trial}.log"
    ssh -o BatchMode=yes "$h" "ulimit -l unlimited; /tmp/raid_4n/raid_cluster_eval fanin_client ${cid} ${dcmode} ${push} ${rcto} ${ip0} ${P0} ${ip1} ${P1} 10.10.1.1 ${P0} 32 5500" \
      >"${clog}" 2>&1 &
    cpids+=($!)
  done

  # Wait 1.5s for all 3 clients to open 32 QPs and reach steady state, then cut node-0 ens1f0!
  sleep 1.5
  echo "    [FAULT] Cutting Server node-0 ens1f0 (10.10.1.1) -> broadcasting to node-1, node-2, node-3..."
  sudo -n ip link set ens1f0 down

  for pid in "${cpids[@]}"; do wait "${pid}" || true; done
  kill "${SPID}" >/dev/null 2>&1 || true
  wait "${SPID}" >/dev/null 2>&1 || true
  wait_all_active

  for cid in 1 2 3; do
    clog="${LOG}/fanin_${cname}_c${cid}_t${trial}.log"
    python3 - "${cname}" "${cid}" "${trial}" "${clog}" "${FAN_CSV}" "${FAN_TL}" <<'PY'
import pathlib, re, sys
cname, cid, trial, logp, fcsv, tlcsv = sys.argv[1:]
txt = pathlib.Path(logp).read_text(errors="replace")
with open(tlcsv, "a") as tf:
    for m in re.finditer(r"FANIN_TL client=(\d+) t_ms=(\d+) kops_s=([0-9.]+)", txt):
        tf.write(f"{cname},{m.group(1)},{m.group(2)},{m.group(3)},{trial}\n")
ms = re.search(
    r"FANIN_SUMMARY client=(\d+) dc=(\S+) push=(\d+) rc_to=(\d+) qps=(\d+) sw_count=(\d+) "
    r"sw_p50_us=([0-9.]+) sw_p99_us=([0-9.]+) sw_max_us=([0-9.]+) "
    r"op_p50_us=([0-9.]+) op_p99_us=([0-9.]+) op_max_us=([0-9.]+) "
    r"ops_rc=(\d+) ops_dc=(\d+) ops_tcp=(\d+) errors=(\d+)", txt
)
if ms:
    row = f"{cname}," + ",".join(ms.groups()) + f",{trial}"
    with open(fcsv, "a") as ff: ff.write(row + "\n")
    print("  FANIN_RESULT", row)
else:
    print(f"  WARN: missing FANIN_SUMMARY in {logp}")
    print(txt[-400:])
PY
  done
done
done
fi

echo "=== 4-Node Routing & Fan-in Evaluation Completed! Results in ${OUT} ==="
