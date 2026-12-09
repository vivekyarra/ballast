#!/bin/bash
# Start a commissioning run on the QNX target through the resource manager and print the
# certificate when it is done:   bash host/commission_qnx.sh
q() { ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -p 2222 root@localhost "$@"; }
before=$(q cat /dev/ballast/commission | head -c 200)
q 'echo start > /dev/ballast/commission' || exit 1
echo "commissioning started on QNX (about 100 s)..."
for i in $(seq 1 60); do
  sleep 5
  now=$(q cat /dev/ballast/commission)
  if [ "${now:0:200}" != "$before" ] && echo "$now" | grep -q '"status":"done"'; then
    echo "$now" | python3 -c '
import json, sys
m = json.loads(sys.stdin.read())
print("COMMISSIONING", m["verdict"])
for r in m["results"]:
    print("  %s  %s  %s: %s  (limit %s)" % (r["id"], "PASS" if r["pass"] else "FAIL", r["name"], r["measured"], r["limit"]))
print("  evidence:", ", ".join(m.get("evidence", [])))'
    exit 0
  fi
done
echo "timed out"; exit 1
