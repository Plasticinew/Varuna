#!/bin/bash
# Five Motor link failures with RAID_SLOW_PATH=1. Does not touch the
# steady-state CSVs.

set -euo pipefail

ROOT=/users/X1aoyang/Varuna
MOTOR=${ROOT}/tests/motor
MULTI=${ROOT}/tests/eval/results/multi
LOG=${MULTI}/logs
CSV=${MULTI}/motor_failover_slow.csv
MN=${MN:-node-1.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us}

mkdir -p "${LOG}"
printf '%s\n' 'trial,system,correct,incorrect,aborted,consistency_pass,recovery_us' > "${CSV}"

ssh -o BatchMode=yes "${MN}" 'if [[ -f /tmp/motor_mempool.pid ]]; then kill "$(cat /tmp/motor_mempool.pid)" >/dev/null 2>&1 || true; fi; pkill -x motor_mempool >/dev/null 2>&1 || true'

record() {
  local trial=$1
  python3 - "${trial}" "${MOTOR}/perf/logs/failover_varuna.log" "${CSV}" <<'PY'
import pathlib, re, sys
trial, log_path, csv_path = sys.argv[1:]
text = pathlib.Path(log_path).read_text(errors="replace")
plain = re.sub(r"\x1b\[[0-9;]*m", "", text)
print("banner", "force two-phase CAS" in plain)
correct = incorrect = 0
walls, switches = [], []
for line in plain.splitlines():
    m = re.search(
        r"RECOVERY_STAT mode=(\S+) correct=(\d+) incorrect=(\d+) .* wall_ns=(\d+) fail=(\d+)",
        line,
    )
    if m and m.group(5) == "0":
        correct += int(m.group(2))
        incorrect += int(m.group(3))
        walls.append(int(m.group(4)))
        print("STAT", m.group(1), m.group(2), m.group(3))
    m = re.search(r"EVENT .* wall_ns=(\d+) name=switch_start", line)
    if m:
        switches.append(int(m.group(1)))
check = re.search(r"^TPCC_CHECK .*$", plain, re.M)
check_v = "-1"
detail = ""
if check:
    detail = check.group(0)
    passed = re.search(r"pass=(\d+)", detail)
    check_v = passed.group(1) if passed else "-1"
decided = correct + incorrect
if decided == 0:
    aborted, correct, incorrect, recovery = 1, 0, 0, ""
else:
    aborted = 0
    recovery = f"{(min(walls) - min(switches)) / 1000.0:.3f}" if walls and switches else ""
row = f"{trial},motor_varuna_slow,{correct},{incorrect},{aborted},{check_v},{recovery}"
with open(csv_path, "a", encoding="utf-8") as handle:
    handle.write(row + "\n")
print("FAILOVER", row)
if detail:
    print("CHECK", detail)
PY
}

for t in 1 2 3 4 5; do
  echo "PHASE failover_slow_${t} $(date +%H:%M:%S)"
  RAID_SLOW_PATH=1 bash "${MOTOR}/perf/run_failover.sh" varuna
  cp "${MOTOR}/perf/logs/failover_varuna.log" "${LOG}/slow_failover_t${t}.log"
  record "${t}"
done
echo "PHASE failover_done $(date +%H:%M:%S)"
ibstat mlx5_2 | awk '/State:|Rate/'
