#!/bin/bash
# R-AID Milestone 3 (M3) Hardware Evaluation Suite
# STRICT RULE: All RDMA, TcpBond, and fallback traffic runs EXCLUSIVELY on experimental
# 10.10.1.0/24 interfaces (ens1f0 / ens1f1). NEVER touch or route test traffic over enp1s0f0 (128.110.x.x).

set -euo pipefail

ROOT=/users/X1aoyang/Varuna
BUILD=${ROOT}/build
OUT=${ROOT}/tests/eval/results/m3
CFG=${ROOT}/tests/eval/config
# Use CloudLab control FQDN strictly for SSH/scp process management so bringing down
# experimental ens1f0/ens1f1 (which /etc/hosts aliases `node-1` to!) never drops SSH.
MN=node-1.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us

N0_IP0=10.10.1.1
N0_IP1=10.10.1.2
N1_IP0=10.10.1.3
N1_IP1=10.10.1.4

for ip in "${N0_IP0}" "${N0_IP1}" "${N1_IP0}" "${N1_IP1}"; do
  if [[ "${ip}" == 128.110.* ]]; then
    echo "FATAL: Forbidden management IP ${ip}" >&2
    exit 1
  fi
done

mkdir -p "${OUT}"

restore_network() {
  sudo -n ip link set ens1f0 up >/dev/null 2>&1 || true
  sudo -n ip link set ens1f1 up >/dev/null 2>&1 || true
  sudo -n ip addr replace 10.10.1.1/24 dev ens1f0 >/dev/null 2>&1 || true
  sudo -n ip addr replace 10.10.1.2/24 dev ens1f1 >/dev/null 2>&1 || true
  sudo -n ip addr replace 10.10.2.2/24 dev ens1f1 >/dev/null 2>&1 || true
  sudo -n sysctl -qw net.ipv4.conf.all.arp_ignore=1 net.ipv4.conf.ens1f0.arp_ignore=1 net.ipv4.conf.ens1f1.arp_ignore=1 || true
  sudo -n sysctl -qw net.ipv4.conf.ens1f0.rp_filter=0 net.ipv4.conf.ens1f1.rp_filter=0 || true
  sudo -n ip route replace 10.10.1.3/32 dev ens1f0 src 10.10.1.1 >/dev/null 2>&1 || true
  sudo -n ip route replace 10.10.1.4/32 dev ens1f1 src 10.10.1.2 >/dev/null 2>&1 || true

  ssh -o BatchMode=yes "${MN}" "
    sudo -n ip link set ens1f0 up >/dev/null 2>&1 || true
    sudo -n ip link set ens1f1 up >/dev/null 2>&1 || true
    sudo -n ip addr replace 10.10.1.3/24 dev ens1f0 >/dev/null 2>&1 || true
    sudo -n ip addr replace 10.10.1.4/24 dev ens1f1 >/dev/null 2>&1 || true
    sudo -n ip addr replace 10.10.2.4/24 dev ens1f1 >/dev/null 2>&1 || true
    sudo -n sysctl -qw net.ipv4.conf.all.arp_ignore=1 net.ipv4.conf.ens1f0.arp_ignore=1 net.ipv4.conf.ens1f1.arp_ignore=1 || true
    sudo -n sysctl -qw net.ipv4.conf.ens1f0.rp_filter=0 net.ipv4.conf.ens1f1.rp_filter=0 || true
    sudo -n ip route replace 10.10.1.1/32 dev ens1f0 src 10.10.1.3 >/dev/null 2>&1 || true
    sudo -n ip route replace 10.10.1.2/32 dev ens1f1 src 10.10.1.4 >/dev/null 2>&1 || true
    pkill -f '[/]tmp/raid_m3_bin/' >/dev/null 2>&1 || true
  " >/dev/null 2>&1 || true
}

