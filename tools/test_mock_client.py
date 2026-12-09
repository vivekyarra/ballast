#!/usr/bin/env python3
"""
Stdlib-only protocol test: connects to /ws/ui and /ws/rack and validates message
shapes against docs/PROTOCOL.md.  Works against tools/mock_ops.py or the real ballast-ops.

  python3 tools/test_mock_client.py                 # spawns the mock on a free port
  python3 tools/test_mock_client.py --port 8080 --no-spawn   # test a running server
"""
import argparse
import base64
import http.client
import json
import os
import socket
import struct
import subprocess
import sys
import time

FAILS = []


def check(cond, msg):
    print(("  ok   " if cond else "  FAIL ") + msg)
    if not cond:
        FAILS.append(msg)
    return cond


class WS:
    def __init__(self, host, port, path):
        self.s = socket.create_connection((host, port), timeout=5)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(("GET %s HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (path, host, port, key)).encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            buf += self.s.recv(1)
        self.status = buf.split(b"\r\n")[0].decode()
        self.buf = b""

    def _read(self, n):
        while len(self.buf) < n:
            chunk = self.s.recv(65536)
            if not chunk:
                raise EOFError
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def send(self, obj):
        data = json.dumps(obj).encode()
        mask = os.urandom(4)
        n = len(data)
        hdr = bytes([0x81]) + (bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack("!H", n))
        self.s.sendall(hdr + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def recv(self, timeout=3.0):
        self.s.settimeout(timeout)
        while True:
            b0, b1 = self._read(2)
            ln = b1 & 0x7F
            if ln == 126:
                ln = struct.unpack("!H", self._read(2))[0]
            elif ln == 127:
                ln = struct.unpack("!Q", self._read(8))[0]
            payload = self._read(ln)
            if b0 & 0x0F == 1:
                return json.loads(payload)
            if b0 & 0x0F == 8:
                raise EOFError

    def wait_for(self, t, timeout=6.0, pred=None):
        end = time.time() + timeout
        while time.time() < end:
            try:
                m = self.recv(max(0.1, end - time.time()))
            except socket.timeout:
                break
            if m.get("t") == t and (pred is None or pred(m)):
                return m
        return None


def is_num(x):
    return isinstance(x, (int, float)) and not isinstance(x, bool)


def validate_telemetry(m):
    ok = all(is_num(m.get(k)) for k in ("ts", "p_mw", "v_pu", "f_hz", "ess_mw", "soc", "osc_amp_mw", "osc_hz"))
    ok &= isinstance(m.get("osc_alarm"), bool) and m.get("mode") in ("ACTIVE", "BYPASS")
    ok &= isinstance(m.get("rt_state"), str)
    ok &= isinstance(m.get("racks"), list)
    for r in m["racks"]:
        ok &= all(k in r for k in ("id", "label", "src", "name", "busy", "p_mw", "filler", "offset_ms", "online"))
        ok &= r["src"] in ("sim", "phone", "gpu")
    c = m.get("counters", {})
    ok &= all(is_num(c.get(k)) for k in ("samples", "lost", "ctl_ticks", "ctl_missed", "events"))
    ok &= is_num(m.get("ctl_exec_us")) and is_num(m.get("ctl_wcet_us")) and isinstance(m.get("stress"), bool)
    ok &= "parts" not in m and set(m.get("sched", {})) == {"plant", "rec", "ctl", "ops"}
    ok &= all(isinstance(r.get("on_ups"), bool) for r in m["racks"])
    return ok


def http_get(host, port, path):
    c = http.client.HTTPConnection(host, port, timeout=10)
    c.request("GET", path)
    r = c.getresponse()
    return r.status, dict(r.getheaders()), r.read()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=0)
    ap.add_argument("--no-spawn", action="store_true")
    a = ap.parse_args()
    proc = None
    if not a.no_spawn:
        if not a.port:
            s = socket.socket()
            s.bind(("127.0.0.1", 0))
            a.port = s.getsockname()[1]
            s.close()
        here = os.path.dirname(os.path.abspath(__file__))
        proc = subprocess.Popen([sys.executable, os.path.join(here, "mock_ops.py"), "--port", str(a.port)],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        proc.stdout.readline()  # banner
        time.sleep(0.5)
    host, port = a.host, a.port
    try:
        print("HTTP")
        st, hd, body = http_get(host, port, "/")
        check(st == 302 and hd.get("Location") == "/wall.html", "/ redirects to /wall.html")
        for p in ("/wall.html", "/console.html", "/rack.html"):
            st, hd, body = http_get(host, port, p)
            check(st == 200 and b"<html" in body.lower(), "GET %s -> 200 html" % p)
        st, hd, body = http_get(host, port, "/events/")
        check(st == 200 and isinstance(json.loads(body), list), "/events/ returns JSON list")
        st, hd, body = http_get(host, port, "/api/status")
        check(st == 200 and json.loads(body).get("t") == "telemetry", "/api/status returns last telemetry")
        check(http_get(host, port, "/../tools/mock_ops.py")[0] == 404, "path traversal blocked")

        print("WS /ws/ui")
        ui = WS(host, port, "/ws/ui")
        check("101" in ui.status, "ui handshake 101")
        tel = ui.wait_for("telemetry")
        check(tel is not None and validate_telemetry(tel), "telemetry shape")
        t_a = time.time()
        n = 0
        while time.time() - t_a < 1.0:
            if ui.wait_for("telemetry", 1.0):
                n += 1
        check(15 <= n <= 25, "telemetry rate ~20 Hz (%d in 1 s)" % n)
        sp = ui.wait_for("spectrum", 3)
        check(sp is not None and len(sp["amp"]) == 200 and sp["f0"] == 0.1 and sp["df"] == 0.1 and sp["window_s"] == 20,
              "spectrum shape (200 bins)")
        wv = ui.wait_for("wave", 3)
        check(wv is not None and wv["fs"] == 4800 and len(wv["va"]) == len(wv["ia"]) >= 80, "wave shape")

        ui.send({"t": "set_mode", "mode": "BYPASS"})
        ui.send({"t": "sim_racks", "count": 3})
        time.sleep(0.4)
        tel = ui.wait_for("telemetry", 2, lambda m: m["mode"] == "BYPASS" and len(m["racks"]) == 3)
        check(tel is not None, "set_mode BYPASS + sim_racks=3 reflected in telemetry")

        print("WS /ws/rack")
        rk = WS(host, port, "/ws/rack")
        check("101" in rk.status, "rack handshake 101")
        rk.send({"t": "hello", "name": "TestPhone", "caps": {"webgpu": False}})
        w = rk.wait_for("welcome", 3)
        check(w is not None and is_num(w["rack"]) and w["label"].startswith("RACK-"), "welcome shape")
        cmd = rk.wait_for("cmd", 3)
        check(cmd is not None and is_num(cmd["filler"]) and is_num(cmd["offset_ms"]) and isinstance(cmd["state"], str),
              "cmd shape on join")
        ping = rk.wait_for("ping", 5)
        check(ping is not None and is_num(ping["sts"]), "ping received")
        if ping:
            rk.send({"t": "pong", "sts": ping["sts"], "cts": time.time() * 1000})
        step = rk.wait_for("step", 3)
        check(step is not None and all(is_num(step[k]) for k in ("n", "start_in_ms", "work_ms", "period_ms", "filler")),
              "step shape")
        if step:
            rk.send({"t": "busy", "n": step["n"], "on": True, "cts": time.time() * 1000})
            tel = ui.wait_for("telemetry", 2, lambda m: any(r["src"] == "phone" and r["name"] == "TestPhone" and r["busy"] for r in m["racks"]))
            check(tel is not None, "phone busy visible in UI telemetry")
            rk.send({"t": "busy", "n": step["n"], "on": False, "cts": time.time() * 1000})
        ui.send({"t": "set_mode", "mode": "ACTIVE"})
        cmd = rk.wait_for("cmd", 3, lambda m: m["filler"] > 0)
        check(cmd is not None and abs(cmd["filler"] - 0.55) < 0.01, "ACTIVE sends cmd filler~0.55 to rack")

        print("Event / COMTRADE")
        ui.send({"t": "inject", "kind": "sag", "depth_pu": 0.7, "dur_ms": 200})
        ev = ui.wait_for("event", 6)
        check(ev is not None and ev["kind"] == "SAG" and ev["id"].startswith("EV") and len(ev["files"]) == 2 and is_num(ev["ts"]),
              "event message after sag inject")
        if ev:
            st, _, cfg = http_get(host, port, ev["files"][0])
            lines = cfg.decode().splitlines()
            check(st == 200 and lines[0].startswith("BALLAST,") and lines[1] == "10,8A,2D", "cfg header")
            check(lines[2].split(",")[1] == "VA" and lines[9].split(",")[1] == "F", "cfg analog channels")
            check("ASCII" in lines and lines[lines.index("ASCII") + 1] == "1", "cfg ASCII + timemult")
            nrates = lines[lines.index("1", 12) + 1] if "1" in lines[12:] else ""
            st, _, dat = http_get(host, port, ev["files"][1])
            rows = dat.decode().splitlines()
            check(st == 200 and len(rows) == 12000, "dat has 12000 samples (0.5 s pre + 2.0 s post @4800)")
            check(len(rows[0].split(",")) == 12, "dat row = n,t,8 analog,2 digital")
            trig = [i for i, r in enumerate(rows) if r.split(",")[10] == "1"]
            check(trig and trig[0] == 2400, "TRIG rises at sample 2400 (0.5 s pre-trigger)")
            ua = [abs(int(r.split(",")[2])) for r in rows[2400:2400 + 480]]
            check(min(ua) * 0.01 < 0.8 * 187.8 * 0.8, "VA shows the sag")
            ev_list = json.loads(http_get(host, port, "/events/")[2])
            check(any(e["id"] == ev["id"] for e in ev_list), "event listed in /events/")
            ui.send({"t": "ack", "id": ev["id"]})
        ui.send({"t": "stress", "on": True})
        tel = ui.wait_for("telemetry", 2, lambda m: m["stress"] is True)
        check(tel is not None, "telemetry.stress reflects stress toggle")
        ui.send({"t": "stress", "on": False})
    finally:
        if proc:
            proc.terminate()
    print("\n%s (%d failures)" % ("PASS" if not FAILS else "FAIL", len(FAILS)))
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()
