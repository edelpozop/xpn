#!/bin/bash
#set -x

#
#  Copyright 2020-2026 The Expand Team.
#
#  This file is part of Expand.
#
#  Expand is free software: you can redistribute it and/or modify
#  it under the terms of the GNU Lesser General Public License as published by
#  the Free Software Foundation, either version 3 of the License, or
#  (at your option) any later version.
#
#  Expand is distributed in the hope that it will be useful,
#  but WITHOUT ANY WARRANTY; without even the implied warranty of
#  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#  GNU Lesser General Public License for more details.
#
#  You should have received a copy of the GNU Lesser General Public License
#  along with Expand.  If not, see <http://www.gnu.org/licenses/>.
#

#
#  Starts / stops one xpn_monitor per node.
#
#  ./xpn_monitor.sh start -f <hostfile> -o <output dir> [-u <viewer>:<port>] [-i <sec>] [-m ssh|srun|mpiexec] [-- <xpn_monitor options>]
#  ./xpn_monitor.sh stop  -f <hostfile> [-m ssh|srun|mpiexec]
#
#  Example (the viewer runs in 'login01'):
#     login01$ xpn_monitor_viewer.py --udp 9999 --save $HOME/run1 &
#     login01$ ./xpn_monitor.sh start -f hosts -o /tmp/ -u login01:9999 -- -n xpn_server -d /tmp/xpn
#     login01$ <run the application>
#     login01$ ./xpn_monitor.sh stop -f hosts
#

BASE_DIR=$(dirname "$(readlink -f "$0")")
MONITOR=""
for m in "${BASE_DIR}/../../src/xpn_monitor/xpn_monitor" "${BASE_DIR}/../../bin/xpn_monitor" "$(command -v xpn_monitor)"; do
  if [[ -x "$m" ]]; then MONITOR=$(readlink -f "$m"); break; fi
done

ACTION=$1
shift
HOSTFILE=""
OUTPUT="."
UDP=""
INTERVAL="1"
LAUNCHER=""
EXTRA=()

while [[ $# -gt 0 ]]; do
  case "$1" in
    -f) HOSTFILE=$2;  shift 2 ;;
    -o) OUTPUT=$2;    shift 2 ;;
    -u) UDP=$2;       shift 2 ;;
    -i) INTERVAL=$2;  shift 2 ;;
    -m) LAUNCHER=$2;  shift 2 ;;
    -x) MONITOR=$2;   shift 2 ;;
    --) shift; EXTRA=("$@"); break ;;
    *)  echo " ERROR: unknown option '$1'"; exit 1 ;;
  esac
done

usage() {
  echo "Usage: $0 start -f <hostfile> -o <output dir> [-u <viewer>:<port>] [-i <sec>] [-m ssh|srun|mpiexec] [-x <xpn_monitor binary>] [-- <xpn_monitor options>]"
  echo "       $0 stop  -f <hostfile> [-m ssh|srun|mpiexec]"
  exit 1
}

if [[ "${ACTION}" != "start" && "${ACTION}" != "stop" ]]; then usage; fi
if [[ ! -f "${HOSTFILE}" ]]; then echo " ERROR: HOSTFILE '${HOSTFILE}' does not exist"; usage; fi
if [[ -z "${MONITOR}" ]]; then echo " ERROR: xpn_monitor binary not found (use -x)"; exit 1; fi

if [[ -z "${LAUNCHER}" ]]; then
  if command -v srun &> /dev/null && [[ -n "${SLURM_JOB_ID}" ]]; then LAUNCHER=srun; else LAUNCHER=ssh; fi
fi

# hosts (first word of every non-empty, non-comment line)
mapfile -t HOSTS < <(grep -v '^\s*#' "${HOSTFILE}" | awk 'NF {print $1}' | sort -u)
NODE_NUM=${#HOSTS[@]}

PIDFILE="/tmp/xpn_monitor.${USER}.pid"
LOCAL_PIDFILE="${HOME}/.xpn_monitor.${LAUNCHER}.pid"

ARGS=(-q -i "${INTERVAL}" -o "${OUTPUT}")
if [[ -n "${UDP}" ]]; then ARGS+=(-u "${UDP}"); fi
ARGS+=("${EXTRA[@]}")

case "${ACTION}:${LAUNCHER}" in

  start:ssh)
    for h in "${HOSTS[@]}"; do
      # shellcheck disable=SC2029
      ssh -o BatchMode=yes "$h" "mkdir -p '${OUTPUT}' 2>/dev/null; nohup '${MONITOR}' $(printf "'%s' " "${ARGS[@]}") > /dev/null 2>&1 < /dev/null & echo \$! > '${PIDFILE}'" \
        && echo " * xpn_monitor started in $h" \
        || echo " ERROR: xpn_monitor not started in $h"
    done
    ;;

  stop:ssh)
    for h in "${HOSTS[@]}"; do
      ssh -o BatchMode=yes "$h" "[ -f '${PIDFILE}' ] && kill \$(cat '${PIDFILE}') && rm -f '${PIDFILE}'" \
        && echo " * xpn_monitor stopped in $h" \
        || echo " ERROR: no xpn_monitor running in $h"
    done
    ;;

  start:srun)
    mkdir -p "${OUTPUT}" 2> /dev/null
    srun -n "${NODE_NUM}" -N "${NODE_NUM}" --ntasks-per-node=1 --overlap --mpi=none -w "$(IFS=,; echo "${HOSTS[*]}")" \
         "${MONITOR}" "${ARGS[@]}" > /dev/null 2>&1 &
    echo $! > "${LOCAL_PIDFILE}"
    echo " * xpn_monitor started in ${NODE_NUM} nodes (srun pid $!)"
    ;;

  start:mpiexec)
    mkdir -p "${OUTPUT}" 2> /dev/null
    mpiexec -np "${NODE_NUM}" -hostfile "${HOSTFILE}" -npernode 1 \
            "${MONITOR}" "${ARGS[@]}" > /dev/null 2>&1 &
    echo $! > "${LOCAL_PIDFILE}"
    echo " * xpn_monitor started in ${NODE_NUM} nodes (mpiexec pid $!)"
    ;;

  stop:srun|stop:mpiexec)
    # SIGTERM to the launcher is forwarded to every xpn_monitor, which writes its 'end' record
    if [[ -f "${LOCAL_PIDFILE}" ]] && kill -TERM "$(cat "${LOCAL_PIDFILE}")" 2> /dev/null; then
      rm -f "${LOCAL_PIDFILE}"
      echo " * xpn_monitor stopped"
    else
      echo " ERROR: no ${LAUNCHER} of xpn_monitor running"
    fi
    ;;

  *)
    echo " ERROR: unknown launcher '${LAUNCHER}' (ssh, srun or mpiexec)"
    exit 1
    ;;
esac