cleanup() {
  restore_network
  sudo -n ip addr flush dev ens1f1 >/dev/null 2>&1 || true
  sudo -n ip link set ens1f1 down >/dev/null 2>&1 || true
  sleep 0.2
  sudo -n ip link set ens1f1 up >/dev/null 2>&1 || true
  sleep 0.4
  sudo -n ip addr replace 10.10.1.2/24 dev ens1f1 >/dev/null 2>&1 || true
  sudo -n ip route replace 10.10.1.3/32 dev ens1f0 src 10.10.1.1 >/dev/null 2>&1 || true
  sudo -n ip route replace 10.10.1.4/32 dev ens1f1 src 10.10.1.2 >/dev/null 2>&1 || true
  ssh -o BatchMode=yes "${MN}" "
    sudo -n ip addr flush dev ens1f1 >/dev/null 2>&1 || true
    sudo -n ip link set ens1f1 down >/dev/null 2>&1 || true
    sleep 0.2
    sudo -n ip link set ens1f1 up >/dev/null 2>&1 || true
    sleep 0.4
    sudo -n ip addr replace 10.10.1.4/24 dev ens1f1 >/dev/null 2>&1 || true
    sudo -n ip route replace 10.10.1.1/32 dev ens1f0 src 10.10.1.3 >/dev/null 2>&1 || true
    sudo -n ip route replace 10.10.1.2/32 dev ens1f1 src 10.10.1.4 >/dev/null 2>&1 || true
  " >/dev/null 2>&1 || true
}
trap cleanup EXIT

restore_network
sleep 1

echo "=== Syncing M3 binaries to ${MN}:/tmp/raid_m3_bin ==="
ssh -o BatchMode=yes "${MN}" "mkdir -p /tmp/raid_m3_bin"
scp -q "${BUILD}/source/raid_m3_test" \
       "${BUILD}/source/raid_demo" \
       "${BUILD}/source/zServer" \
       "${CFG}/node1.json" \
       "${MN}:/tmp/raid_m3_bin/"

STAGE=${1:-all}

