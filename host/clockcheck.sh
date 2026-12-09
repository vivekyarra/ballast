#!/bin/bash
# Compare the QNX guest's clock rate with the host's, using Ballast's sample counter
# (4800 samples per guest second) and the guest's own date.
q() { ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -p 2222 root@localhost "$@"; }
s0=$(q cat /dev/ballast/status | awk '/^samples/{print $2}'); g0=$(q date +%s); h0=$(date +%s.%N)
sleep "${1:-20}"
s1=$(q cat /dev/ballast/status | awk '/^samples/{print $2}'); g1=$(q date +%s); h1=$(date +%s.%N)
python3 - "$s0" "$s1" "$g0" "$g1" "$h0" "$h1" <<'EOF'
import sys
s0, s1, g0, g1, h0, h1 = map(float, sys.argv[1:])
host = h1 - h0
print(f"host elapsed        {host:6.1f} s")
print(f"guest date elapsed  {g1 - g0:6.1f} s   ratio {(g1 - g0) / host:.2f}")
print(f"plant samples/4800  {(s1 - s0) / 4800:6.1f} s   ratio {(s1 - s0) / 4800 / host:.2f}")
EOF
q pidin info | head -4
