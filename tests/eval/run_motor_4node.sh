#!/bin/bash
# 4-Node Motor 3-Way Replicated TPC-C Evaluation (1 Compute Node + 3 Memory Replicas, BACKUP_NUM=2)
#
# Topology (STRICTLY 10.10.1.0/24 experimental data plane; NEVER touch management NIC enp1s0f0):
#   node-0 (CN):  ens1f0=10.10.1.1, ens1f1=10.10.1.2
#   node-1 (MN0): ens1f0=10.10.1.3, ens1f1=10.10.1.4
#   node-2 (MN1): ens1f0=10.10.1.5, ens1f1=10.10.1.6
#   node-3 (MN2): ens1f0=10.10.1.7, ens1f1=10.10.1.8

set -euo pipefail

ROOT=/users/X1aoyang/Varuna
MOTOR=${ROOT}/tests/motor
OUT=${ROOT}/tests/eval/results/cluster4n/motor
LOG=${OUT}/logs
mkdir -p "${OUT}" "${LOG}"

SSH_N1=node-1.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us
SSH_N2=node-2.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us
SSH_N3=node-3.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us
MNS=("${SSH_N1}" "${SSH_N2}" "${SSH_N3}")

STAGE=${1:-all}
TRIALS=${TRIALS:-3}

# Backup local Motor configs
BAK=$(mktemp -d)
cp "${MOTOR}/config/cn_config.json" "${BAK}/"
cp "${MOTOR}/config/target_config.json" "${BAK}/"
cp "${MOTOR}/config/tpcc_config.json" "${BAK}/"

