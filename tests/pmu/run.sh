#!/bin/bash
# End-to-end test of ballast-pmu against the native plant. Needs: make (host build), python3.
#   bash tests/pmu/run.sh
cd "$(dirname "$0")/../.."
BIN=build/host
PIDS=()
cleanup() {
    for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
    bash host/run_native.sh stop >/dev/null 2>&1
}
trap cleanup EXIT
[ -x "$BIN/ballast-pmu" ] || { echo "build first: make"; exit 2; }

bash host/run_native.sh 8080 5 >/dev/null || exit 2
sleep 2
"$BIN/ballast-pmu" -p 14712              > /tmp/ballast/pmu.log  2>&1 & PIDS+=($!)
"$BIN/ballast-pmu" -a -p 14713 -i 7 -r 60 > /tmp/ballast/pmu2.log 2>&1 & PIDS+=($!)
sleep 1
rc=0

echo "== A: command-driven (id 1, 30 fps, port 14712), with 3 stalled clients ============"
python3 - <<'PY' &
# three clients that turn transmission on and never read: must not disturb anyone else
import socket, struct, sys, time
sys.path.insert(0, "tests/pmu")
from pmu_client import cmd_frame
socks = []
for _ in range(3):
    s = socket.create_connection(("127.0.0.1", 14712)); s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
    s.sendall(cmd_frame(1, 0x0002)); socks.append(s)
time.sleep(12)
PY
STALL=$!; PIDS+=($STALL)
sleep 1
python3 tests/pmu/pmu_client.py --port 14712 --id 1 --rate 30 --frames 90 || rc=1

echo "== B: auto-start (-a), id 7, 60 fps, port 14713 ======================================"
python3 tests/pmu/pmu_client.py --port 14713 --id 7 --rate 60 --frames 240 --auto || rc=1

kill $STALL 2>/dev/null
echo "== C: server survived ==============================================================="
for p in "${PIDS[@]:0:2}"; do kill -0 "$p" 2>/dev/null || { echo "FAIL: ballast-pmu died"; rc=1; }; done
grep -h "stalled\|dropped" /tmp/ballast/pmu.log | tail -2
[ $rc = 0 ] && echo "PMU TESTS PASSED" || echo "PMU TESTS FAILED"
exit $rc
