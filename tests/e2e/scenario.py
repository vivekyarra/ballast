#!/usr/bin/env python3
"""End-to-end scenario against a running ballast-ops (stdlib only).

Phases: BYPASS baseline -> sag in BYPASS (all racks drop) -> ACTIVE damping -> sag in ACTIVE
(ride-through). Prints measured oscillation amplitude per phase and the counters.
"""
import base64, json, os, socket, struct, sys, time

HOST = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 8080


class WS:
    def __init__(self, path):
        self.s = socket.create_connection((HOST, PORT), timeout=5)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((f"GET {path} HTTP/1.1\r\nHost: {HOST}\r\nUpgrade: websocket\r\n"
                        f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
                        "Sec-WebSocket-Version: 13\r\n\r\n").encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            buf += self.s.recv(4096)
        assert b" 101 " in buf.split(b"\r\n")[0], buf
        self.buf = buf.split(b"\r\n\r\n", 1)[1]

    def send(self, obj):
        data = json.dumps(obj).encode()
        mask = os.urandom(4)
        hdr = bytes([0x81])
        n = len(data)
        hdr += bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n)
        self.s.sendall(hdr + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def _need(self, n):
        while len(self.buf) < n:
            chunk = self.s.recv(65536)
            if not chunk:
                raise EOFError
            self.buf += chunk

    def recv(self):
        self._need(2)
        n = self.buf[1] & 0x7F
        off = 2
        if n == 126:
            self._need(4); n = struct.unpack(">H", self.buf[2:4])[0]; off = 4
        elif n == 127:
            self._need(10); n = struct.unpack(">Q", self.buf[2:10])[0]; off = 10
        self._need(off + n)
        payload, self.buf = self.buf[off:off + n], self.buf[off + n:]
        return json.loads(payload)


def watch(ws, seconds):
    t_end = time.time() + seconds
    last = None; amps = []; ups_max = 0; pmin = 1e9; pmax = -1e9; rts = set(); events = []
    while time.time() < t_end:
        m = ws.recv()
        if m["t"] == "telemetry":
            last = m
            amps.append(m["osc_amp_mw"]); rts.add(m["rt_state"])
            ups_max = max(ups_max, sum(1 for r in m["racks"] if r.get("on_ups")))
            pmin = min(pmin, m["p_mw"]); pmax = max(pmax, m["p_mw"])
        elif m["t"] == "event":
            events.append(m)
    return last, amps, ups_max, pmin, pmax, rts, events


def main():
    ui = WS("/ws/ui")
    print("== phase 1: BYPASS baseline (25 s)")
    ui.send({"t": "set_mode", "mode": "BYPASS"})
    last, amps, *_ = watch(ui, 25)
    print(f"   oscillation {amps[-1]:.1f} MW at {last['osc_hz']:.2f} Hz, f={last['f_hz']:.3f}")
    base_amp = amps[-1]

    print("== phase 2: sag 0.70 pu / 300 ms in BYPASS")
    ui.send({"t": "inject", "kind": "sag", "depth_pu": 0.7, "dur_ms": 300})
    last, amps, ups, pmin, pmax, rts, ev = watch(ui, 12)
    print(f"   racks dropped to backup: {ups}; grid draw {pmax:.0f} -> {pmin:.0f} MW; events: {[e['kind'] for e in ev]}")

    print("== phase 3: ACTIVE damping (30 s)")
    ui.send({"t": "set_mode", "mode": "ACTIVE"})
    last, amps, *_ = watch(ui, 30)
    print(f"   oscillation {amps[-1]:.1f} MW (was {base_amp:.1f}); ESS {last['ess_mw']:.1f} MW; "
          f"filler {last['racks'][0]['filler']:.2f}")

    print("== phase 4: sag 0.70 pu / 300 ms in ACTIVE")
    ui.send({"t": "inject", "kind": "sag", "depth_pu": 0.7, "dur_ms": 300})
    last, amps, ups, pmin, pmax, rts, ev = watch(ui, 12)
    print(f"   racks dropped to backup: {ups}; ride-through states seen: {sorted(rts)}; events: {[e['kind'] for e in ev]}")
    c = last["counters"]
    print(f"== counters: samples={c['samples']} lost={c['lost']} ctl_ticks={c['ctl_ticks']} "
          f"ctl_missed={c['ctl_missed']} events={c['events']}")


if __name__ == "__main__":
    main()
