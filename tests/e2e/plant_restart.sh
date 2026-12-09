#!/bin/bash
# Kill ballast-plant under live readers, then the recorder, and start each again (what SLM does on QNX).
# Passes if the recorder keeps counting, loses nothing beyond the outage, and the
# controller/gateway counters are not wiped.  Usage: tests/e2e/plant_restart.sh [port]
cd "$(dirname "$0")/../.."
PORT=${1:-8090}
bash host/run_native.sh "$PORT" 5 >/dev/null
sleep 5
st() { curl -s "localhost:$PORT/api/status" 2>/dev/null; }
get() { python3 -c "import re,sys; m=re.search(r'\"$1\":([0-9.e+]+)', sys.stdin.read()); print(m.group(1) if m else '')"; }
before=$(st)
s0=$(echo "$before" | get samples); t0=$(echo "$before" | get ctl_ticks)
kill "$(pgrep -f build/host/ballast-plant)"; sleep 2
BALLAST_EVENTS=/tmp/ballast/events build/host/ballast-plant >> /tmp/ballast/plant.log 2>&1 &
sleep 1; kill "$(pgrep -f build/host/ballast-rec)"; sleep 2
BALLAST_EVENTS=/tmp/ballast/events build/host/ballast-rec >> /tmp/ballast/rec.log 2>&1 &
sleep 5
after=$(st)
s1=$(echo "$after" | get samples); l1=$(echo "$after" | get lost); t1=$(echo "$after" | get ctl_ticks)
bash host/run_native.sh stop
echo "samples $s0 -> $s1, lost $l1, ctl_ticks $t0 -> $t1"
grep -hE "re-attached|resuming|moved back" /tmp/ballast/*.log
python3 - "$s0" "$s1" "$l1" "$t0" "$t1" <<'PY'
import sys
s0,s1,l1,t0,t1=(float(x or 0) for x in sys.argv[1:])
ok = s1 > s0 > 0 and l1 < 1e6 and t1 > t0 > 0
print("PLANT RESTART", "PASS" if ok else "FAIL"); sys.exit(0 if ok else 1)
PY
