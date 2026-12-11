#!/bin/bash
#set -x

#
#  Directory API test through xpn_proxy_server.
#
#  Usage: ./test-dir-ops-proxy.sh [<base dir>]
#  It starts xpn_server (sck) and xpn_proxy_server (linked with libxpn), builds dir-ops.c
#  against libxpn_proxy_client.a and runs it (XPN_SESSION_DIR=0/1 in the proxy):
#      dir-ops  --[xpn_* proxy client]-->  xpn_proxy_server  --[libxpn]-->  xpn_server
#  Then it runs dir-ops-posix.c (mkdir, opendir, readdir, readdir64, rewinddir, closedir, rmdir) through
#  xpn_bypass_proxy.so (POSIX API -> proxy) and, to compare, through xpn_bypass.so (POSIX API -> xpn_server).
#

XPN_DIR="$(cd "$(dirname "$0")/../../.." && pwd)"
BASE_DIR="${1:-/tmp/xpn-dir-ops-proxy}"
PORT="${XPN_SCK_PORT:-3457}"
PROXY_PORT="${XPN_PROXY_PORT:-5557}"

rm -fr   "${BASE_DIR}"
mkdir -p "${BASE_DIR}/data"

cat > "${BASE_DIR}/xpn.conf" <<EOF
[partition]
partition_name = P1
replication_level = 0
bsize = 512k
server_url = sck_server://$(hostname)${BASE_DIR}/data
EOF

# build dir-ops with the proxy client library
mpicc -O2 -D_LARGEFILE_SOURCE -D_LARGEFILE64_SOURCE -D_GNU_SOURCE -DHAVE_64BITS -D_REENTRANT -DHAVE_CONFIG_H \
      -I"${XPN_DIR}/include" -I"${XPN_DIR}/include/base" -I"${XPN_DIR}/include/xpn_client" \
      -o "${BASE_DIR}/dir-ops-proxy" "${XPN_DIR}/test/integrity/xpn/dir-ops.c" \
      "${XPN_DIR}/src/xpn_proxy/libxpn_proxy_client.a" -L"${XPN_DIR}/src/base" -lbase -lpthread -ldl
if [ $? -ne 0 ]; then
    echo "[FAIL] dir-ops.c does not build/link with libxpn_proxy_client.a"
    exit 1
fi
gcc -O2 -Wall -o "${BASE_DIR}/dir-ops-posix" "${XPN_DIR}/test/integrity/xpn/dir-ops-posix.c" || exit 1

wait_port()
{
    for i in $(seq 1 50); do
        ss -ltn 2> /dev/null | grep -q ":$1 " && return 0
        sleep 0.1
    done
    return 1
}

export XPN_CONF="${BASE_DIR}/xpn.conf"
export XPN_MQTT=0
export XPN_LOCALITY=0
export XPN_STATS_DIR=none
export XPN_SCK_PORT="${PORT}"

# start server
"${XPN_DIR}/src/xpn_server/xpn_server" -s sck -t 1 > "${BASE_DIR}/server.log" 2>&1 &
SERVER_PID=$!
PROXY_PID=""
trap 'kill ${PROXY_PID} ${SERVER_PID} 2> /dev/null; wait 2> /dev/null' EXIT

if ! wait_port "${PORT}" || ! kill -0 ${SERVER_PID} 2> /dev/null; then
    echo "[FAIL] xpn_server did not start (is port ${PORT} in use?):"
    cat "${BASE_DIR}/server.log"
    exit 1
fi

start_proxy()
{
    XPN_PROXY_PORT="${PROXY_PORT}" XPN_PROXY_IPV=4 XPN_SESSION_DIR=$1 \
        "${XPN_DIR}/src/xpn_proxy/xpn_proxy_server" > "${BASE_DIR}/proxy.$1.log" 2>&1 &
    PROXY_PID=$!
    if ! wait_port "${PROXY_PORT}" || ! kill -0 ${PROXY_PID} 2> /dev/null; then
        echo "[FAIL] xpn_proxy_server did not start (is port ${PROXY_PORT} in use?):"
        cat "${BASE_DIR}/proxy.$1.log"
        exit 1
    fi
}

stop_proxy()
{
    kill ${PROXY_PID} 2> /dev/null
    wait ${PROXY_PID} 2> /dev/null
    PROXY_PID=""
}

# run tests
RESULT=0
for SESSION in 0 1; do
    echo ""
    echo "=== xpn_proxy_server XPN_SESSION_DIR=${SESSION} ==="
    start_proxy ${SESSION}
    # (the directories are kept open by xpn_server, so the fd checks look at it; XPN_SESSION_DIR
    #  is used by the proxy, dir-ops only reads it to know what to expect)
    XPN_PROXY_ADDR="127.0.0.1:${PROXY_PORT}" XPN_SERVER_PID=${SERVER_PID} XPN_SESSION_DIR=${SESSION} \
        "${BASE_DIR}/dir-ops-proxy" /P1 "${BASE_DIR}/data" || RESULT=1

    echo ""
    echo "=== POSIX API + xpn_bypass_proxy.so, xpn_proxy_server XPN_SESSION_DIR=${SESSION} ==="
    XPN_PROXY_ADDR="127.0.0.1:${PROXY_PORT}" LD_PRELOAD="${XPN_DIR}/src/bypass/xpn_bypass_proxy.so" \
        "${BASE_DIR}/dir-ops-posix" /tmp/expand/P1/posix "${BASE_DIR}/data/posix" || RESULT=1
    stop_proxy

    echo ""
    echo "=== POSIX API + xpn_bypass.so (no proxy), XPN_SESSION_DIR=${SESSION} ==="
    XPN_SESSION_DIR=${SESSION} LD_PRELOAD="${XPN_DIR}/src/bypass/xpn_bypass.so" \
        "${BASE_DIR}/dir-ops-posix" /tmp/expand/P1/posix "${BASE_DIR}/data/posix" || RESULT=1
done

# nothing must be left behind in the server
LEFT=$(find "${BASE_DIR}/data" -mindepth 1 | wc -l)
if [ "${LEFT}" != "0" ]; then
    echo "[FAIL] ${LEFT} entries left in ${BASE_DIR}/data"
    RESULT=1
fi

"${XPN_DIR}/src/xpn_server/xpn_terminate_server" -s sck -h localhost > /dev/null 2>&1
wait ${SERVER_PID} 2> /dev/null

echo ""
if [ "${RESULT}" == "0" ]; then echo "test-dir-ops-proxy: PASSED"; else echo "test-dir-ops-proxy: FAILED"; fi
exit ${RESULT}
