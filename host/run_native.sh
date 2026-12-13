#!/bin/bash
# Run the four Ballast processes natively (Linux/WSL) for development.
#   host/run_native.sh [port] [virtual_racks]      stop with: host/run_native.sh stop
cd "$(dirname "$0")/.."
BIN=build/host
if [ "$1" = "stop" ]; then pkill -f "$BIN/ballast-" ; exit 0; fi
PORT=${1:-8080}; SIMS=${2:-5}
pkill -f "$BIN/ballast-" 2>/dev/null; sleep 0.5
export BALLAST_EVENTS=/tmp/ballast/events
rm -rf /tmp/ballast; mkdir -p /tmp/ballast
rm -f /dev/shm/ballast                        # fresh run: the plant re-attaches to a valid old segment otherwise
"$BIN/ballast-plant" > /tmp/ballast/plant.log 2>&1 &
sleep 0.5
"$BIN/ballast-rec"   > /tmp/ballast/rec.log 2>&1 &
"$BIN/ballast-ctl"   > /tmp/ballast/ctl.log 2>&1 &
"$BIN/ballast-ops" -p "$PORT" -w web -s "$SIMS" > /tmp/ballast/ops.log 2>&1 &
sleep 1
echo "Ballast running natively: http://localhost:$PORT/  (logs in /tmp/ballast)"
