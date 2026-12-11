#!/bin/bash
#set -x

#
#  Integrity test of the XPN internal counters (xpn_stats) read by xpn_monitor
#
#  Usage: ./test-xpn-stats.sh [<work dir>]
#
#  Starts a local xpn_server (sck, without MQTT) and checks:
#  1) copy of 64 MiB to XPN and back (cp-local2xpn / cp-xpn2local) under
#     xpn_monitor:
#    - the bytes and operations counted by the server and the clients are the
#      real ones (exact)
#    - the short-lived clients are seen and their segments removed
#    - the server removes its segment when it ends with no monitor running
#    - xpn_monitor_viewer.py --summary prints the profile of the application
#  2) xpn-stats-patterns.c (known access patterns) on a partition of 4 servers
#     (the same xpn_server with 4 directories), with XPN_STATS_REPORT and
#     xpn_monitor -x (nothing from /proc or /sys):
#    - access pattern, alignment, blocks and servers per request, files and
#      load per server in the report are the exact values
#    - the time series of xpn_monitor -x has the same access counters
#    - xpn_stats_report.py builds the profile and the --json features
#

XPN_DIR="$(cd "$(dirname "$0")/../../.." && pwd)"
MON="${XPN_DIR}/src/xpn_monitor/xpn_monitor"
VIEWER="${XPN_DIR}/src/xpn_monitor/xpn_monitor_viewer.py"
SERVER="${XPN_DIR}/src/xpn_server/xpn_server"
TERMINATE="${XPN_DIR}/src/xpn_server/xpn_terminate_server"
UTILS="${XPN_DIR}/src/utils"
REPORT="${XPN_DIR}/src/xpn_monitor/xpn_stats_report.py"
WORK="${1:-/tmp/xpn-stats-test}"
export XPN_SCK_PORT="${XPN_SCK_PORT:-3466}"
export XPN_STATS_DIR="${WORK}/shm"      # private directory: other XPN processes of the node do not interfere

for f in "${MON}" "${SERVER}" "${UTILS}/cp-local2xpn" "${UTILS}/cp-xpn2local"; do
  if [ ! -x "${f}" ]; then echo "[FAIL] ${f} not built"; exit 1; fi
done

rm -fr   "${WORK}"
mkdir -p "${WORK}/data" "${WORK}/shm" "${WORK}/reports" "${WORK}/d0" "${WORK}/d1" "${WORK}/d2" "${WORK}/d3"
RESULT=0

cat > "${WORK}/xpn.conf" <<EOF
[partition]
partition_name = P1
replication_level = 0
bsize = 512k
server_url = sck_server://localhost${WORK}/data
EOF

"${SERVER}" -s sck -t 1 > "${WORK}/server.log" 2>&1 &
SPID=$!
trap 'kill ${SPID} 2> /dev/null' EXIT
sleep 1

cat > "${WORK}/workload.sh" <<EOF
#!/bin/bash
export XPN_CONF=${WORK}/xpn.conf XPN_LOCALITY=0 XPN_MQTT=0
head -c 64M /dev/urandom > ${WORK}/src.bin
sleep 0.6
${UTILS}/cp-local2xpn ${WORK}/src.bin /P1/big > /dev/null || exit 1
sleep 0.6
${UTILS}/cp-xpn2local /P1/big ${WORK}/back.bin > /dev/null || exit 1
cmp -s ${WORK}/src.bin ${WORK}/back.bin || exit 2
sleep 0.6
EOF
chmod +x "${WORK}/workload.sh"

"${MON}" -q -i 0.5 -n xpn_server -o "${WORK}/run.jsonl" -- "${WORK}/workload.sh"
RC=$?
if [ "${RC}" == "0" ]; then echo "[OK]   64 MiB copied to XPN and back"; else echo "[FAIL] workload exit code ${RC}"; RESULT=1; fi

python3 - "${WORK}/run.jsonl" <<'EOF' || RESULT=1
import json, sys

ok = True
def check(cond, msg):
    global ok
    print(("[OK]   " if cond else "[FAIL] ") + msg)
    ok = ok and cond

MiB64 = 64 * 2**20
tot, names, ops = {}, set(), {}
for line in open(sys.argv[1]):
    r = json.loads(line)
    if r["type"] != "sample" or "xpn" not in r:
        continue
    for p in r["xpn"]["procs"]:
        names.add((p["role"], p["name"], p.get("state")))
    for role in ("server", "client"):
        x = r["xpn"].get(role)
        if x:
            tot[role] = x["totals"]
            for o in x["ops"]:
                ops[(role, o["name"])] = ops.get((role, o["name"]), 0) + o["per_s"] * r["dt"]

