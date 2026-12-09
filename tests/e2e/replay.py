#!/usr/bin/env python3
"""Replay the real 9 August 2019 GB frequency event (NESO data) against a running ballast-ops,
once with Ballast in BYPASS and once ACTIVE, and check the result.

  python3 tests/e2e/replay.py [host] [port] [--max-s 120] [--mode both|ACTIVE|BYPASS]

Checks: the replayed nadir matches the recording (48.787 Hz on 50 Hz -> 58.544 Hz on the 60 Hz
model, within the model's own small oscillation); the recorder writes a COMTRADE record; with
Ballast ACTIVE the frequency response delivers storage power, with BYPASS it delivers none.
"""
import base64, json, os, socket, struct, sys, time

args = [a for a in sys.argv[1:] if not a.startswith("--")]
HOST = args[0] if args else "127.0.0.1"
PORT = int(args[1]) if len(args) > 1 else 8080
MAX_S, MODES = 120.0, ["BYPASS", "ACTIVE"]
for a in sys.argv[1:]:
    if a.startswith("--max-s="): MAX_S = float(a.split("=", 1)[1])
    if a.startswith("--mode=") and a.split("=", 1)[1] != "both": MODES = [a.split("=", 1)[1]]

EVENT = "gb-2019-08-09"
CSV = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "web", "grid-events", EVENT + ".csv")


def expected_nadir():
    """lowest recorded frequency inside the replayed window, mapped to the 60 Hz model"""
    nom, lo = None, None
    for line in open(CSV, encoding="utf-8"):
        if line.startswith("# nominal_hz:"): nom = float(line.split(":", 1)[1])
        if line[0].isdigit():
            t, f = map(float, line.split(","))
            if t <= MAX_S: lo = f if lo is None else min(lo, f)
    return lo, 60.0 * lo / nom


class WS:
    def __init__(self):
        self.s = socket.create_connection((HOST, PORT), timeout=10)
        k = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((f"GET /ws/ui HTTP/1.1\r\nHost: {HOST}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        f"Sec-WebSocket-Key: {k}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            buf += self.s.recv(4096)
        self.buf = buf.split(b"\r\n\r\n", 1)[1]

    def send(self, o):
        d = json.dumps(o).encode(); m = os.urandom(4)
        self.s.sendall(bytes([0x81, 0x80 | len(d)]) + m + bytes(b ^ m[i % 4] for i, b in enumerate(d)))

    def _need(self, n):
        while len(self.buf) < n:
            c = self.s.recv(65536)
            if not c: raise EOFError
            self.buf += c

    def recv(self):
        self._need(2); n = self.buf[1] & 0x7F; o = 2
        if n == 126: self._need(4); n = struct.unpack(">H", self.buf[2:4])[0]; o = 4
        elif n == 127: self._need(10); n = struct.unpack(">Q", self.buf[2:10])[0]; o = 10
        self._need(o + n); p, self.buf = self.buf[o:o + n], self.buf[o + n:]
        return json.loads(p)


def run(mode):
    ws = WS()
    ws.send({"t": "set_mode", "mode": mode})
    time.sleep(3)
    if mode == "ACTIVE":
        # start from a damped system: an oscillation alarm left over from BYPASS takes ~20 s
        # (the analysis window) to clear, and must not be blamed on the frequency response
        t_w = time.time()
        while time.time() - t_w < 90:
            m = ws.recv()
            if m.get("t") == "telemetry" and not m.get("osc_alarm"):
                break
    ws.send({"t": "replay", "event": EVENT, "max_s": MAX_S})
    t0 = time.time(); last = -10; alarm = False
    while time.time() - t0 < MAX_S + 60:
        m = ws.recv()
        if m.get("t") == "telemetry" and m.get("replay") and m.get("osc_alarm"):
            alarm = True
        if m.get("t") == "telemetry" and m.get("replay") and m["replay"]["t_s"] - last >= 15:
            last = m["replay"]["t_s"]
            print(f"  {mode:6s} t={last:5.0f} s  f={m.get('f_hz', 0):.3f} Hz  response={m.get('ffr_mw', 0):5.1f} MW  grid={m.get('p_mw', 0):5.1f} MW")
        if m.get("t") == "replay" and m.get("status") == "done":
            m["osc_alarm_seen"] = alarm
            return m
    raise SystemExit(f"{mode}: replay did not finish")


def main():
    ok = True
    NADIR_REC_HZ, NADIR_60 = expected_nadir()
    res = {}
    for mode in MODES:
        r = run(mode); res[mode] = r
        print(f"{mode}: nadir {r['nadir_hz']:.3f} Hz at {r['nadir_t_s']:.0f} s, response peak {r['ffr_peak_mw']:.1f} MW, "
              f"{r['ffr_mwh']:.3f} MWh, grid {r['p_pre_mw']:.1f} -> min {r['p_min_mw']:.1f} MW, {int(r['events'])} COMTRADE record(s)")
        if abs(r["nadir_hz"] - NADIR_60) > 0.05:
            print(f"  FAIL nadir: expected {NADIR_60:.3f} Hz +/- 0.05 (recording: {NADIR_REC_HZ} Hz on 50 Hz)"); ok = False
        if r["events"] < 1:
            print("  FAIL: no COMTRADE record of the frequency excursion"); ok = False
        if r["events"] > 3:
            print("  FAIL: one excursion should give one record (plus at most a sag/load-loss)"); ok = False
        if mode == "ACTIVE" and r["ffr_peak_mw"] < 29:
            print("  FAIL: frequency response should reach its 30 MW limit at the nadir"); ok = False
        if mode == "ACTIVE" and r["osc_alarm_seen"]:
            print("  FAIL: the frequency response must not bring back the oscillation (alarm during replay)"); ok = False
        if mode == "BYPASS" and r["ffr_peak_mw"] > 0.1:
            print("  FAIL: no frequency response expected in BYPASS"); ok = False
    print("REPLAY", "PASS" if ok else "FAIL", "(data: Supported by National Energy SO Open Data)")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
