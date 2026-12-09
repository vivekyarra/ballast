#!/bin/bash
# On-target isolation checks against the running QNX VM (ssh -p 2222 root@localhost).
#  1. stress: flood ballast-ops' CPU budget for 20 s; recorder must lose 0 samples and the
#     controller's on-time ratio must not degrade; ops' escalation attempt must be refused
#  2. kill: slay ballast-ops; it must come back (respawn) while recording continues
#  3. access: a non-root process must not be able to write /dev/ballast/mode
set -u
q() { ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -p 2222 root@localhost "$@"; }
field() { echo "$1" | awk -v k="$2" '$1==k {print $2; exit}'; }
ws() { python3 - "$@" <<'EOF'
import base64, json, os, socket, struct, sys
s = socket.create_connection(("127.0.0.1", 8080), timeout=5)
k = base64.b64encode(os.urandom(16)).decode()
s.sendall(f"GET /ws/ui HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: {k}\r\nSec-WebSocket-Version: 13\r\n\r\n".encode())
s.recv(4096)
d = sys.argv[1].encode(); m = os.urandom(4)
s.sendall(bytes([0x81, 0x80 | len(d)]) + m + bytes(b ^ m[i % 4] for i, b in enumerate(d)))
EOF
}
snap() { q cat /dev/ballast/status; }
ontime() {  # on-time ratio between two snapshots
  python3 -c "t0,m0,t1,m1=map(float,'$1 $2 $3 $4'.split()); d=t1-t0; print(f'{100*(1-(m1-m0)/d):.2f}' if d>0 else 'n/a')"
}

echo "== baseline 20 s"
a=$(snap); sleep 20; b=$(snap)
echo "   control on time: $(ontime $(field "$a" ctl_ticks) $(field "$a" ctl_ticks | sed 's/.*//')0 0 0)" >/dev/null
t0=$(echo "$a" | awk '/^ctl_ticks/{print $2}'); m0=$(echo "$a" | awk '/^ctl_ticks/{print $4}')
t1=$(echo "$b" | awk '/^ctl_ticks/{print $2}'); m1=$(echo "$b" | awk '/^ctl_ticks/{print $4}')
l0=$(echo "$a" | awk '/^samples/{print $4}'); l1=$(echo "$b" | awk '/^samples/{print $4}')
echo "   control ticks on time: $(ontime $t0 $m0 $t1 $m1)%   samples lost: $((l1-l0))"

echo "== stress ballast-ops for 20 s (sporadic budget + dropped priority ability)"
ws '{"t":"stress","on":true}'
a=$b; sleep 20; b=$(snap)
t0=$(echo "$a" | awk '/^ctl_ticks/{print $2}'); m0=$(echo "$a" | awk '/^ctl_ticks/{print $4}')
t1=$(echo "$b" | awk '/^ctl_ticks/{print $2}'); m1=$(echo "$b" | awk '/^ctl_ticks/{print $4}')
l0=$(echo "$a" | awk '/^samples/{print $4}'); l1=$(echo "$b" | awk '/^samples/{print $4}')
echo "   control ticks on time: $(ontime $t0 $m0 $t1 $m1)%   samples lost: $((l1-l0))"
echo "   escalation attempt: $(curl -s -m 5 localhost:8080/api/status | python3 -c 'import json,sys; print(json.load(sys.stdin).get("escalation"))')"
q "grep -h escalation /tmp/ballast-ops.log /tmp/ballast/ops.log 2>/dev/null | tail -1"
ws '{"t":"stress","on":false}'

echo "== kill ballast-ops"
s0=$(snap | awk '/^samples/{print $2}')
q "slay ballast-ops"; sleep 4
s1=$(snap | awk '/^samples/{print $2}')
echo "   samples kept advancing: $s0 -> $s1"
echo "   gateway back: $(curl -s -m 5 -o /dev/null -w '%{http_code}' localhost:8080/api/status)"
q "grep -h -i \"ballast-ops\" /tmp/ballast/respawn.log 2>/dev/null | tail -2; slog2info 2>/dev/null | grep -i \"ballast-ops\" | tail -2"

echo "== non-root write to /dev/ballast/mode"
q "ls -l /dev/ballast/mode; on -u 99:99 sh -c 'echo ACTIVE > /dev/ballast/mode' 2>&1 && echo WRITE-ALLOWED || echo refused-as-expected"
q "echo BYPASS > /dev/ballast/mode && cat /dev/ballast/mode"
