#!/bin/bash
# Compare Motor on the two-phase CAS path with the steady-state fast path.
# RAID_SLOW_PATH=1 skips zQP_post_send_async_fast. Each trial runs every
# thread count on the slow path, then the same points on the fast path.
# Failover is five link cuts on the slow path only.
#
# Restores tests/motor/config/tpcc_config.json on the way out.

set -euo pipefail

ROOT=/users/X1aoyang/Varuna
MOTOR=${ROOT}/tests/motor
EVAL=${ROOT}/tests/eval
MULTI=${EVAL}/results/multi
SLOW_CSV=${MULTI}/motor_tpcc_slow.csv
FAST_CSV=${MULTI}/motor_tpcc_fast_paired.csv
FAIL_CSV=${MULTI}/motor_failover_slow.csv
LOG=${MULTI}/logs
MN=${MN:-node-1.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us}

mkdir -p "${MULTI}" "${LOG}"

BAK=$(mktemp -d)
cp "${MOTOR}/config/tpcc_config.json" "${BAK}/tpcc_config.json"
cleanup() {
  cp "${BAK}/tpcc_config.json" "${MOTOR}/config/tpcc_config.json"
  scp -q "${MOTOR}/config/tpcc_config.json" "${MN}:${MOTOR}/config/tpcc_config.json" || true
  rm -rf "${BAK}"
}
trap cleanup EXIT

phase() { echo "PHASE $* $(date +%H:%M:%S)"; }

wait_link() {
  local i
  for i in $(seq 1 40); do
    if ibstat mlx5_2 2>/dev/null | grep -q "State: Active"; then
      return 0
    fi
    sleep 0.25
  done
  echo "mlx5_2 is not Active" >&2
  return 1
}

record_failover() {
  local trial=$1
  python3 - "${trial}" "${MOTOR}/perf/logs/failover_varuna.log" "${FAIL_CSV}" \
    "${MOTOR}/build-varuna-probe/compute_node/run" <<'PY'
import pathlib, re, sys
trial, log_path, csv_path, run_dir = sys.argv[1:]
text = pathlib.Path(log_path).read_text(errors="replace")
plain = re.sub(r"\x1b\[[0-9;]*m", "", text)
if "RAID_SLOW_PATH force two-phase CAS" not in plain and "force two-phase CAS" not in text:
    print("warning: slow-path banner missing from", log_path)
correct = incorrect = 0
walls, switches = [], []
for line in plain.splitlines():
    m = re.search(
        r"RECOVERY_STAT mode=\S+ correct=(\d+) incorrect=(\d+) .* wall_ns=(\d+) fail=(\d+)",
        line,
    )
    if m and m.group(4) == "0":
        correct += int(m.group(1))
        incorrect += int(m.group(2))
        walls.append(int(m.group(3)))
    m = re.search(r"EVENT .* wall_ns=(\d+) name=switch_start", line)
    if m:
        switches.append(int(m.group(1)))
check = re.search(r"TPCC_CHECK pass=(\d+)", plain)
check_v = check.group(1) if check else "-1"
detail = ""
for line in plain.splitlines():
    if line.startswith("TPCC_CHECK "):
        detail = line
decided = correct + incorrect
if not walls and check_v != "1":
    aborted, correct, incorrect, recovery = 1, 0, 0, ""
else:
    aborted = 0
    recovery = f"{(min(walls) - min(switches)) / 1000.0:.3f}" if walls and switches else ""
detect = ""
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
            body = probe.read_text(errors="replace").splitlines()[1:]
            for line in body:
                if not line.strip():
                    continue
                t_ns = int(line.split()[0])
                if t_ns < fail_ns:
                    last = t_ns
            if last is not None:
                detect = f"{(fail_ns - last) / 1000.0:.3f}"
row = f"{trial},motor_varuna_slow,{correct},{incorrect},{aborted},{check_v},{recovery},{detect}"
with open(csv_path, "a", encoding="utf-8") as handle:
    handle.write(row + "\n")
print("FAILOVER", row)
if detail:
    print("CHECK", detail)
PY
}

wait_link
phase build
cmake --build "${ROOT}/build" -j"$(nproc)" --target raid
make -C "${MOTOR}/build-varuna" -j"$(nproc)" run
make -C "${MOTOR}/build-varuna-probe" -j"$(nproc)" run

if [[ ${SKIP_PERF:-0} != 1 ]]; then
  phase perf
  rm -f "${SLOW_CSV}" "${FAST_CSV}"
  for trial in 1 2 3 4 5; do
    phase "perf_slow_${trial}"
    RAID_SLOW_PATH=1 SKIP_BUILD=1 REPEATS=1 THREADS="2 4 8 16" \
      VARIANTS=varuna ATTEMPTED_NUM=10000 CSV="${SLOW_CSV}" \
      bash "${MOTOR}/perf/run_compare.sh"
    if ! grep -q "force two-phase CAS" "${MOTOR}/perf/logs/motor_varuna_t2_c2_r1.log"; then
      echo "slow path banner missing from steady-state log" >&2
      exit 1
    fi
    phase "perf_fast_${trial}"
    env -u RAID_SLOW_PATH SKIP_BUILD=1 REPEATS=1 THREADS="2 4 8 16" \
      VARIANTS=varuna ATTEMPTED_NUM=10000 CSV="${FAST_CSV}" \
      bash "${MOTOR}/perf/run_compare.sh"
  done
  phase perf_done
fi

cp "${BAK}/tpcc_config.json" "${MOTOR}/config/tpcc_config.json"
phase failover
printf '%s\n' 'trial,system,correct,incorrect,aborted,consistency_pass,recovery_us,detect_us' > "${FAIL_CSV}"
t=0
while [[ ${t} -lt 5 ]]; do
  t=$((t + 1))
  phase "failover_slow_${t}"
  wait_link
  RAID_SLOW_PATH=1 bash "${MOTOR}/perf/run_failover.sh" varuna
  cp "${MOTOR}/perf/logs/failover_varuna.log" "${LOG}/slow_failover_t${t}.log"
  record_failover "${t}"
  wait_link
done
phase done
