#!/bin/bash
#set -x

#
#  Integrity test of the directory API against a local sck_server (no MQTT).
#
#  Usage: ./test-dir-ops.sh [<base dir>]
#  It starts xpn_server, runs ./dir-ops with XPN_LOCALITY=0/1 (sck_server / local access)
#  and XPN_SESSION_DIR=0/1, and stops the server.
#

XPN_DIR="$(cd "$(dirname "$0")/../../.." && pwd)"
BASE_DIR="${1:-/tmp/xpn-dir-ops}"
PORT="${XPN_SCK_PORT:-3456}"

rm -fr   "${BASE_DIR}"
mkdir -p "${BASE_DIR}/data"

cat > "${BASE_DIR}/xpn.conf" <<EOF
[partition]
partition_name = P1
replication_level = 0
bsize = 512k
server_url = sck_server://$(hostname)${BASE_DIR}/data
EOF

# start server
export XPN_SCK_PORT="${PORT}"
"${XPN_DIR}/src/xpn_server/xpn_server" -s sck -t 1 > "${BASE_DIR}/server.log" 2>&1 &
SERVER_PID=$!
trap 'kill ${SERVER_PID} 2> /dev/null; wait ${SERVER_PID} 2> /dev/null' EXIT

for i in $(seq 1 50); do
    ss -ltn 2> /dev/null | grep -q ":${PORT} " && break
    sleep 0.1
done
sleep 0.2
if ! kill -0 ${SERVER_PID} 2> /dev/null; then
    echo "[FAIL] xpn_server did not start (is port ${PORT} in use?):"
    cat "${BASE_DIR}/server.log"
    exit 1
fi

# run tests
export XPN_CONF="${BASE_DIR}/xpn.conf"
export XPN_MQTT=0

RESULT=0
for LOCALITY in 0 1; do
    for SESSION in 0 1; do
        echo ""
        echo "=== XPN_LOCALITY=${LOCALITY} XPN_SESSION_DIR=${SESSION} ==="
        XPN_LOCALITY=${LOCALITY} XPN_SESSION_DIR=${SESSION} XPN_SERVER_PID=${SERVER_PID} \
            "$(dirname "$0")/dir-ops" /P1 "${BASE_DIR}/data" || RESULT=1
    done
done

# nothing must be left behind in the server
LEFT=$(find "${BASE_DIR}/data" -mindepth 1 | wc -l)
if [ "${LEFT}" != "0" ]; then
    echo "[FAIL] ${LEFT} entries left in ${BASE_DIR}/data"
    RESULT=1
fi

echo ""
if [ "${RESULT}" == "0" ]; then echo "test-dir-ops: PASSED"; else echo "test-dir-ops: FAILED"; fi
exit ${RESULT}
