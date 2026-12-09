#!/bin/sh
# ballast-start.sh - start Ballast on a QNX 8.0 target.
#   ballast-start.sh [port] [simulated_racks]
# Critical processes (plant, rec, ctl) start once. The best-effort processes
# (ops gateway, dev resource manager) are restarted automatically if they exit or are
# killed - the demo kills ballast-ops while recording continues.
PORT=${1:-8080}
SIMS=${2:-5}
BIN=${BALLAST_BIN:-/opt/ballast/bin}
WEB=${BALLAST_WEB:-/opt/ballast/web}
export BALLAST_EVENTS=${BALLAST_EVENTS:-/data/ballast/events}
LOG=${BALLAST_LOG:-/tmp/ballast}
mkdir -p "$BALLAST_EVENTS" "$LOG"

respawn() {   # respawn <name> <cmd...>
    name=$1; shift
    (
        while true; do
            "$@" >>"$LOG/$name.log" 2>&1
            echo "$(date) $name exited ($?), restarting in 1 s" >>"$LOG/respawn.log"
            sleep 1
        done
    ) &
}

"$BIN/ballast-plant" >"$LOG/plant.log" 2>&1 &
sleep 1
"$BIN/ballast-rec"   >"$LOG/rec.log"   2>&1 &
"$BIN/ballast-ctl"   >"$LOG/ctl.log"   2>&1 &
respawn ops "$BIN/ballast-ops" -p "$PORT" -w "$WEB" -s "$SIMS"
respawn dev "$BIN/ballast-dev"
sleep 1
echo "Ballast started: http://<this-target>:$PORT/   status: cat /dev/ballast/status"
