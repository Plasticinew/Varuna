#!/bin/bash
# Measure Motor Application-Layer 3-Replica Recovery Time (RecoverPrimary & RecoverBackup)
# on our 4-node cluster (1 CN + 3 MNs, BACKUP_NUM=2) to compare directly against
# R-AID's RDMA-layer recovery.

set -euo pipefail

ROOT=/users/X1aoyang/Varuna
MOTOR=${ROOT}/tests/motor
OUT=${ROOT}/tests/eval/results/cluster4n/motor_3rep_recovery
LOG=${OUT}/logs
mkdir -p "${OUT}" "${LOG}"

SSH_N1=node-1.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us
SSH_N2=node-2.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us
SSH_N3=node-3.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us
MNS=("${SSH_N1}" "${SSH_N2}" "${SSH_N3}")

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

for idx in 0 1 2 3; do
  restore_nic_node "$idx"
done

stop_all() {
  for h in "${MNS[@]}"; do
    ssh -o BatchMode=yes "$h" "pkill -9 -x motor_mempool >/dev/null 2>&1 || true" || true
  done
  pkill -9 -f './run tpcc' >/dev/null 2>&1 || true
}

cleanup() {
  stop_all
  cp "${BAK}/cn_config.json" "${MOTOR}/config/cn_config.json"
  cp "${BAK}/target_config.json" "${MOTOR}/config/target_config.json"
  cp "${BAK}/tpcc_config.json" "${MOTOR}/config/tpcc_config.json"
  rm -rf "${BAK}"
}
trap cleanup EXIT

CSV="${OUT}/motor_3rep_recovery.csv"
echo "case_name,warehouses,table_id,table_name,trial,cn_recovery_ms,migrate_kb,rdma_writes,new_attr_bars,new_inserts,zero_tp_blackout_ms" > "${CSV}"

RUN_IDX=0

