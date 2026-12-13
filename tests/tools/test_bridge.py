#!/usr/bin/env python3
"""gpu_bridge tests: (1) exact protocol against a small stdlib WS server, (2) --replay against the real
Ballast backend (host/run_native.sh), (3) NVML power-source selection."""
import base64, hashlib, json, os, socket, struct, subprocess, sys, tempfile, threading, time, unittest
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
BRIDGE = os.path.join(ROOT, "tools", "gpu_bridge.py")
RUN_NATIVE = os.path.join(ROOT, "host", "run_native.sh")
TRACE = os.path.join(ROOT, "tools", "traces", "sample_training.csv")
GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class RackServer(threading.Thread):
    """Accepts one /ws/rack connection, records every client message, sends a step and cmd."""
    def __init__(self):
        super().__init__(daemon=True)
        self.srv = socket.socket()
        self.srv.bind(("127.0.0.1", 0))
        self.srv.listen(1)
        self.port = self.srv.getsockname()[1]
        self.msgs = []

    def send(self, c, obj):
        p = json.dumps(obj).encode()
        c.sendall(struct.pack("!BB", 0x81, len(p)) + p) if len(p) < 126 else c.sendall(struct.pack("!BBH", 0x81, 126, len(p)) + p)

    def run(self):
        c, _ = self.srv.accept()
        c.settimeout(10)
        buf = b""
        while b"\r\n\r\n" not in buf:
            buf += c.recv(4096)
        key = [l.split(":", 1)[1].strip() for l in buf.decode().split("\r\n") if l.lower().startswith("sec-websocket-key")][0]
        acc = base64.b64encode(hashlib.sha1((key + GUID).encode()).digest()).decode()
        c.sendall(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                   "Sec-WebSocket-Accept: %s\r\n\r\n" % acc).encode())
        buf = buf.split(b"\r\n\r\n", 1)[1]
        sent = False
        t0 = time.time()
        try:
            while True:
                while len(buf) < 2:
                    buf += c.recv(4096)
                n = buf[1] & 0x7F
                hl = 2
                if n == 126:
                    while len(buf) < 4: buf += c.recv(4096)
                    n, hl = struct.unpack("!H", buf[2:4])[0], 4
                while len(buf) < hl + 4 + n:
                    buf += c.recv(4096)
                mk = buf[hl:hl + 4]
                pl = bytes(b ^ mk[i & 3] for i, b in enumerate(buf[hl + 4:hl + 4 + n]))
                op = buf[0] & 0x0F
                buf = buf[hl + 4 + n:]
                if op == 8:
                    break
                if op == 1:
                    m = json.loads(pl)
                    self.msgs.append(m)
                    if m["t"] == "hello" and not sent:
                        sent = True
                        self.send(c, {"t": "welcome", "rack": 0, "label": "RACK-00"})
                        self.send(c, {"t": "cmd", "filler": 0.0, "offset_ms": 100, "state": "FLOOR"})
                        self.send(c, {"t": "ping", "sts": 12345.6})
                        self.send(c, {"t": "step", "n": 7, "start_in_ms": 40, "work_ms": 300, "period_ms": 1200, "filler": 0.0})
        except Exception:
            pass


