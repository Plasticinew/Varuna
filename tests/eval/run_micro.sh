#!/bin/bash
# Steady-state Read/Write/CAS/FAA ping-pong, batched bandwidth, and
# NCCL / batch / transaction / RPC patterns. Does not inject a link failure.
#
#   ./run_micro.sh

set -euo pipefail

ROOT=/users/X1aoyang/Varuna
EVAL=${ROOT}/tests/eval
OUT=${EVAL}/results/multi
LOG=${OUT}/logs
MN=node-1
CFG=${EVAL}/config
TRIALS=${TRIALS:-10}

mkdir -p "${LOG}"
cmake -S "${ROOT}" -B "${ROOT}/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "${ROOT}/build" -j"$(nproc)" --target raid_micro zServer

BIN=${ROOT}/build/source/raid_micro
SERVER=${ROOT}/build/source/zServer

ssh -o BatchMode=yes "${MN}" 'pkill -x zServer >/dev/null 2>&1 || true; pkill -x raid_micro >/dev/null 2>&1 || true'
scp -q "${SERVER}" "${CFG}/node1.json" "${MN}:/tmp/"
ssh -f -o BatchMode=yes "${MN}" 'chmod +x /tmp/zServer; ulimit -l unlimited; /tmp/zServer /tmp/node1.json >/tmp/zServer_raid_micro.log 2>&1'

cleanup() {
  ssh -o BatchMode=yes "${MN}" 'pkill -x zServer >/dev/null 2>&1 || true' || true
}
trap cleanup EXIT

# rdma_cm listen does not show up as a TCP socket in ss. Give the DC pool time to come up.
sleep 2
if ! ssh -o BatchMode=yes "${MN}" 'pgrep -x zServer >/dev/null'; then
  ssh -o BatchMode=yes "${MN}" 'cat /tmp/zServer_raid_micro.log' >&2 || true
  exit 1
fi

ulimit -l unlimited
"${BIN}" "${CFG}/node0.json" "${CFG}/target.json" "${TRIALS}" | tee "${LOG}/raid_micro.log"

python3 - "${LOG}/raid_micro.log" "${OUT}" <<'PY'
import csv, pathlib, re, sys
log = pathlib.Path(sys.argv[1]).read_text(errors="replace")
out = pathlib.Path(sys.argv[2])
rows = []
for line in log.splitlines():
    if not line.startswith("RESULT "):
        continue
    item = dict(re.findall(r"(\w+)=(\S+)", line))
    rows.append(item)
if not rows:
    raise SystemExit("no RESULT lines")
fields = ["kind", "op", "system", "bytes", "batch", "trial", "n", "p25_us", "p50_us", "p75_us", "p99_us", "mean_us", "kops", "gbps"]
with (out / "raid_micro.csv").open("w", newline="") as handle:
    writer = csv.DictWriter(handle, fieldnames=fields, extrasaction="ignore")
    writer.writeheader()
    writer.writerows(rows)
print(f"wrote {out / 'raid_micro.csv'} rows={len(rows)}")
PY