if [[ "${STAGE}" == "all" || "${STAGE}" == "sdk" ]]; then
  echo "=== [1/4] Backward Compatibility Smoke Test (Zero-rdma_cm raid_demo) ==="
  restore_network
  ssh -f -o BatchMode=yes "${MN}" "ulimit -l unlimited; /tmp/raid_m3_bin/raid_demo server ${N1_IP1} 19880 /tmp/raid_m3_bin/node1.json >/tmp/raid_m3_bin/demo_srv.log 2>&1"
  sleep 1.5
  ulimit -l unlimited
  "${BUILD}/source/raid_demo" client "${N1_IP0}" 19880 1145 "${CFG}/node0.json" | tee "${OUT}/raid_demo_smoke.log"
  ssh -o BatchMode=yes "${MN}" "pkill -f '[/]tmp/raid_m3_bin/raid_demo' >/dev/null 2>&1 || true"

  echo "=== [2a/4] Unified SDK Full-Duplex Bilateral Multi-NIC + DcBridge (RDMA_RC -> RDMA_DC -> RDMA_RC Sticky) ==="
  restore_network
  sleep 1.5
  rm -f "${OUT}/sdk_2a_dc_sticky.log"
  ssh -f -o BatchMode=yes "${MN}" "ulimit -l unlimited; /tmp/raid_m3_bin/raid_m3_test sdk_server prefer always ${N1_IP0} 18600 ${N1_IP1} 18601 6000 1 >/tmp/raid_m3_bin/sdk_2a_srv.log 2>&1"
  sleep 1.5
  (
    for _ in $(seq 1 50); do
      if grep -q "SDK_CLIENT_CONNECTED" "${OUT}/sdk_2a_dc_sticky.log" 2>/dev/null; then
        break
      fi
      sleep 0.1
    done
    sleep 0.8
    echo "[FAULT] Bringing down node-1 ens1f0 (10.10.1.3)..."
    ssh -o BatchMode=yes "${MN}" "sudo -n ip link set ens1f0 down"
    sleep 2.0
    echo "[RESTORE] Bringing up node-1 ens1f0 (10.10.1.3)..."
    ssh -o BatchMode=yes "${MN}" "sudo -n ip link set ens1f0 up && sleep 0.5 && sudo -n ip route replace 10.10.1.1/32 dev ens1f0 src 10.10.1.3"
  ) &
  FAULT_PID=$!
  "${BUILD}/source/raid_m3_test" sdk_client prefer always "${N0_IP0}" 18600 "${N0_IP1}" 18601 "${N1_IP0}" 18600 6000 1 | tee "${OUT}/sdk_2a_dc_sticky.log"
  wait "${FAULT_PID}" || true
  sleep 0.5
  ssh -o BatchMode=yes "${MN}" "cat /tmp/raid_m3_bin/sdk_2a_srv.log" | tee -a "${OUT}/sdk_2a_dc_sticky.log"

  echo "=== [2b/4] Unified SDK StrictRail -> TcpBond L2 RMA -> Probe RC + Quiesce Sticky Auto-Upgrade ==="
  restore_network
  sleep 1.5
  rm -f "${OUT}/sdk_2b_tcp_upgrade.log"
  ssh -f -o BatchMode=yes "${MN}" "ulimit -l unlimited; /tmp/raid_m3_bin/raid_m3_test sdk_server strict disabled ${N1_IP0} 18610 ${N1_IP1} 18611 10500 0 >/tmp/raid_m3_bin/sdk_2b_srv.log 2>&1"
  sleep 1.5
  (
    for _ in $(seq 1 50); do
      if grep -q "SDK_CLIENT_CONNECTED" "${OUT}/sdk_2b_tcp_upgrade.log" 2>/dev/null; then
        break
      fi
      sleep 0.1
    done
    sleep 0.8
    echo "[FAULT 1] node-1 ens1f0 DOWN -> StrictRail switches (0->0) => (1->1)..."
    ssh -o BatchMode=yes "${MN}" "sudo -n ip link set ens1f0 down"
    sleep 1.5
    echo "[FAULT 2] Removing RoCEv2 GID IP 10.10.1.4/24 on node-1 ens1f1 while keeping 10.10.2.4/24 TcpBond UP -> TcpBond L2 RMA!"
    ssh -o BatchMode=yes "${MN}" "sudo -n ip addr del 10.10.1.4/24 dev ens1f1"
    sleep 2.2
    echo "[RESTORE] Restoring 10.10.1.4/24 on ens1f1 + node-1 ens1f0 UP -> Probe RC + Quiesce Auto-Upgrade!"
    ssh -o BatchMode=yes "${MN}" "sudo -n ip addr replace 10.10.1.4/24 dev ens1f1 && sudo -n ip link set ens1f0 up && sleep 0.5 && sudo -n ip route replace 10.10.1.1/32 dev ens1f0 src 10.10.1.3 && sudo -n ip route replace 10.10.1.2/32 dev ens1f1 src 10.10.1.4"
  ) &
  FAULT_PID=$!
  "${BUILD}/source/raid_m3_test" sdk_client strict disabled "${N0_IP0}" 18610 "${N0_IP1}" 18611 "${N1_IP0}" 18610 10500 0 | tee "${OUT}/sdk_2b_tcp_upgrade.log"
  wait "${FAULT_PID}" || true
  sleep 0.5
  ssh -o BatchMode=yes "${MN}" "cat /tmp/raid_m3_bin/sdk_2b_srv.log" | tee -a "${OUT}/sdk_2b_tcp_upgrade.log"
fi

