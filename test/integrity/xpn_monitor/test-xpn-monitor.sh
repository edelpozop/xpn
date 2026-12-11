#!/bin/bash
#set -x

#
#  Integrity test of xpn_monitor and xpn_monitor_viewer.py
#
#  Usage: ./test-xpn-monitor.sh [<work dir>]
#
#  1) Launches a workload with known I/O (several short-lived dd, shorter than
#     the sampling interval, and a longer one) under xpn_monitor and checks that:
#       - every line is valid JSON, with meta / samples / end records
#       - the exit code of the command is returned
#       - the bytes written by the process group (sum of rate * dt) are the
#         bytes really written: short-lived and reaped children are neither
#         lost nor counted twice
#       - the CPU time of the group matches the rusage of the command
#  2) Sends the records by UDP to xpn_monitor_viewer.py and checks that the
#     saved copy is identical and that the web API serves them.
#

XPN_DIR="$(cd "$(dirname "$0")/../../.." && pwd)"
MON="${XPN_DIR}/src/xpn_monitor/xpn_monitor"
VIEWER="${XPN_DIR}/src/xpn_monitor/xpn_monitor_viewer.py"
WORK="${1:-/tmp/xpn-monitor-test}"
UDP_PORT="${UDP_PORT:-39999}"
HTTP_PORT="${HTTP_PORT:-38099}"

if [ ! -x "${MON}" ]; then echo "[FAIL] ${MON} not built"; exit 1; fi

rm -fr   "${WORK}"
mkdir -p "${WORK}/udp"
RESULT=0

# viewer receiving by UDP
python3 "${VIEWER}" --udp "${UDP_PORT}" --save "${WORK}/udp" --http "${HTTP_PORT}" --bind 127.0.0.1 > "${WORK}/viewer.log" 2>&1 &
VIEWER_PID=$!
trap 'kill ${VIEWER_PID} 2> /dev/null; wait ${VIEWER_PID} 2> /dev/null' EXIT
sleep 1

# workload: 8 x 40 MiB short-lived dd + 1 x 160 MiB, then exit code 7
cat > "${WORK}/workload.sh" <<EOF
#!/bin/bash
for i in 1 2 3 4 5 6 7 8; do
  dd if=/dev/zero of=${WORK}/f\$i bs=1M count=40 status=none
  rm -f ${WORK}/f\$i
  sleep 0.15
done
dd if=/dev/zero of=${WORK}/big bs=64k count=2560 status=none
rm -f ${WORK}/big
sleep 1.2 | dd of=${WORK}/slow status=none     # a dd alive for > 2 intervals (no data): always seen in procs[]
rm -f ${WORK}/slow
exit 7
EOF
chmod +x "${WORK}/workload.sh"

"${MON}" -q -i 0.5 -o "${WORK}/run.jsonl" -u "127.0.0.1:${UDP_PORT}" -T test=monitor -- "${WORK}/workload.sh"
RC=$?
if [ "${RC}" == "7" ]; then echo "[OK]   exit code of the command returned (7)"; else echo "[FAIL] exit code ${RC} instead of 7"; RESULT=1; fi

sleep 1

python3 - "${WORK}/run.jsonl" <<'EOF' || RESULT=1
import json, sys

ok = True
def check(cond, msg):
    global ok
    print(("[OK]   " if cond else "[FAIL] ") + msg)
    ok = ok and cond

recs = []
with open(sys.argv[1]) as f:
    for n, line in enumerate(f, 1):
        try:
            recs.append(json.loads(line))
        except ValueError:
            check(False, "line %d is not valid JSON" % n)

types = [r["type"] for r in recs]
check(types[0] == "meta" and types[-1] == "end" and types.count("sample") >= 3, "meta, %d samples, end" % types.count("sample"))
meta, end = recs[0], recs[-1]
check(meta["tags"].get("test") == "monitor", "tags in meta")
check(end.get("reason") == "command_exit" and end.get("exit_code") == 7, "end record: command_exit, exit_code 7")

samples = [r for r in recs if r["type"] == "sample"]
for key in ("cpu", "mem", "sys", "vm", "disks", "fs", "net", "procs", "groups"):
    check(all(key in s for s in samples), "samples have '%s'" % key)

group = meta["cmd"][0].rsplit("/", 1)[-1]
written = cpu = 0.0
for s in samples:
    for g in s["groups"]:
        if g["name"] == group:
            written += (g["wchar_Bps"] or 0) * s["dt"]
            cpu += (g["cpu_pct"] or 0) * s["dt"] / 100.0

expected = 8 * 40 * 2**20 + 2560 * 65536
err = abs(written - expected) / expected
check(err < 0.02, "bytes written by the group: %.1f MiB, expected %.1f MiB (error %.2f%%)" % (written / 2**20, expected / 2**20, err * 100))

ru = end["cmd_rusage"]
rcpu = ru["user_s"] + ru["system_s"]
check(abs(cpu - rcpu) <= 0.05 + 0.1 * rcpu, "CPU of the group: %.2f s, rusage of the command: %.2f s" % (cpu, rcpu))

short = {p["pid"] for s in samples for p in s["procs"] if p["name"] == "dd"}
check(len(short) >= 1, "dd processes seen in the samples (%d)" % len(short))

sys.exit(0 if ok else 1)
EOF

# UDP copy and web API
SAVED=$(ls "${WORK}"/udp/*.jsonl 2> /dev/null | head -1)
if [ -n "${SAVED}" ] && cmp -s "${SAVED}" "${WORK}/run.jsonl"; then
  echo "[OK]   records received by UDP identical to the file"
else
  echo "[FAIL] records received by UDP differ from the file"; RESULT=1
fi

N=$(curl -s "http://127.0.0.1:${HTTP_PORT}/api/snapshot" | python3 -c "import json,sys; d=json.load(sys.stdin); print(sum(len(h['samples']) for h in d['hosts'].values()))" 2> /dev/null)
NS=$(grep -c '"type":"sample"' "${WORK}/run.jsonl")
if [ "${N}" == "${NS}" ]; then echo "[OK]   web API serves the ${N} samples"; else echo "[FAIL] web API serves '${N}' samples, expected ${NS}"; RESULT=1; fi

if curl -s "http://127.0.0.1:${HTTP_PORT}/" | grep -q "<title>XPN monitor</title>"; then
  echo "[OK]   dashboard served"
else
  echo "[FAIL] dashboard not served"; RESULT=1
fi

python3 "${VIEWER}" --summary "${WORK}/run.jsonl" > "${WORK}/summary.txt" && grep -q "process group" "${WORK}/summary.txt" \
  && echo "[OK]   --summary" || { echo "[FAIL] --summary"; RESULT=1; }
python3 "${VIEWER}" --csv "${WORK}/run.csv" "${WORK}/run.jsonl" > /dev/null && [ "$(wc -l < "${WORK}/run.csv")" == "$((NS + 1))" ] \
  && echo "[OK]   --csv" || { echo "[FAIL] --csv"; RESULT=1; }

echo ""
if [ "${RESULT}" == "0" ]; then echo "test-xpn-monitor: PASSED"; rm -fr "${WORK}"; else echo "test-xpn-monitor: FAILED (see ${WORK})"; fi
exit ${RESULT}