class BridgeTests(unittest.TestCase):
    def test_protocol(self):
        ops = RackServer()
        ops.start()
        p = subprocess.run([sys.executable, BRIDGE, "--host", "127.0.0.1", "--port", str(ops.port), "--replay", TRACE,
                            "--duration", "3"], capture_output=True, text=True, timeout=30)
        self.assertEqual(p.returncode, 0, p.stderr)
        ms = ops.msgs
        hello = ms[0]
        self.assertEqual(hello["t"], "hello")
        self.assertEqual(hello["src"], "gpu")
        self.assertGreater(hello["rated_w"], 200)
        self.assertLess(hello["idle_w"], 100)
        self.assertIn("name", hello)
        pw = [m for m in ms if m["t"] == "power"]
        self.assertGreaterEqual(len(pw), 30, "expected ~20 Hz power messages")
        self.assertTrue(all(set(m) == {"t", "w", "cts"} for m in pw))
        self.assertTrue(any(m["t"] == "pong" and m["sts"] == 12345.6 for m in ms))
        busy = [m for m in ms if m["t"] == "busy"]
        self.assertEqual([(m["n"], m["on"]) for m in busy], [(7, True), (7, False)])
        dur = busy[1]["cts"] - busy[0]["cts"]
        self.assertAlmostEqual(dur, 300, delta=80)
        print("\nexample messages:", json.dumps([hello, pw[0], busy[0], [m for m in ms if m["t"] == "pong"][0]]))

    def test_replay_against_ballast(self):
        if not os.path.exists(os.path.join(ROOT, "build", "host", "ballast-ops")):
            self.skipTest("build first: make")
        port = free_port()
        subprocess.run(["bash", RUN_NATIVE, str(port), "0"], cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
        try:
            t0 = time.time()
            while True:
                try:
                    urllib.request.urlopen("http://127.0.0.1:%d/api/status" % port, timeout=2); break
                except Exception:
                    self.assertLess(time.time() - t0, 30, "ballast-ops did not start")
                    time.sleep(0.3)
            trace = os.path.join(tempfile.mkdtemp(prefix="blbr_"), "out.csv")
            b = subprocess.Popen([sys.executable, BRIDGE, "--host", "127.0.0.1", "--port", str(port), "--replay", TRACE,
                                  "--trace", trace, "--duration", "5"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            time.sleep(3.0)
            st = json.load(urllib.request.urlopen("http://127.0.0.1:%d/api/status" % port, timeout=5))
            names = [r["name"] for r in st.get("racks", [])]
            self.assertTrue(any(n.startswith("Replay") for n in names), names)
            out, err = b.communicate(timeout=30)
            self.assertEqual(b.returncode, 0, err)
            self.assertIn("registered as", out)
            sent = [int(l.split("sent=")[1].split()[0]) for l in out.splitlines() if "sent=" in l]
            self.assertTrue(sent and sent[-1] >= 50, out)
            with open(trace) as fh:
                rows = fh.read().splitlines()
            self.assertEqual(rows[0], "time_s,watts,busy,filler")
            self.assertGreater(len(rows), 100)
        finally:
            subprocess.run(["bash", RUN_NATIVE, "stop"], cwd=ROOT)

class PowerSourceTests(unittest.TestCase):
    """NvmlPower prefers the instantaneous power field and falls back to the ~1 s average."""

    def nvml_double(self, instant_ok):
        import types
        m = types.ModuleType("pynvml")
        class V:  # shape of c_nvmlFieldValue_t
            def __init__(self, ret, mw):
                self.nvmlReturn = ret
                self.value = types.SimpleNamespace(uiVal=mw, ulVal=0, ullVal=0, dVal=0.0)
        m.nvmlInit = lambda: None
        m.nvmlShutdown = lambda: None
        m.nvmlDeviceGetHandleByIndex = lambda i: "h"
        m.nvmlDeviceGetName = lambda h: b"Test RTX"
        m.nvmlDeviceGetEnforcedPowerLimit = lambda h: 60000
        m.nvmlDeviceGetPowerUsage = lambda h: 40000                     # averaged: 40 W
        m.nvmlDeviceGetFieldValues = (lambda h, ids: [V(0, 55500)]) if instant_ok else \
                                     (lambda h, ids: [V(2, 0)])          # NVML_ERROR_INVALID_ARGUMENT
        return m

    def load(self, instant_ok):
        import importlib.util
        sys.modules["pynvml"] = self.nvml_double(instant_ok)
        try:
            spec = importlib.util.spec_from_file_location("gpu_bridge_t", BRIDGE)
            gb = importlib.util.module_from_spec(spec); spec.loader.exec_module(gb)
            return gb.NvmlPower(0)
        finally:
            del sys.modules["pynvml"]

    def test_prefers_instant(self):
        p = self.load(True)
        self.assertEqual(p.kind, "pynvml-instant")
        self.assertAlmostEqual(p.read(), 55.5)
        self.assertAlmostEqual(p.rated_w, 60.0)

    def test_falls_back_to_average(self):
        p = self.load(False)
        self.assertEqual(p.kind, "pynvml")
        self.assertAlmostEqual(p.read(), 40.0)