check("server" in tot and "client" in tot, "server and client counters present")
s, c = tot.get("server", {}), tot.get("client", {})
check(s.get("write_bytes") == MiB64, "server: bytes written %s (expected %d)" % (s.get("write_bytes"), MiB64))
check(c.get("write_bytes") == MiB64, "client: bytes written %s (expected %d)" % (c.get("write_bytes"), MiB64))
check(c.get("read_bytes") == MiB64, "client: bytes read %s (expected %d)" % (c.get("read_bytes"), MiB64))
check(s.get("read_bytes", 0) >= MiB64, "server: bytes read %s (>= %d)" % (s.get("read_bytes"), MiB64))
check(s.get("write_ops") == 128, "server: 128 write operations of 512 KiB (%s)" % s.get("write_ops"))
check(s.get("read_ops") == c.get("read_ops"), "server and client: same read operations (%s, %s)" % (s.get("read_ops"), c.get("read_ops")))
check(round(ops.get(("client", "INIT"), 0)) == 2, "client: 2 INIT (one per cp)")
clients = {n for role, n, st in names if role == "client" and st == "exited"}
check(clients == {"cp-local2xpn", "cp-xpn2local"}, "short-lived clients seen: %s" % sorted(clients))
sys.exit(0 if ok else 1)
EOF

LEFT=$(ls "${XPN_STATS_DIR}" | grep -v "^xpn_stats.server.${SPID}$")
if [ -z "${LEFT}" ]; then echo "[OK]   client segments removed by the monitor"; else echo "[FAIL] segments left: ${LEFT}"; RESULT=1; fi

"${TERMINATE}" -s sck -h localhost > /dev/null 2>&1
for i in 1 2 3 4 5 6 7 8 9 10; do kill -0 ${SPID} 2> /dev/null || break; sleep 0.5; done
if kill -0 ${SPID} 2> /dev/null; then echo "[FAIL] xpn_server not terminated"; RESULT=1; fi
if [ -z "$(ls "${XPN_STATS_DIR}")" ]; then echo "[OK]   server segment removed at the end (no monitor running)"; else echo "[FAIL] segments left: $(ls "${XPN_STATS_DIR}")"; RESULT=1; fi

python3 "${VIEWER}" --summary "${WORK}/run.jsonl" > "${WORK}/summary.txt" && grep -q "I/O-bound\|compute-bound\|Mixed I/O\|mixed I/O" "${WORK}/summary.txt" \
  && echo "[OK]   --summary profile: $(grep -A1 'Profile:' "${WORK}/summary.txt" | tail -1 | sed 's/^ *\* *//' | cut -c1-60)" \
  || { echo "[FAIL] --summary profile"; RESULT=1; }

# ... 2) access patterns, reports and xpn_monitor -x ...........................

PATTERNS="${WORK}/xpn-stats-patterns"
mpicc -O2 -D_GNU_SOURCE -I"${XPN_DIR}/include" -I"${XPN_DIR}/include/base" -I"${XPN_DIR}/include/xpn_client" \
      -o "${PATTERNS}" "$(dirname "$0")/xpn-stats-patterns.c" -L"${XPN_DIR}/src/base" -L"${XPN_DIR}/src/xpn_client" -lxpn -ldl -lpthread \
  || { echo "[FAIL] xpn-stats-patterns.c not built"; exit 1; }

{
  echo "[partition]"; echo "partition_name = P1"; echo "replication_level = 0"; echo "bsize = 64k"
  for i in 0 1 2 3; do echo "server_url = sck_server://localhost${WORK}/d${i}"; done
} > "${WORK}/xpn4.conf"

XPN_STATS_REPORT="${WORK}/reports" "${SERVER}" -s sck -t 1 > "${WORK}/server4.log" 2>&1 &
SPID=$!
sleep 1
XPN_CONF="${WORK}/xpn4.conf" XPN_LOCALITY=0 XPN_MQTT=0 XPN_STATS_REPORT="${WORK}/reports" \
  "${MON}" -x -q -i 0.2 -o "${WORK}/run-x.jsonl" -- "${PATTERNS}"
RC=$?
if [ "${RC}" == "0" ]; then echo "[OK]   xpn-stats-patterns on 4 servers"; else echo "[FAIL] xpn-stats-patterns exit code ${RC}"; RESULT=1; fi
"${TERMINATE}" -s sck -h localhost > /dev/null 2>&1
for i in 1 2 3 4 5 6 7 8 9 10; do kill -0 ${SPID} 2> /dev/null || break; sleep 0.5; done