run_one() {
  local cname=$1
  local bdir=$2
  local wh=$3
  local tid=$4
  local tname=$5
  local trial=$6
  local crash_ms=$7
  RUN_IDX=$((RUN_IDX + 1))
  local cn_port=$((12400 + RUN_IDX * 10))
  local mn_port=$((12600 + RUN_IDX * 10))
  local meta_port=$((12800 + RUN_IDX * 10))

  stop_all
  sleep 0.3

  cat > "${MOTOR}/config/cn_config.json" <<EOF
{
  "local_compute_node": {
    "machine_num": 1,
    "machine_id": 0,
    "thread_num_per_machine": 8,
    "coroutine_num": 2,
    "local_port": ${cn_port},
    "iso_level": 1,
    "crash_tnum": 0,
    "crash_time_ms": ${crash_ms},
    "tp_probe_interval_ms": 5
  },
  "remote_mem_nodes": {
    "remote_ips": ["10.10.1.3", "10.10.1.5", "10.10.1.7"],
    "remote_ports": [${mn_port}, ${mn_port}, ${mn_port}],
    "remote_meta_ports": [${meta_port}, ${meta_port}, ${meta_port}]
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
    "num_warehouse": ${wh},
    "warehouse_bkt_num": $((wh > 24 ? wh : 24)),
    "num_district_per_warehouse": 10,
    "district_bkt_num": 10,
    "num_customer_per_district": 300,
    "customer_bkt_num": 350,
    "num_stock_per_warehouse": 10000,
    "stock_bkt_num": 20000,
    "num_item": 10000,
    "item_bkt_num": 10000,
    "attempted_num": 5000
  }
}
EOF

  local mn_ips=("10.10.1.3" "10.10.1.5" "10.10.1.7")
  for m in 0 1 2; do
    local h="${MNS[$m]}"
    local other_ips="" other_ids="" other_ports=""
    for o in 0 1 2; do
      if [[ $o -ne $m ]]; then
        [[ -n "$other_ips" ]] && other_ips+=", " && other_ids+=", " && other_ports+=", "
        other_ips+="\"${mn_ips[$o]}\""
        other_ids+="${o}"
        other_ports+="${mn_port}"
      fi
    done
    ssh -o BatchMode=yes "$h" "mkdir -p /tmp/motor_3rep/config /tmp/motor_3rep/build/memory_node/server; rm -f /tmp/motor_3rep/build/memory_node/server/motor_mempool"
    scp -q "${MOTOR}/${bdir}/memory_node/server/motor_mempool" "${h}:/tmp/motor_3rep/build/memory_node/server/"
    scp -q "${MOTOR}/config/tpcc_config.json" "${h}:/tmp/motor_3rep/config/tpcc_config.json"
    ssh -o BatchMode=yes "$h" "cat > /tmp/motor_3rep/config/mn_config.json" <<EOF
{
  "local_memory_node": {
    "machine_num": 3,
    "machine_id": ${m},
    "local_port": ${mn_port},
    "local_meta_port": ${meta_port},
    "use_pm": 0,
    "pm_root": "/dev/dax0.1",
    "reserve_GB": 6,
    "max_client_num_per_mn": 32,
    "per_thread_delta_size_MB": 50,
    "workload": "TPCC"
  },
  "remote_compute_nodes": {
    "compute_node_ips": ["10.10.1.1"],
    "compute_node_ports": [${cn_port}]
  },
  "other_memory_nodes": {
    "memory_node_ips": [${other_ips}],
    "memory_node_ids": [${other_ids}],
    "memory_node_ports": [${other_ports}]
  }
}
EOF
  done

  # Start all 3 MNs in parallel (they ConnectMN() to each other before loading tables)
  for m in 0 1 2; do
    local h="${MNS[$m]}"
    ssh -o BatchMode=yes "$h" "
      cd /tmp/motor_3rep/build/memory_node/server
      ulimit -l unlimited
      rm -f /tmp/motor_3rep.stdin /tmp/motor_3rep.log
      mkfifo /tmp/motor_3rep.stdin
      setsid bash -c 'exec 3<>/tmp/motor_3rep.stdin; stdbuf -oL -eL ./motor_mempool </tmp/motor_3rep.stdin >/tmp/motor_3rep.log 2>&1' </dev/null >/dev/null 2>&1 &
    "
  done
  for m in 0 1 2; do
    local h="${MNS[$m]}"
    for _ in $(seq 1 120); do
      if ssh -o BatchMode=yes "$h" "ss -ltn | grep -q ':${meta_port} '"; then break; fi
      sleep 0.5
    done
  done

  local cn_log="${LOG}/${cname}_wh${wh}_r${trial}.log"
  (cd "${MOTOR}/${bdir}/compute_node/run" && ulimit -l unlimited && timeout 90 stdbuf -oL -eL ./run tpcc 8 2 SI) >"${cn_log}" 2>&1 || true

  # Collect MN logs to find Migrate SUCCESS
  local mn_logs=""
  for m in 0 1 2; do
    local ml="${LOG}/${cname}_wh${wh}_r${trial}_mn${m}.log"
    ssh -o BatchMode=yes "${MNS[$m]}" "cat /tmp/motor_3rep.log 2>/dev/null || true" > "${ml}"
    mn_logs+=" ${ml}"
  done
  stop_all

  python3 - "${cname}" "${wh}" "${tid}" "${tname}" "${trial}" "${cn_log}" "${MOTOR}/${bdir}/compute_node/run" "${CSV}" ${mn_logs} <<'PY'
import pathlib, re, sys
cname, wh, tid, tname, trial, cn_log, run_dir, csvp = sys.argv[1:9]
mn_logs = sys.argv[9:]

ansi = re.compile(r"\x1b\[[0-9;]*m")
cntxt = ansi.sub("", pathlib.Path(cn_log).read_text(errors="replace"))
m_rec = re.search(r"Total time consumption \(us\):\s*([0-9.]+)", cntxt)
rec_ms = float(m_rec.group(1)) / 1000.0 if m_rec else -1.0

mig_kb = writes = attrs = ins = -1
for ml in mn_logs:
    mt = ansi.sub("", pathlib.Path(ml).read_text(errors="replace"))
    mm = re.search(r"Migrate SUCCESS:\s*([0-9.]+)\s*KB\.\s*Write cnt:\s*(\d+)\.\s*new_attr_bar_cnt:\s*(\d+)\.\s*new_insert_cnt:\s*(\d+)", mt)
    if mm:
        mig_kb = float(mm.group(1))
        writes = int(mm.group(2))
        attrs = int(mm.group(3))
        ins = int(mm.group(4))
        break

# Measure longest zero-throughput blackout from TP_PROBE_FILE if present
blackout_ms = -1.0
m_pf = re.search(r"^TP_PROBE_FILE\s+(\S+)", cntxt, re.M)
if m_pf:
    pf = pathlib.Path(m_pf.group(1))
    if not pf.is_absolute():
        pf = (pathlib.Path(run_dir) / pf).resolve()
    if pf.is_file():
        lines = [l.strip() for l in pf.read_text(errors="replace").splitlines()[1:] if l.strip()]
        # Find max gap between consecutive non-zero throughput samples
        ts = []
        for l in lines:
            parts = l.split()
            if len(parts) >= 2:
                ts.append((int(parts[0]), float(parts[1])))
        max_gap = 0.0
        last_nz = None
        for t_ns, tp in ts:
            if tp > 0.0:
                if last_nz is not None:
                    gap = (t_ns - last_nz) / 1e6
                    if gap > max_gap: max_gap = gap
                last_nz = t_ns
        blackout_ms = max_gap

row = f"{cname},{wh},{tid},{tname},{trial},{rec_ms:.3f},{mig_kb:.1f},{writes},{attrs},{ins},{blackout_ms:.2f}"
with open(csvp, "a") as f: f.write(row + "\n")
print("3REP_RECOVERY:", row)
if rec_ms < 0:
    print("  CN tail:", "\n  ".join(cntxt.splitlines()[-12:]))
PY
}

# Run across 24 warehouses (full TPC-C) and 2 warehouses (failover DB size), 2 trials each
for t in 1 2; do
  run_one "primary_crash_customer" "build-pcrash-t2" 24 2 "Customer" "${t}" 500
  run_one "primary_crash_stock"    "build-pcrash-t8" 24 8 "Stock"    "${t}" 500
  run_one "backup_crash_customer"  "build-bcrash-t2" 24 2 "Customer" "${t}" 500
  run_one "primary_crash_customer" "build-pcrash-t2"  2 2 "Customer" "${t}" 200
  run_one "primary_crash_stock"    "build-pcrash-t8"  2 8 "Stock"    "${t}" 200
  run_one "backup_crash_customer"  "build-bcrash-t2"  2 2 "Customer" "${t}" 200
done

echo "=== SUMMARY (${CSV}) ==="
cat "${CSV}"
