#!/bin/bash
# Control-loop on-time ratio over a window (skipped ticks count as missed):  bash host/ontime.sh [seconds]
q() { ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -p 2222 root@localhost "$@"; }
a=$(q cat /dev/ballast/status | awk '/^ctl_ticks/{print $2, $4}')
sleep "${1:-20}"
b=$(q cat /dev/ballast/status | awk '/^ctl_ticks/{print $2, $4}')
python3 -c "
t0,m0=map(int,'$a'.split()); t1,m1=map(int,'$b'.split())
dt=t1-t0; dm=m1-m0
print(f'ticks {dt}, missed {dm}, on time {100*(1-dm/dt):.1f}%' if dt else 'no ticks')"
