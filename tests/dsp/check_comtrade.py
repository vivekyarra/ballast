#!/usr/bin/env python3
"""Independent COMTRADE (C37.111-2013, ASCII) checker. Stdlib only.

usage: check_comtrade.py PREFIX [--expect-test-signal]

Parses PREFIX.cfg / PREFIX.dat without sharing any code with the C writer and
verifies structure, sample counts, timestamps, and (with --expect-test-signal)
that the data reconstruct the known signals written by test_comtrade.c.
"""
import math
import re
import sys


def fail(msg):
    print("FAIL: check_comtrade.py: " + msg)
    sys.exit(1)


def need(cond, msg):
    if not cond:
        fail(msg)


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    flags = [a for a in sys.argv[1:] if a.startswith("--")]
    if len(args) != 1:
        fail("usage: check_comtrade.py PREFIX [--expect-test-signal]")
    prefix = args[0]
    with open(prefix + ".cfg", "r", newline="") as f:
        raw = f.read()
    need("\r" not in raw, "cfg must use LF line ends here")
    L = raw.split("\n")
    need(L[-1] == "", "cfg must end with newline")
    L = L[:-1]

    h = L[0].split(",")
    need(len(h) == 3 and h[2] == "2013", "line 1 must be station,id,2013")
    m = re.fullmatch(r"(\d+),(\d+)A,(\d+)D", L[1])
    need(m, "line 2 must be TT,##A,##D")
    tt, na, nd = map(int, m.groups())
    need(tt == na + nd, "TT != A + D")
    pos = 2
    chans = []
    for i in range(na):
        t = L[pos].split(",")
        need(len(t) == 13, "analog line needs 13 fields: " + L[pos])
        need(int(t[0]) == i + 1, "analog index")
        chans.append(dict(name=t[1], unit=t[4], a=float(t[5]), b=float(t[6]),
                          mn=int(t[8]), mx=int(t[9])))
        pos += 1
    for i in range(nd):
        t = L[pos].split(",")
        need(len(t) == 5 and int(t[0]) == i + 1 and t[4] in ("0", "1"), "digital line: " + L[pos])
        pos += 1
    float(L[pos]); pos += 1  # line frequency
    nrates = int(L[pos]); pos += 1
    need(nrates >= 1, "nrates")
    rates = []
    for _ in range(nrates):
        s, e = L[pos].split(",")
        rates.append((float(s), int(e))); pos += 1
    tsre = r"\d\d/\d\d/\d{4},\d\d:\d\d:\d\d\.\d{6}"
    need(re.fullmatch(tsre, L[pos]), "start time format"); pos += 1
    need(re.fullmatch(tsre, L[pos]), "trigger time format"); pos += 1
    need(L[pos] == "ASCII", "file type"); pos += 1
    need(float(L[pos]) == 1.0, "timemult"); pos += 1
    need(re.fullmatch(r"[^,]+,[^,]+", L[pos]), "time_code,local_code"); pos += 1
    need(re.fullmatch(r"[^,]+,[^,]+", L[pos]), "tmq_code,leapsec"); pos += 1
    need(pos == len(L), "unexpected extra cfg lines")
    fs = rates[0][0]
    total = rates[-1][1]

    rows = []
    with open(prefix + ".dat", "r", newline="") as f:
        for line in f.read().split("\n"):
            if line == "":
                continue
            t = line.split(",")
            need(len(t) == 2 + na + nd, "dat field count: " + line)
            vals = [int(x) for x in t]  # all fields must be integers
            rows.append(vals)
    need(len(rows) == total, "endsamp %d != dat rows %d" % (total, len(rows)))
    last_ts = -1
    for i, r in enumerate(rows):
        need(r[0] == i + 1, "sample numbers must be sequential from 1")
        need(r[1] > last_ts or i == 0, "timestamps must increase")
        last_ts = r[1]
        for k, c in enumerate(chans):
            need(c["mn"] <= r[2 + k] <= c["mx"], "analog value out of min/max")
        for k in range(nd):
            need(r[2 + na + k] in (0, 1), "digital value")
    need(abs(rows[-1][1] - round((len(rows) - 1) * 1e6 / fs)) <= 1, "last timestamp vs sample rate")

    if "--expect-test-signal" in flags:
        need(na == 3 and nd == 2 and len(rows) == 480, "test record shape")
        for r in rows:
            n = r[0] - 1
            t = n / fs
            exp = [130 * math.sin(2 * math.pi * 60 * t),
                   1.5 * math.cos(2 * math.pi * 60 * t),
                   100 + 50 * math.sin(2 * math.pi * 0.8 * t)]
            for k, c in enumerate(chans):
                got = c["a"] * r[2 + k] + c["b"]
                need(abs(got - exp[k]) <= 1.0 * c["a"], "ch%d sample %d: %g vs %g" % (k + 1, n, got, exp[k]))
            need(r[2 + na] == (1 if n >= 240 else 0), "TRIG")
            need(r[3 + na] == (1 if (n % 100) < 50 else 0), "RT_ACTIVE")
    print("PASS: check_comtrade.py: %s (%d analog, %d digital, %d samples)" % (prefix, na, nd, len(rows)))


if __name__ == "__main__":
    main()
