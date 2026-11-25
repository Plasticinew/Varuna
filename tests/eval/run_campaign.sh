#!/bin/bash
# Multi-trial evaluation. One factor moves at a time, and each point is
# repeated. Steady-state runs first; link failures are last.
#
#   SKIP_MICRO=1 SKIP_HERD=1 ./run_campaign.sh
#
# Restores tests/motor/config/tpcc_config.json on the way out.

set -euo pipefail

ROOT=/users/X1aoyang/Varuna
EVAL=${ROOT}/tests/eval
MOTOR=${ROOT}/tests/motor
MULTI=${EVAL}/results/multi
MN=${MN:-node-1.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us}

mkdir -p "${MULTI}/logs" "${MULTI}/timelines"

BAK=$(mktemp -d)
cp "${MOTOR}/config/tpcc_config.json" "${BAK}/tpcc_config.json"
cleanup() {
  cp "${BAK}/tpcc_config.json" "${MOTOR}/config/tpcc_config.json"
  scp -q "${MOTOR}/config/tpcc_config.json" "${MN}:${MOTOR}/config/tpcc_config.json" || true
  rm -rf "${BAK}"
}
trap cleanup EXIT

phase() {
  echo "PHASE $* $(date +%H:%M:%S)"
}

wait_link() {
  local i
  for i in $(seq 1 40); do
    if ibstat mlx5_2 2>/dev/null | grep -q "State: Active"; then
      return 0
    fi
    sleep 0.25
  done
  echo "mlx5_2 is not Active" >&2
  ibstat mlx5_2 >&2 || true
  return 1
}

record_failover() {
  local trial=$1
  local name=$2
  local system=$3
  python3 - "${trial}" "${system}" "${MOTOR}/perf/logs/failover_${name}.log" \
    "${MULTI}/motor_failover_trials.csv" \
    "${MOTOR}/build-varuna-probe/compute_node/run" <<'PY'
import pathlib, re, sys
trial, system, log_path, csv_path, run_dir = sys.argv[1:]
text = pathlib.Path(log_path).read_text(errors="replace")
plain = re.sub(r"\x1b\[[0-9;]*m", "", text)
correct = incorrect = 0
walls = []
switches = []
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
decided = correct + incorrect
native = system == "motor_native"
if native or (not walls and check_v != "1"):
    aborted = 1
    correct = incorrect = 0
    recovery = ""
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
row = f"{trial},{system},{correct},{incorrect},{aborted},{check_v},{recovery},{detect}"
with open(csv_path, "a", encoding="utf-8") as handle:
    handle.write(row + "\n")
print("FAILOVER", row)
PY
}

wait_link
phase start

if [[ ${SKIP_MICRO:-0} != 1 ]]; then
  phase micro
  TRIALS=${MICRO_TRIALS:-10} bash "${EVAL}/run_micro.sh"
  phase micro_done
fi

if [[ ${SKIP_HERD:-0} != 1 ]]; then
  phase herd
  TRIALS=${HERD_TRIALS:-10} CORRECT_RUNS=${HERD_CORRECT:-5} TIMELINE_RUNS=${HERD_TIMELINE:-5} \
    bash "${ROOT}/tests/herd_rpc/perf/run_herd_eval.sh"
  phase herd_done
fi

if [[ ${SKIP_MOTOR:-0} != 1 ]]; then
  phase motor
  rm -f "${MULTI}/motor_tpcc.csv"
  SKIP_BUILD=1 REPEATS=${MOTOR_REPEATS:-5} ATTEMPTED_NUM=${MOTOR_ATTEMPTS:-10000} \
    CSV="${MULTI}/motor_tpcc.csv" \
    bash "${MOTOR}/perf/run_compare.sh"
  phase motor_done
fi

# Failover edits the TPC-C file itself and restores the copy it took at
# start. Put the original back first so that copy is the steady-state file.
cp "${BAK}/tpcc_config.json" "${MOTOR}/config/tpcc_config.json"

if [[ ${SKIP_FAILOVER:-0} != 1 ]]; then
  phase failover
  printf '%s\n' 'trial,system,correct,incorrect,aborted,consistency_pass,recovery_us,detect_us' \
    > "${MULTI}/motor_failover_trials.csv"
  t=0
  while [[ ${t} -lt ${FAILOVER_TRIALS:-5} ]]; do
    t=$((t + 1))
    phase "failover_pair_${t}"
    wait_link
    bash "${MOTOR}/perf/run_failover.sh" varuna
    cp "${MOTOR}/perf/logs/failover_varuna.log" "${MULTI}/logs/fast_failover_t${t}.log"
    if grep -q "name=switch_start" "${MOTOR}/perf/logs/failover_varuna.log"; then
      cp "${MOTOR}/perf/motor_failover_timeline.csv" "${MULTI}/timelines/varuna_${t}.csv"
      cp "${MOTOR}/perf/motor_failover_timeline_meta.csv" "${MULTI}/timelines/varuna_${t}_meta.csv"
    fi
    record_failover "${t}" varuna motor_varuna
    wait_link
    bash "${MOTOR}/perf/run_failover.sh" blind
    record_failover "${t}" blind motor_blind
    wait_link
  done
  n=0
  while [[ ${n} -lt ${NATIVE_FAILOVER:-3} ]]; do
    n=$((n + 1))
    phase "failover_native_${n}"
    wait_link
    bash "${MOTOR}/perf/run_failover.sh" native
    record_failover "${n}" native motor_native
    wait_link
  done
  phase failover_done
fi

if [[ ${SKIP_PLOT:-0} != 1 ]]; then
  phase plot
  python3 "${EVAL}/plot_raid.py"
  phase plot_done
fi

phase done
