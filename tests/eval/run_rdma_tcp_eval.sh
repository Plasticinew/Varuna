#!/bin/bash
# End-to-end hardware RDMA <-> TCP evaluation on node-0 (client) and node-1 (server).
# IMPORTANT: All benchmark & fallback traffic MUST stay strictly on the experimental
# 10.10.1.x data-plane NICs (ens1f0 / ens1f1). NEVER use the management NIC (enp1s0f0 / 128.110.x.x).
# Measures:
#   1. Steady-state latency & throughput: RDMA_RC vs TCP (experimental 100GbE NICs)
#   2. Live RDMA outage automatic downgrade (RDMA -> TCP on ens1f1) & automatic upgrade (TCP -> RDMA)
#   3. Multi-cycle repeated downgrade/upgrade CAS consistency stress

set -euo pipefail

ROOT=/users/X1aoyang/Varuna
EVAL=${ROOT}/tests/eval
CFG=${EVAL}/config
OUT=${EVAL}/results/rdma_tcp
MN=${MN:-node-1.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us}

RDMA_IP=10.10.1.3
RDMA_PORT=1145
TCP_FAST_IP=10.10.1.3
TCP_FALLBACK_IP=10.10.1.4
TCP_PORT=19880
IF0=ens1f0
IF1=ens1f1

# Safety guard: refuse to run if any target IP points to the management subnet.
for ip in "${RDMA_IP}" "${TCP_FAST_IP}" "${TCP_FALLBACK_IP}"; do
  if [[ "${ip}" == 128.110.* ]]; then
    echo "ERROR: Refusing to send test traffic over management NIC IP (${ip}). Use 10.10.1.x only." >&2
    exit 1
  fi
done

mkdir -p "${OUT}"

cmake -S "${ROOT}" -B "${ROOT}/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "${ROOT}/build" -j"$(nproc)" --target raid_rdma_tcp_eval raid_transport_test

BIN=${ROOT}/build/source/raid_rdma_tcp_eval

cleanup() {
  sudo -n ip link set "${IF0}" up >/dev/null 2>&1 || true
  sudo -n ip link set "${IF1}" up >/dev/null 2>&1 || true
  sudo -n ip route replace 10.10.1.3/32 dev "${IF0}" src 10.10.1.1 >/dev/null 2>&1 || true
  sudo -n ip route replace 10.10.1.4/32 dev "${IF1}" src 10.10.1.2 >/dev/null 2>&1 || true
  ssh -o BatchMode=yes "${MN}" 'pkill -f "[/]tmp/raid_rdma_tcp_eval" >/dev/null 2>&1 || true' || true
}
trap cleanup EXIT

# Make sure both RDMA NICs are UP and pin symmetric /32 routes on experimental NICs
# so ens1f0 (10.10.1.1 <-> 10.10.1.3) and ens1f1 (10.10.1.2 <-> 10.10.1.4) are cleanly isolated.
sudo -n ip link set "${IF0}" up
sudo -n ip link set "${IF1}" up
sudo -n ip route replace 10.10.1.3/32 dev "${IF0}" src 10.10.1.1
sudo -n ip route replace 10.10.1.4/32 dev "${IF1}" src 10.10.1.2
ssh -o BatchMode=yes "${MN}" "sudo -n ip route replace 10.10.1.1/32 dev ${IF0} src 10.10.1.3 && sudo -n ip route replace 10.10.1.2/32 dev ${IF1} src 10.10.1.4"

echo "=== [0/4] Unit & Failure-Type-Aware Transport Tests ==="
"${ROOT}/build/source/raid_transport_test" | tee "${OUT}/unit_tests.log"

start_server() {
  local cfg_file=$1
  sudo -n ip link set "${IF0}" up
  sudo -n ip link set "${IF1}" up
  sudo -n ip route replace 10.10.1.3/32 dev "${IF0}" src 10.10.1.1
  sudo -n ip route replace 10.10.1.4/32 dev "${IF1}" src 10.10.1.2
  ssh -o BatchMode=yes "${MN}" 'pkill -f "[/]tmp/raid_rdma_tcp_eval" >/dev/null 2>&1 || true; pkill -x zServer >/dev/null 2>&1 || true'
  scp -q "${BIN}" "${MN}:/tmp/raid_rdma_tcp_eval"
  scp -q "${cfg_file}" "${MN}:/tmp/node1_eval.json"
  # Bind TCP server strictly to the experimental data-plane IP (never 0.0.0.0 / mgmt NIC).
  ssh -f -o BatchMode=yes "${MN}" "chmod +x /tmp/raid_rdma_tcp_eval; ulimit -l unlimited; /tmp/raid_rdma_tcp_eval server ${TCP_FALLBACK_IP} ${TCP_PORT} /tmp/node1_eval.json >/tmp/raid_rdma_tcp_server.log 2>&1"
  sleep 2
  if ! ssh -o BatchMode=yes "${MN}" 'pgrep -f "[/]tmp/raid_rdma_tcp_eval" >/dev/null'; then
    ssh -o BatchMode=yes "${MN}" 'cat /tmp/raid_rdma_tcp_server.log' >&2 || true
    exit 1
  fi
}

echo "=== [1/4] Steady-State RDMA_RC (ens1f0) vs TCP (ens1f1 100GbE) ==="
start_server "${CFG}/node1.json"
ulimit -l unlimited
"${BIN}" steady "${RDMA_IP}" "${RDMA_PORT}" "${TCP_FALLBACK_IP}" "${TCP_FALLBACK_IP}" "${TCP_PORT}" \
  "${CFG}/node0.json" "${OUT}/steady.csv" | tee "${OUT}/steady.log"

echo "=== [2/4] Live RDMA NIC Outage (ens1f0 DOWN, TCP fallback on ens1f1 10.10.1.4) ==="
start_server "${CFG}/node1_nic0.json"
"${BIN}" timeline "${RDMA_IP}" "${RDMA_PORT}" "${TCP_FALLBACK_IP}" "${TCP_PORT}" \
  "${CFG}/node0_nic0.json" "${IF0}" "" \
  "${OUT}/timeline.csv" "${OUT}/timeline_events.csv" | tee "${OUT}/timeline.log"

echo "=== [3/4] Multi-Cycle Repeated Downgrade/Upgrade CAS Consistency (3 cycles, experimental NICs only) ==="
start_server "${CFG}/node1_nic0.json"
"${BIN}" cycles "${RDMA_IP}" "${RDMA_PORT}" "${TCP_FALLBACK_IP}" "${TCP_PORT}" \
  "${CFG}/node0_nic0.json" "${IF0}" "" 3 | tee "${OUT}/cycles.log"

echo "=== [4/4] All RDMA-TCP evaluations finished cleanly! Results in ${OUT} ==="
