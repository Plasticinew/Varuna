#!/bin/bash
# Measure HERD request-path throughput, recovery outcomes, and the
# Varuna failover timeline. Writes CSV files next to this script.
#
#   ./run_herd_eval.sh
#
# Node-0 is the client (mlx5_2, backup mlx5_3). Node-1 is the worker.

set -euo pipefail

ROOT=/users/X1aoyang/Varuna
BIN=${ROOT}/tests/herd_rpc/build/herd_rpc_bench
OUT=${ROOT}/tests/herd_rpc/perf
LOG=${OUT}/logs
IP=10.10.1.3
PORT=18515
DEV=mlx5_2
BACKUP=mlx5_3
MN_SSH=${MN_SSH:-node-1.x1aoyang-326955.adslremotememory-pg0.utah.cloudlab.us}

mkdir -p "${LOG}"
if [[ ! -f "${ROOT}/tests/herd_rpc/build/CMakeCache.txt" ]]; then
  cmake -S "${ROOT}/tests/herd_rpc" -B "${ROOT}/tests/herd_rpc/build" -DCMAKE_BUILD_TYPE=Release
fi
cmake --build "${ROOT}/tests/herd_rpc/build" -j"$(nproc)" --target herd_rpc_bench herd_rpc_test

start_server() {
  local backup_dev=$1
  ssh -o BatchMode=yes "${MN_SSH}" 'pkill -x herd_rpc_bench >/dev/null 2>&1 || true; sleep 0.3; rm -f /tmp/herd_rpc_bench'
  scp -q "${BIN}" "${MN_SSH}:/tmp/herd_rpc_bench"
  ssh -o BatchMode=yes "${MN_SSH}" "chmod +x /tmp/herd_rpc_bench; ulimit -l unlimited; nohup /tmp/herd_rpc_bench server ${IP} ${PORT} ${DEV} ${backup_dev} >/tmp/herd_bench_server.log 2>&1 </dev/null &"
  local i
  for i in $(seq 1 30); do
    if ssh -o BatchMode=yes "${MN_SSH}" 'grep -q listening /tmp/herd_bench_server.log'; then
      return 0
    fi
    sleep 0.2
  done
  ssh -o BatchMode=yes "${MN_SSH}" 'cat /tmp/herd_bench_server.log' >&2 || true
  return 1
}

stop_server() {
  ssh -o BatchMode=yes "${MN_SSH}" 'pkill -x herd_rpc_bench >/dev/null 2>&1 || true' || true
}
trap stop_server EXIT

ulimit -l unlimited
: > "${LOG}/perf.log"
TRIALS=${TRIALS:-5}
PERF_SEC=${PERF_SEC:-1.0}
DEPTHS=${DEPTHS:-"1 2 4 8 16"}
CORRECT_RUNS=${CORRECT_RUNS:-5}
TIMELINE_RUNS=${TIMELINE_RUNS:-5}
for trial in $(seq 1 "${TRIALS}"); do
  for depth in ${DEPTHS}; do
    start_server "${DEV}"
    echo "PERF_TRIAL ${trial} DEPTH ${depth}" | tee -a "${LOG}/perf.log"
    "${BIN}" perf "${IP}" "${PORT}" "${DEV}" "${PERF_SEC}" "${depth}" | tee -a "${LOG}/perf.log"
    stop_server
  done
done
: > "${LOG}/correct.log"
for run in $(seq 1 "${CORRECT_RUNS}"); do
  start_server "${DEV}"
  echo "CORRECT_RUN ${run}" | tee -a "${LOG}/correct.log"
  "${BIN}" correct "${IP}" "${PORT}" "${DEV}" 40 | tee -a "${LOG}/correct.log"
  stop_server
done
: > "${LOG}/timeline.log"
for mode in varuna rc_rebuild; do
  for run in $(seq 1 "${TIMELINE_RUNS}"); do
    start_server "${BACKUP}"
    echo "TIMELINE_RUN ${run} MODE ${mode}" | tee -a "${LOG}/timeline.log"
    "${BIN}" timeline "${IP}" "${PORT}" "${DEV}" 30 8 "${BACKUP}" "${mode}" | tee -a "${LOG}/timeline.log"
    stop_server
  done
done

python3 - "${OUT}" <<'PY'
import pathlib, re, sys
out = pathlib.Path(sys.argv[1])
logs = out / "logs"

