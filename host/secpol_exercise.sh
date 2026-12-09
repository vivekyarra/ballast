#!/bin/bash
# Exercise every Ballast feature on a QNX image built with BALLAST_SECPOL=open, so that
# secpolgenerate records what each security type needs, then fetch the generated policy.
#
#   BALLAST_SECPOL=open bash host/build_image.sh run      (in one terminal)
#   bash host/secpol_exercise.sh [out-file]               (in another, once QNX is up)
#
# The output is a starting point, not a policy to apply blindly: review it (see
# target/qnx/ballast.secpol for the reviewed policy and what was removed, and why).
cd "$(dirname "$0")/.."
OUT="${1:-build/secpol-generated.txt}"
q() { ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -p 2222 root@localhost "$@"; }
mkdir -p "$(dirname "$OUT")"
set -x
bash host/commission_qnx.sh
bash host/qnx_features.sh
bash host/qnx_checks.sh
bash host/qnx_plant_restart.sh
timeout 60 python3 tests/pmu/pmu_client.py --host 127.0.0.1 --port 4712 --frames 90
python3 tests/e2e/replay.py 127.0.0.1 8080 --max-s=60
for u in wall.html console.html rack.html api/status events/index.json commissioning.json replay.json \
         grid-events/gb-2019-08-09.csv; do curl -s -o /dev/null -w "$u %{http_code}\n" "localhost:8080/$u"; done
q 'cat /dev/ballast/status; cat /dev/ballast/racks; cat /dev/ballast/events | head -3; cat /dev/ballast/commission | head -c 200'
set +x
q 'cat /dev/secpolgenerate/policy' > "$OUT"
q 'cat /dev/secpolgenerate/errors' > "$OUT.errors"
echo "generated policy: $OUT ($(wc -l < "$OUT") lines); errors: $OUT.errors"