if [[ "${STAGE}" == "all" || "${STAGE}" == "scale" ]]; then
  echo "=== [3/4] Multi-QP Scale Sweep (1, 8, 32, 128, 512 QPs): Pure-Verbs RC vs DcBridgePlugin ==="
  SCALE_CSV="${OUT}/scale_sweep.csv"
  rm -f "${SCALE_CSV}"
  PORT_BASE=19100

  for MODE in disabled always; do
    for QPS in 1 8 32 128 512; do
      restore_network
      sleep 2.0
      P0=$((PORT_BASE))
      P1=$((PORT_BASE + 1))
      PORT_BASE=$((PORT_BASE + 4))
      ssh -f -o BatchMode=yes "${MN}" "ulimit -l unlimited; /tmp/raid_m3_bin/raid_m3_test scale_server ${MODE} 32 ${QPS} remote ${N1_IP0} ${P0} ${N1_IP1} ${P1} >/tmp/raid_m3_bin/scale_srv.log 2>&1"
      sleep 1.0
      ulimit -l unlimited
      "${BUILD}/source/raid_m3_test" scale_client "${MODE}" 32 "${QPS}" remote "${N0_IP0}" "${P0}" "${N0_IP1}" "${P1}" "${N1_IP0}" "${P0}" "${SCALE_CSV}" | tee -a "${OUT}/scale_sweep.log"
      ssh -o BatchMode=yes "${MN}" "pkill -f '[/]tmp/raid_m3_bin/raid_m3_test' >/dev/null 2>&1 || true"
    done
  done
fi

if [[ "${STAGE}" == "all" || "${STAGE}" == "auto_sweep" ]]; then
  THRESHOLD=${2:-16}
  echo "=== [3b/4] Calibrated kAutoByThreshold (threshold=${THRESHOLD}) Verification Sweep ==="
  SCALE_CSV="${OUT}/scale_sweep.csv"
  PORT_BASE=19300
  for QPS in 1 8 32 128 512; do
    restore_network
    sleep 2.0
    P0=$((PORT_BASE))
    P1=$((PORT_BASE + 1))
    PORT_BASE=$((PORT_BASE + 4))
    ssh -f -o BatchMode=yes "${MN}" "ulimit -l unlimited; /tmp/raid_m3_bin/raid_m3_test scale_server auto ${THRESHOLD} ${QPS} remote ${N1_IP0} ${P0} ${N1_IP1} ${P1} >/tmp/raid_m3_bin/scale_srv.log 2>&1"
    sleep 1.0
    ulimit -l unlimited
    "${BUILD}/source/raid_m3_test" scale_client auto "${THRESHOLD}" "${QPS}" remote "${N0_IP0}" "${P0}" "${N0_IP1}" "${P1}" "${N1_IP0}" "${P0}" "${SCALE_CSV}" | tee -a "${OUT}/scale_sweep.log"
    ssh -o BatchMode=yes "${MN}" "pkill -f '[/]tmp/raid_m3_bin/raid_m3_test' >/dev/null 2>&1 || true"
  done
fi