restore_nic_node() {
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

stop_all_mns() {
  for h in "${MNS[@]}"; do
    ssh -o BatchMode=yes "$h" 'pkill -9 -x motor_mempool >/dev/null 2>&1 || true; rm -f /tmp/motor_4n.pid' || true
  done
  pkill -9 -f './run tpcc' >/dev/null 2>&1 || true
}

wait_all_links_active() {
  for idx in 0 1 2 3; do
    restore_nic_node "$idx"
  done
  for _ in $(seq 1 40); do
    if ibstat mlx5_2 2>/dev/null | grep -q "State: Active" && \
       ssh -o BatchMode=yes "${SSH_N2}" "ibstat mlx5_2 2>/dev/null | grep -q 'State: Active'"; then
      return 0
    fi
    sleep 0.25
  done
  echo "WARN: timed out waiting for mlx5_2 Active" >&2
}

cleanup() {
  stop_all_mns
  wait_all_links_active || true
  cp "${BAK}/cn_config.json" "${MOTOR}/config/cn_config.json"
  cp "${BAK}/target_config.json" "${MOTOR}/config/target_config.json"
  cp "${BAK}/tpcc_config.json" "${MOTOR}/config/tpcc_config.json"
  rm -rf "${BAK}"
}
trap cleanup EXIT

# Deploy binaries & per-MN configs into /tmp/motor_4n on node-1, node-2, node-3
deploy_mns() {
  stop_all_mns
  sleep 0.3
  local num_wh=$1
  local attempted=$2

  # Write local CN configs (3 memory nodes!)
  cat > "${MOTOR}/config/cn_config.json" <<EOF
{
  "local_compute_node": {
    "machine_num": 1,
    "machine_id": 0,
    "thread_num_per_machine": 16,
    "coroutine_num": 2,
    "local_port": 12345,
    "iso_level": 1,
    "crash_tnum": 0,
    "crash_time_ms": 2000,
    "tp_probe_interval_ms": 5
  },
  "remote_mem_nodes": {
    "remote_ips": ["10.10.1.3", "10.10.1.5", "10.10.1.7"],
    "remote_ports": [12346, 12346, 12346],
    "remote_meta_ports": [12347, 12347, 12347]
  }
}
EOF
  cat > "${MOTOR}/config/target_config.json" <<EOF
{
  "target_ips": ["10.10.1.3", "10.10.1.5", "10.10.1.7"],
  "target_ports": ["1145", "1145", "1145"]
}
EOF
  cat > "${MOTOR}/config/tpcc_config.json" <<EOF
{
  "tpcc": {
    "num_warehouse": ${num_wh},
    "warehouse_bkt_num": $((num_wh > 24 ? num_wh : 24)),
    "num_district_per_warehouse": 10,
    "district_bkt_num": 10,
    "num_customer_per_district": 300,
    "customer_bkt_num": 350,
    "num_stock_per_warehouse": 10000,
    "stock_bkt_num": 20000,
    "num_item": 10000,
    "item_bkt_num": 10000,
    "attempted_num": ${attempted}
  }
}
EOF

  local mn_ips=("10.10.1.3" "10.10.1.5" "10.10.1.7")
  local mn_ips1=("10.10.1.4" "10.10.1.6" "10.10.1.8")

  for m in 0 1 2; do
    local h="${MNS[$m]}"
    local nid=$((m + 1))
    local other_ips=""
    local other_ids=""
    local other_ports=""
    for o in 0 1 2; do
      if [[ $o -ne $m ]]; then
        [[ -n "$other_ips" ]] && other_ips+=", " && other_ids+=", " && other_ports+=", "
        other_ips+="\"${mn_ips[$o]}\""
        other_ids+="${o}"
        other_ports+="12346"
      fi
    done

    ssh -o BatchMode=yes "$h" "mkdir -p /tmp/motor_4n/config /tmp/motor_4n/build-native/memory_node/server /tmp/motor_4n/build-varuna/memory_node/server"
    scp -q "${MOTOR}/build-native/memory_node/server/motor_mempool" "${h}:/tmp/motor_4n/build-native/memory_node/server/"
    scp -q "${MOTOR}/build-varuna/memory_node/server/motor_mempool" "${h}:/tmp/motor_4n/build-varuna/memory_node/server/"
    scp -q "${MOTOR}/config/tpcc_config.json" "${h}:/tmp/motor_4n/config/tpcc_config.json"

    ssh -o BatchMode=yes "$h" "cat > /tmp/motor_4n/config/mn_config.json" <<EOF
{
  "local_memory_node": {
    "machine_num": 3,
    "machine_id": ${m},
    "local_port": 12346,
    "local_meta_port": 12347,
    "use_pm": 0,
    "pm_root": "/dev/dax0.1",
    "reserve_GB": 6,
    "max_client_num_per_mn": 32,
    "per_thread_delta_size_MB": 50,
    "workload": "TPCC"
  },
  "remote_compute_nodes": {
    "compute_node_ips": ["10.10.1.1"],
    "compute_node_ports": [12345]
  },
  "other_memory_nodes": {
    "memory_node_ips": [${other_ips}],
    "memory_node_ids": [${other_ids}],
    "memory_node_ports": [${other_ports}]
  }
}
EOF
    ssh -o BatchMode=yes "$h" "cat > /tmp/motor_4n/config/zrdma_server_config.json" <<EOF
{
  "node_id": ${nid},
  "eth_names": ["ens1f0", "ens1f1"],
  "mlx_names": ["mlx5_2", "mlx5_3"],
  "ips": ["${mn_ips[$m]}", "${mn_ips1[$m]}"],
  "ports": ["1145", "1146"]
}
EOF
  done
}

start_all_mns() {
  local variant=$1
  local mn_env=${2:-""}
  stop_all_mns
  sleep 0.3
  for m in 0 1 2; do
    local h="${MNS[$m]}"
    ssh -o BatchMode=yes "$h" "
      cd /tmp/motor_4n/build-${variant}/memory_node/server
      ulimit -l unlimited
      rm -f /tmp/motor_4n.stdin /tmp/motor_4n.pid /tmp/motor_4n.log
      mkfifo /tmp/motor_4n.stdin
      setsid bash -c 'exec 3<>/tmp/motor_4n.stdin; env ${mn_env} ./motor_mempool </tmp/motor_4n.stdin >/tmp/motor_4n.log 2>&1 & echo \$! >/tmp/motor_4n.pid; wait' </dev/null >/dev/null 2>&1 &
    "
  done
  for m in 0 1 2; do
    local h="${MNS[$m]}"
    local ok=0
    for _ in $(seq 1 120); do
      if ssh -o BatchMode=yes "$h" "ss -ltn | grep -q ':12347 '"; then
        ok=1
        break
      fi
      sleep 0.5
    done
    if [[ "$ok" -ne 1 ]]; then
      echo "ERROR: MN${m} (${h}) failed to listen on 12347" >&2
      ssh -o BatchMode=yes "$h" "tail -n 30 /tmp/motor_4n.log" >&2 || true
      return 1
    fi
  done
}

read_mn0_jiffies_and_ns() {
  ssh -o BatchMode=yes "${SSH_N1}" '
    pid=$(cat /tmp/motor_4n.pid 2>/dev/null || echo 0)
    if [ -r "/proc/${pid}/stat" ]; then
      awk "{print \$14 + \$15}" "/proc/${pid}/stat"
    else
      echo 0
    fi
    date +%s%N
  '
}

if [[ "${STAGE}" == "all" || "${STAGE}" == "steady" ]]; then
  echo "=== [Motor 4-Node 3-Replica] Steady-State TPC-C (2, 4, 8, 16 threads, ${TRIALS} trials) ==="
  STEADY_CSV="${OUT}/motor_4n_steady.csv"
  echo "trial,system,threads,attempted_ktps,committed_ktps,p50_us,p99_us,p25_us,p75_us,tpcc_check,mn_cpu_cores" > "${STEADY_CSV}"
  wait_all_links_active
  deploy_mns 24 5000

  for spec in "native:native:" "varuna:varuna:" "varuna_onesided:varuna:RAID_ONESIDED_WITNESS=1"; do
    IFS=: read -r syslabel variant extra_env <<< "${spec}"
    for th in 2 4 8 16; do
      for t in $(seq 1 "${TRIALS}"); do
        start_all_mns "${variant}" "${extra_env}"
        mapfile -t c0 < <(read_mn0_jiffies_and_ns)
        log="${LOG}/steady_${syslabel}_t${th}_r${t}.log"
        (cd "${MOTOR}/build-${variant}/compute_node/run" && ulimit -l unlimited && env ${extra_env} timeout 60 ./run tpcc "${th}" 2 SI) >"${log}" 2>&1
        mapfile -t c1 < <(read_mn0_jiffies_and_ns)
        stop_all_mns
        python3 - "${t}" "${syslabel}" "${th}" "${log}" "${STEADY_CSV}" "${c0[0]:-0}" "${c0[1]:-0}" "${c1[0]:-0}" "${c1[1]:-1}" <<'PY'
import pathlib, re, sys
t, var, th, logp, csvp, j0, ns0, j1, ns1 = sys.argv[1:]
txt = pathlib.Path(logp).read_text(errors="replace")
plain = re.sub(r"\x1b\[[0-9;]*m", "", txt)
m = re.search(r"^Motor\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s*$", plain, re.M)
chk = re.search(r"TPCC_CHECK pass=(\d+)", plain)
chk_v = chk.group(1) if chk else "-1"
if not m:
    raise SystemExit(f"could not parse Motor line from {logp}")
ak, ck, p50, p99, p25, p75 = m.groups()
dt_s = max(1e-6, (int(ns1) - int(ns0)) / 1e9)
dj_s = max(0.0, (int(j1) - int(j0)) / 100.0)
mn_cores = f"{dj_s / dt_s:.2f}"
row = f"{t},{var},{th},{ak},{ck},{p50},{p99},{p25},{p75},{chk_v},{mn_cores}"
with open(csvp, "a") as f: f.write(row + "\n")
print("STEADY", row)
PY
      done
    done
  done
fi

if [[ "${STAGE}" == "all" || "${STAGE}" == "failover" ]]; then
  echo "=== [Motor 4-Node 3-Replica] Live Failover: Remote MN1 (node-2) NIC cut & Local CN (node-0) NIC cut ==="
  FAIL_CSV="${OUT}/motor_4n_failover.csv"
  echo "trial,scenario,system,correct,incorrect,aborted,tpcc_check,recovery_us,detect_us" > "${FAIL_CSV}"
  wait_all_links_active
  deploy_mns 2 8000

  run_failover_case() {
    local trial=$1
    local scenario=$2  # mn1_nic_down | cn_nic_down
    local sysname=$3   # raid_selective | raid_blind | motor_native
    local variant=$4   # varuna | native
    local bin_dir=$5   # build-varuna-probe | build-native
    local extra_env=$6
    local log="${LOG}/failover_${scenario}_${sysname}_r${trial}.log"

    wait_all_links_active
    start_all_mns "${variant}" "${extra_env}"

    local tmo=45
    if [[ "${sysname}" == "motor_native" ]]; then tmo=18; fi
    (
      cd "${MOTOR}/${bin_dir}/compute_node/run"
      ulimit -l unlimited
      env ${extra_env} timeout "${tmo}" ./run tpcc 2 2 SI
    ) >"${log}" 2>&1 &
    local cpid=$!

    # Wait until TPC-C starts executing (RDMA traffic flowing)
    local xmit_file=/sys/class/infiniband/mlx5_2/ports/1/counters/port_xmit_data
    local base_xmit
    base_xmit=$(cat "${xmit_file}")
    for _ in $(seq 1 200); do
      if ! kill -0 "${cpid}" 2>/dev/null; then break; fi
      local cur
      cur=$(cat "${xmit_file}")
      if (( cur - base_xmit > 50000 )); then
        break
      fi
      sleep 0.05
    done
    sleep 0.35

    if kill -0 "${cpid}" 2>/dev/null; then
      if [[ "${scenario}" == "mn1_nic_down" ]]; then
        echo "[FAULT] Cutting remote Memory Node 1 (node-2) ens1f0 (10.10.1.5)..."
        ssh -o BatchMode=yes "${SSH_N2}" "sudo -n ip link set ens1f0 down"
      else
        echo "[FAULT] Cutting Compute Node (node-0) ens1f0 (10.10.1.1)..."
        sudo -n ip link set ens1f0 down
      fi
    fi

    local rc=0
    wait "${cpid}" || rc=$?
    stop_all_mns
    wait_all_links_active

    python3 - "${trial}" "${scenario}" "${sysname}" "${log}" "${FAIL_CSV}" "${MOTOR}/${bin_dir}/compute_node/run" "${rc}" <<'PY'
import pathlib, re, sys
trial, scenario, sysname, logp, csvp, run_dir, rc = sys.argv[1:]
txt = pathlib.Path(logp).read_text(errors="replace")
plain = re.sub(r"\x1b\[[0-9;]*m", "", txt)
correct = incorrect = 0
walls = []
switches = []
for line in plain.splitlines():
    m = re.search(r"RECOVERY_STAT mode=\S+ correct=(\d+) incorrect=(\d+) .* wall_ns=(\d+) fail=(\d+)", line)
    if m and m.group(4) == "0":
        correct += int(m.group(1))
        incorrect += int(m.group(2))
        walls.append(int(m.group(3)))
    m = re.search(r"EVENT .* wall_ns=(\d+) name=switch_start", line)
    if m:
        switches.append(int(m.group(1)))
chk = re.search(r"TPCC_CHECK pass=(\d+)", plain)
chk_v = chk.group(1) if chk else "-1"
aborted = 1 if (int(rc) != 0 or sysname == "motor_native" or (not walls and chk_v != "1")) else 0
rec_us = f"{(min(walls) - min(switches)) / 1000.0:.3f}" if (not aborted and walls and switches) else ""
det_us = ""
if switches:
    fail_ns = min(switches)
    probe = None
    for line in plain.splitlines():
        if line.startswith("TP_PROBE_FILE "):
            probe = pathlib.Path(line.split(None, 1)[1])
    if probe is not None:
        if not probe.is_absolute():
            probe = (pathlib.Path(run_dir) / probe).resolve()
        if probe.is_file():
            last = None
            for line in probe.read_text(errors="replace").splitlines()[1:]:
                if not line.strip(): continue
                t_ns = int(line.split()[0])
                if t_ns < fail_ns: last = t_ns
            if last is not None:
                det_us = f"{(fail_ns - last) / 1000.0:.3f}"
row = f"{trial},{scenario},{sysname},{correct},{incorrect},{aborted},{chk_v},{rec_us},{det_us}"
with open(csvp, "a") as f: f.write(row + "\n")
print("FAILOVER_4N", row)
PY
  }

  for t in $(seq 1 "${TRIALS}"); do
    run_failover_case "${t}" "mn1_nic_down" "raid_selective" "varuna" "build-varuna-probe" ""
    run_failover_case "${t}" "mn1_nic_down" "raid_onesided"  "varuna" "build-varuna-probe" "RAID_ONESIDED_WITNESS=1"
    run_failover_case "${t}" "cn_nic_down"  "raid_selective" "varuna" "build-varuna-probe" ""
    run_failover_case "${t}" "cn_nic_down"  "raid_onesided"  "varuna" "build-varuna-probe" "RAID_ONESIDED_WITNESS=1"
    run_failover_case "${t}" "cn_nic_down"  "raid_blind"     "varuna" "build-varuna-probe" "RAID_FULL_RETRANSMIT=1"
    if [[ "${t}" -le 3 ]]; then
      run_failover_case "${t}" "mn1_nic_down" "motor_native" "native" "build-native" ""
    fi
  done
fi

echo "=== 4-Node Motor Evaluation Completed! Results in ${OUT} ==="
