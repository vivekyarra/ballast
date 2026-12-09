#!/bin/bash
# On the QNX target: kill ballast-plant (the shared-memory owner) and let SLM restart it.
# Passes if the recorder keeps counting with no lost samples and the controller keeps ticking.
q() { ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -p 2222 root@localhost "$@"; }
val() { q cat /dev/ballast/status | awk -v k="$1" -v f="${2:-2}" '$1==k {print $f; exit}'; }
s0=$(val samples); l0=$(val samples 4); t0=$(val ctl_ticks); p0=$(q pidin -p ballast-plant -f a | tail -1)
q slay -f ballast-plant
sleep 8
s1=$(val samples); l1=$(val samples 4); t1=$(val ctl_ticks); p1=$(q pidin -p ballast-plant -f a | tail -1)
echo "plant pid $p0 -> $p1; samples $s0 -> $s1; lost $l0 -> $l1; ctl_ticks $t0 -> $t1"
q 'tail -3 /tmp/ballast-plant.log; grep -h "moved back" /tmp/ballast-rec.log | tail -1'
[ -n "$p1" ] && [ "$p1" != "$p0" ] && [ "${s1:-0}" -gt "${s0:-0}" ] && [ "$l1" = "$l0" ] && [ "${t1:-0}" -gt "${t0:-0}" ] \
  && echo "QNX PLANT RESTART PASS" || { echo "QNX PLANT RESTART FAIL"; exit 1; }