trials = ["system,depth,trial,kops,p25_us,p50_us,p75_us,p99_us"]
groups = {}
trial = 0
for line in (logs / "perf.log").read_text().splitlines():
    mark = re.search(r"PERF_TRIAL (\d+)", line)
    if mark:
        trial = int(mark.group(1))
    m = re.search(
        r"PERF system=(\S+) depth=(\d+) .* kops=([0-9.]+) p25_ns=(\d+) p50_ns=(\d+) p75_ns=(\d+) p99_ns=(\d+)",
        line,
    )
    if m:
        row = (
            m.group(1),
            int(m.group(2)),
            trial,
            float(m.group(3)),
            int(m.group(4)) / 1000.0,
            int(m.group(5)) / 1000.0,
            int(m.group(6)) / 1000.0,
            int(m.group(7)) / 1000.0,
        )
        groups.setdefault((row[0], row[1]), []).append(row)
        trials.append(
            f"{row[0]},{row[1]},{row[2]},{row[3]:.3f},{row[4]:.3f},{row[5]:.3f},{row[6]:.3f},{row[7]:.3f}"
        )
(out / "herd_perf_trials.csv").write_text("\n".join(trials) + "\n")

def median(values):
    ordered = sorted(values)
    mid = len(ordered) // 2
    if len(ordered) % 2:
        return ordered[mid]
    return (ordered[mid - 1] + ordered[mid]) / 2.0

perf = ["system,kops,p25_us,p50_us,p75_us,p99_us"]
for system in ("herd_native", "herd_varuna"):
    rows = groups.get((system, 1), [])
    if rows:
        perf.append(
            f"{system},{median([row[3] for row in rows]):.3f},"
            f"{median([row[4] for row in rows]):.3f},{median([row[5] for row in rows]):.3f},"
            f"{median([row[6] for row in rows]):.3f},{median([row[7] for row in rows]):.3f}"
        )
(out / "herd_perf.csv").write_text("\n".join(perf) + "\n")

correct_rows = ["run,system,requests,correct,duplicate,lost,mismatch"]
run = 0
for line in (logs / "correct.log").read_text().splitlines():
    mark = re.search(r"CORRECT_RUN (\d+)", line)
    if mark:
        run = int(mark.group(1))
    m = re.search(
        r"CORRECT system=(\S+) trials=(\d+) correct=(\d+) duplicate=(\d+) lost=(\d+) mismatch=(\d+)",
        line,
    )
    if m:
        correct_rows.append(f"{run}," + ",".join(m.groups()))
if len(correct_rows) == 1:
    raise SystemExit("no CORRECT lines")
(out / "herd_correct_trials.csv").write_text("\n".join(correct_rows) + "\n")

pooled = {}
for row in correct_rows[1:]:
    run_id, system, requests, correct, duplicate, lost, mismatch = row.split(",")
    bucket = pooled.setdefault(system, [0, 0, 0, 0, 0, 0])
    bucket[0] += 1
    bucket[1] += int(requests)
    bucket[2] += int(correct)
    bucket[3] += int(duplicate)
    bucket[4] += int(lost)
    bucket[5] += int(mismatch)
pooled_rows = ["system,runs,trials,correct,duplicate,lost,mismatch"]
for system, bucket in pooled.items():
    pooled_rows.append(system + "," + ",".join(str(v) for v in bucket))
(out / "herd_correct.csv").write_text("\n".join(pooled_rows) + "\n")

timeline_rows = ["mode,run,t_us,kops"]
meta_rows = ["mode,run,bucket_us,fail_us,recovery_us"]
run = 0
cur_mode = "varuna"
for line in (logs / "timeline.log").read_text().splitlines():
    mark = re.search(r"TIMELINE_RUN (\d+) MODE (\S+)", line)
    if mark:
        run = int(mark.group(1))
        cur_mode = mark.group(2)
    m = re.search(r"TIMELINE_META mode=(\S+) bucket_us=(\d+) fail_us=(\d+) recovery_us=([0-9.]+)", line)
    if m:
        meta_rows.append(f"{m.group(1)},{run},{m.group(2)},{m.group(3)},{m.group(4)}")
    m = re.search(r"TIMELINE_ROW mode=(\S+) t_us=(\d+) kops=([0-9.]+)", line)
    if m:
        timeline_rows.append(f"{m.group(1)},{run},{m.group(2)},{m.group(3)}")
if len(meta_rows) == 1:
    raise SystemExit("timeline meta missing")
(out / "herd_timeline_trials.csv").write_text("\n".join(timeline_rows) + "\n")
(out / "herd_timeline_meta.csv").write_text("\n".join(meta_rows) + "\n")
varuna_metas = [row.split(",") for row in meta_rows[1:] if row.startswith("varuna,")]
recoveries = [(float(cols[4]), int(cols[1])) for cols in varuna_metas]
median_run = sorted(recoveries)[len(recoveries) // 2][1]
rep = ["t_us,kops"]
for row in timeline_rows[1:]:
    mode, run_id, t_us, kops = row.split(",")
    if mode == "varuna" and int(run_id) == median_run:
        rep.append(f"{t_us},{kops}")
(out / "herd_timeline.csv").write_text("\n".join(rep) + "\n")
print(
    f"wrote {out}/herd_perf_trials.csv "
    f"correct_rows={len(correct_rows)-1} timeline_runs={len(meta_rows)-1}"
)
PY