if [[ "${STAGE}" == "all" || "${STAGE}" == "cmp" ]]; then
  echo "=== [4a/4] Connection Setup Comparison: Legacy rdma_cm (zQP) vs Zero-rdma_cm Pure Verbs OOB ==="
  SETUP_CSV="${OUT}/setup_cmp.csv"
  rm -f "${SETUP_CSV}"

  for QPS in 1 8 32 64 128 512; do
    restore_network
    sleep 1.0
    ssh -f -o BatchMode=yes "${MN}" "ulimit -l unlimited; /tmp/raid_m3_bin/zServer /tmp/raid_m3_bin/node1.json >/tmp/raid_m3_bin/zserver.log 2>&1"
    sleep 1.2
    "${BUILD}/source/zqp_setup_bench" "${CFG}/node0.json" "${N1_IP0}" 1145 "${QPS}" "${SETUP_CSV}" | tee -a "${OUT}/setup_cmp.log" || true
    ssh -o BatchMode=yes "${MN}" "pkill -f '[/]tmp/raid_m3_bin/zServer' >/dev/null 2>&1 || true"
  done

  PORT_BASE=19500
  for ACT in setup_seq setup_batch; do
    for QPS in 1 8 32 64 128 512; do
      restore_network
      sleep 0.8
      P0=$((PORT_BASE))
      P1=$((PORT_BASE + 1))
      PORT_BASE=$((PORT_BASE + 4))
      ssh -f -o BatchMode=yes "${MN}" "ulimit -l unlimited; /tmp/raid_m3_bin/raid_m3_test cmp_server 14 ${N1_IP0} ${P0} ${N1_IP1} ${P1} ${ACT} ${QPS} >/tmp/raid_m3_bin/cmp_srv.log 2>&1"
      sleep 0.8
      "${BUILD}/source/raid_m3_test" cmp_client 14 "${N0_IP0}" "${P0}" "${N0_IP1}" "${P1}" "${N1_IP0}" "${P0}" "${ACT}" "${QPS}" "${SETUP_CSV}" | tee -a "${OUT}/setup_cmp.log"
      ssh -o BatchMode=yes "${MN}" "pkill -f '[/]tmp/raid_m3_bin/raid_m3_test' >/dev/null 2>&1 || true"
    done
  done

  echo "=== [4b/4] Detection & Recovery Comparison: Unilateral Timeout vs Bilateral Push ==="
  DETECT_CSV="${OUT}/detect_cmp.csv"
  rm -f "${DETECT_CSV}"

  # 1) Legacy-equivalent Unilateral RC Timeout (rc_ack_timeout=17 -> ~1.61s)
  restore_network
  sleep 1.5
  ssh -f -o BatchMode=yes "${MN}" "ulimit -l unlimited; /tmp/raid_m3_bin/raid_m3_test cmp_server 17 ${N1_IP0} 19700 ${N1_IP1} 19701 unilateral_timeout 1 >/tmp/raid_m3_bin/cmp_srv.log 2>&1"
  sleep 1.0
  "${BUILD}/source/raid_m3_test" cmp_client 17 "${N0_IP0}" 19700 "${N0_IP1}" 19701 "${N1_IP0}" 19700 unilateral_timeout 1 "${DETECT_CSV}" | tee -a "${OUT}/detect_cmp.log"
  ssh -o BatchMode=yes "${MN}" "pkill -f '[/]tmp/raid_m3_bin/raid_m3_test' >/dev/null 2>&1 || true"

  # 2) Tuned Silent-Blackhole RC Timeout (rc_ack_timeout=14 -> ~200ms)
  restore_network
  sleep 1.5
  ssh -f -o BatchMode=yes "${MN}" "ulimit -l unlimited; /tmp/raid_m3_bin/raid_m3_test cmp_server 14 ${N1_IP0} 19710 ${N1_IP1} 19711 unilateral_timeout 1 >/tmp/raid_m3_bin/cmp_srv.log 2>&1"
  sleep 1.0
  "${BUILD}/source/raid_m3_test" cmp_client 14 "${N0_IP0}" 19710 "${N0_IP1}" 19711 "${N1_IP0}" 19710 unilateral_timeout 1 "${DETECT_CSV}" | tee -a "${OUT}/detect_cmp.log"
  ssh -o BatchMode=yes "${MN}" "pkill -f '[/]tmp/raid_m3_bin/raid_m3_test' >/dev/null 2>&1 || true"

  # 3) Bilateral NicMonitor + TcpBond kNicEvent Push (< 1ms)
  restore_network
  sleep 1.5
  ssh -f -o BatchMode=yes "${MN}" "ulimit -l unlimited; /tmp/raid_m3_bin/raid_m3_test cmp_server 17 ${N1_IP0} 19720 ${N1_IP1} 19721 bilateral_push 1 >/tmp/raid_m3_bin/cmp_srv.log 2>&1"
  sleep 1.0
  "${BUILD}/source/raid_m3_test" cmp_client 17 "${N0_IP0}" 19720 "${N0_IP1}" 19721 "${N1_IP0}" 19720 bilateral_push 1 "${DETECT_CSV}" | tee -a "${OUT}/detect_cmp.log"
  ssh -o BatchMode=yes "${MN}" "pkill -f '[/]tmp/raid_m3_bin/raid_m3_test' >/dev/null 2>&1 || true"
fi

echo "=== M3 Hardware Stage (${STAGE}) Completed Successfully! ==="
