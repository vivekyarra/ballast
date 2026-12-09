#!/bin/bash
# Exercise the QNX-specific control plane on the target:
#  1. a mode change via the resource manager travels over MsgSend to ballast-ctl
#     (status shows the inherited priority it was handled at)
#  2. slay ballast-ops: the controller receives a disconnect pulse at once, and SLM restarts
#     the gateway while recording continues
q() { ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -p 2222 root@localhost "$@"; }
echo "== supervisor"
q 'pidin -F "%a %N" | grep ballast'
echo "== control plane before"
q 'grep control_plane /dev/ballast/status'
echo "== echo ACTIVE > /dev/ballast/mode  (resource manager -> MsgSend -> ballast-ctl)"
q 'echo ACTIVE > /dev/ballast/mode; sleep 1; cat /dev/ballast/mode; grep control_plane /dev/ballast/status'
echo "== slay ballast-ops"
s0=$(q cat /dev/ballast/status | awk '/^samples/{print $2}')
q 'slay ballast-ops'; sleep 3
s1=$(q cat /dev/ballast/status | awk '/^samples/{print $2}')
q 'grep control_plane /dev/ballast/status; grep -h "disconnect" /tmp/ballast-ctl.log | tail -2; pidin -F "%a %N" | grep ballast-ops'
echo "   samples kept advancing: $s0 -> $s1"
echo "   gateway HTTP: $(curl -s -m 5 -o /dev/null -w '%{http_code}' localhost:8080/api/status)"
q 'echo BYPASS > /dev/ballast/mode; cat /dev/ballast/mode'