python3 - "${WORK}/reports" "${WORK}/run-x.jsonl" <<'EOF' || RESULT=1
import glob, json, sys

ok = True
def check(cond, msg):
    global ok
    print(("[OK]   " if cond else "[FAIL] ") + msg)
    ok = ok and cond

cli = [json.load(open(f)) for f in glob.glob(sys.argv[1] + "/xpn_stats.*.client.*.json")]
srv = [json.load(open(f)) for f in glob.glob(sys.argv[1] + "/xpn_stats.*.server.*.json")]
check(len(cli) == 1 and len(srv) == 1, "reports written: %d client, %d server" % (len(cli), len(srv)))
if not cli:
    sys.exit(1)
c = cli[0]
p = c["partitions"][0]
r, w, fs = p["read"], p["write"], c["files"]
check((p["name"], p["block_size"], p["nservers"]) == ("P1", 65536, 4), "partition P1, block 64 KiB, 4 servers")
check(r["requests"] == 32 and r["bytes"] == 32 * 4096, "reads: 32 requests of 4 KiB")
check(r["pattern"] == {"first": 2, "sequential": 0, "strided": 14, "forward": 1, "backward": 15},
      "read pattern: 2 first, 14 strided, 1 forward, 15 backward")
check(r["jump_bytes"] == 15 * 12288 + 15 * 20480, "read jumps: %d bytes" % r["jump_bytes"])
check(w["requests"] == 78 and w["pattern"]["first"] == 12 and w["pattern"]["sequential"] == 66, "writes: 78 requests, 12 first, 66 sequential")
check(w["aligned"] == 4 and w["partial"] == 74 and w["smaller_than_block"] == 74, "writes: 4 aligned, 74 partial")
check(w["blocks"] == 90 and w["servers"] == 90 and w["blocks_hist"][0] == 74 and w["servers_hist"][2] == 4,
      "writes: 90 blocks, 4 requests over 4 blocks and 4 servers")
check(fs["opens"] == 14 and fs["creates"] == 12 and fs["closes"] == 14 and fs["rdonly"] == 2, "files: 14 opens, 12 creates, 2 read only")
check(fs["size_at_close_hist"] == [10, 0, 4, 0, 0, 0, 0, 0], "file sizes at close: 10 <= 4K, 4 <= 1M")
check(fs["sessions_read"] == 2 and fs["sessions_write"] == 12, "sessions: 2 read, 12 write")
loads = [s[1] + s[3] for s in p["servers"]]
check(len(loads) == 4 and sum(loads) == r["bytes"] + w["bytes"] and min(loads) > 0.9 * max(loads),
      "load per server: %s (balanced, total = data)" % loads)

meta = sx = None
acc = {"read": 0, "write": 0}
for line in open(sys.argv[2]):
    rec = json.loads(line)
    if rec["type"] == "meta":
        meta = rec
    if rec["type"] == "sample":
        extra = set(rec) - {"type", "host", "ts", "t", "dt", "xpn"}
        if extra:
            sx = extra
        a = (rec.get("xpn") or {}).get("client", {}).get("access")
        if a:
            for k in acc:
                acc[k] += a[k]["requests"]
check(meta is not None and meta.get("mode") == "xpn" and meta.get("mem_total") == 0, "xpn_monitor -x: meta mode xpn, nothing from /proc")
check(sx is None, "xpn_monitor -x: samples only with xpn counters%s" % ("" if sx is None else " (found %s)" % sorted(sx)))
check(acc["read"] == 32 and acc["write"] == 78, "xpn_monitor -x: %d reads and %d writes in the time series" % (acc["read"], acc["write"]))
sys.exit(0 if ok else 1)
EOF

python3 "${REPORT}" "${WORK}/reports" --json "${WORK}/profile.json" --conf > "${WORK}/report.txt" \
  && python3 -c "import json,sys; d=json.load(open(sys.argv[1])); f=d['features']; sys.exit(0 if f['partitions'][0]['read']['strided_pct'] > 40 and d['profile'] and d['hints'] else 1)" "${WORK}/profile.json" \
  && grep -q "^bsize = " "${WORK}/report.txt" \
  && echo "[OK]   xpn_stats_report.py: profile, hints, --json and --conf" \
  || { echo "[FAIL] xpn_stats_report.py (see ${WORK}/report.txt)"; RESULT=1; }

echo ""
if [ "${RESULT}" == "0" ]; then echo "test-xpn-stats: PASSED"; rm -fr "${WORK}"; else echo "test-xpn-stats: FAILED (see ${WORK})"; fi
exit ${RESULT}
