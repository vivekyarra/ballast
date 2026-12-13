#!/usr/bin/env python3
"""
Ballast GPU bridge: make a real NVIDIA GPU act as one Ballast "rack".

The bridge joins ws://HOST:PORT/ws/rack exactly like the phone rack page
(web/rack.html), follows the rack protocol of docs/PROTOCOL.md, runs REAL
training compute on the GPU for each `step` (PyTorch CUDA MLP forward+backward,
or large matmuls), runs filler compute during idle (the real "power floor"),
and streams the GPU's measured power (NVML) as {"t":"power","w":..,"cts":..}.

  python3 tools/gpu_bridge.py --host 192.168.1.20 --port 8080 --trace run.csv
  python3 tools/gpu_bridge.py --replay tools/traces/sample_training.csv   # no GPU needed

Networking uses the Python standard library only (hand-written RFC 6455 client).
Compute needs PyTorch with CUDA; power needs `pynvml` (nvidia-ml-py) or nvidia-smi.
The rack *timing and power* are real; the grid they feed is a model.
"""
import argparse
import base64
import csv
import hashlib
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
SAMPLE_DT = 0.020      # power sampling period (50 Hz)
SEND_DT = 0.050        # power message period (20 Hz)
FILLER_WINDOW = 0.100  # duty-cycle window for filler compute


def now_ms():
    return time.time() * 1000.0


# --------------------------------------------------------------------------
# Minimal WebSocket client (stdlib)
# --------------------------------------------------------------------------
class WSClient:
    def __init__(self, host, port, path="/ws/rack", timeout=10):
        s = socket.create_connection((host, port), timeout=timeout)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.s = s
        self.lock = threading.Lock()
        key = base64.b64encode(os.urandom(16)).decode()
        s.sendall(("GET %s HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                   "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (path, host, port, key)).encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            d = s.recv(4096)
            if not d:
                raise ConnectionError("closed during handshake")
            buf += d
        head, self.buf = buf.split(b"\r\n\r\n", 1)
        lines = head.decode("latin1").split("\r\n")
        if not lines[0].startswith("HTTP/1.1 101"):
            raise ConnectionError("websocket upgrade refused: " + lines[0])
        hd = {l.split(":", 1)[0].lower(): l.split(":", 1)[1].strip() for l in lines[1:] if ":" in l}
        want = base64.b64encode(hashlib.sha1((key + GUID).encode()).digest()).decode()
        if hd.get("sec-websocket-accept") != want:
            raise ConnectionError("bad Sec-WebSocket-Accept")
        s.settimeout(1.0)
        self.closed = False

    def _send_frame(self, op, payload=b""):
        n = len(payload)
        if n < 126:
            h = struct.pack("!BB", 0x80 | op, 0x80 | n)
        elif n < 65536:
            h = struct.pack("!BBH", 0x80 | op, 0x80 | 126, n)
        else:
            h = struct.pack("!BBQ", 0x80 | op, 0x80 | 127, n)
        mk = os.urandom(4)
        body = bytes(b ^ mk[i & 3] for i, b in enumerate(payload))
        with self.lock:
            self.s.sendall(h + mk + body)

    def send_json(self, obj):
        self._send_frame(1, json.dumps(obj, separators=(",", ":")).encode())

    def _exact(self, n):
        while len(self.buf) < n:
            d = self.s.recv(65536)   # socket.timeout propagates to the caller
            if not d:
                raise EOFError("connection closed")
            self.buf += d
        r, self.buf = self.buf[:n], self.buf[n:]
        return r

    def recv_text(self):
        """Next text message (str); None on timeout; raises EOFError when closed."""
        msg = bytearray()
        while True:
            try:
                b0, b1 = self._exact(2)
            except socket.timeout:
                return None
            fin, op, n = b0 & 0x80, b0 & 0x0F, b1 & 0x7F
            if n == 126:
                n = struct.unpack("!H", self._exact(2))[0]
            elif n == 127:
                n = struct.unpack("!Q", self._exact(8))[0]
            mk = self._exact(4) if b1 & 0x80 else None
            p = self._exact(n) if n else b""
            if mk:
                p = bytes(b ^ mk[i & 3] for i, b in enumerate(p))
            if op == 8:
                self.closed = True
                raise EOFError("server closed")
            if op == 9:
                self._send_frame(10, p)
                continue
            if op == 10:
                continue
            msg += p
            if fin:
                return msg.decode("utf-8", "replace")

    def close(self):
        try:
            self._send_frame(8, struct.pack("!H", 1000))
        except Exception:
            pass
        try:
            self.s.close()
        except Exception:
            pass


# --------------------------------------------------------------------------
# Power sources
# --------------------------------------------------------------------------
NVML_FI_DEV_POWER_INSTANT = 186   # nvml.h: instantaneous board power (mW), newer drivers


class NvmlPower:
    """pynvml (nvidia-ml-py). Prefers the INSTANTANEOUS power field: on recent GPUs
    nvmlDeviceGetPowerUsage is an average over about one second that updates only every
    ~0.5 s, which flattens a 1.25 s busy/idle rhythm (seen on an RTX 3050 Laptop GPU:
    a 2.6 W swing, half a step late). Falls back to the averaged reading."""
    kind = "pynvml"

    def __init__(self, index=0):
        try:
            import pynvml
        except ImportError:
            import nvidia_ml_py as pynvml  # newer package name
        self.n = pynvml
        pynvml.nvmlInit()
        self.h = pynvml.nvmlDeviceGetHandleByIndex(index)
        name = pynvml.nvmlDeviceGetName(self.h)
        self.name = name.decode() if isinstance(name, bytes) else str(name)
        try:
            self.rated_w = pynvml.nvmlDeviceGetEnforcedPowerLimit(self.h) / 1000.0
        except Exception:
            self.rated_w = 0.0
        self.instant = False
        try:
            fid = getattr(pynvml, "NVML_FI_DEV_POWER_INSTANT", NVML_FI_DEV_POWER_INSTANT)
            v = pynvml.nvmlDeviceGetFieldValues(self.h, [fid])[0]
            if v.nvmlReturn == 0 and self._field_w(v) > 0:
                self.fid, self.instant = fid, True
                self.kind = "pynvml-instant"
        except Exception:
            pass
        self.read()  # raises if unsupported

    @staticmethod
    def _field_w(v):
        val = v.value
        for attr in ("uiVal", "ulVal", "ullVal", "dVal"):
            x = getattr(val, attr, None)
            if x:
                return float(x) / 1000.0
        return 0.0

    def read(self):
        if self.instant:
            v = self.n.nvmlDeviceGetFieldValues(self.h, [self.fid])[0]
            if v.nvmlReturn == 0:
                w = self._field_w(v)
                if w > 0:
                    return w
        return self.n.nvmlDeviceGetPowerUsage(self.h) / 1000.0

    def close(self):
        try:
            self.n.nvmlShutdown()
        except Exception:
            pass


class SmiPower:
    """Fallback: stream `nvidia-smi --query-gpu=power.draw ... -lms 50` and keep the latest value."""
    kind = "nvidia-smi"

    def __init__(self, index=0):
        q = "name,power.limit"
        out = subprocess.run(["nvidia-smi", "-i", str(index), "--query-gpu=" + q, "--format=csv,noheader,nounits"],
                             capture_output=True, text=True, timeout=15)
        if out.returncode != 0 or not out.stdout.strip():
            raise RuntimeError("nvidia-smi failed: " + out.stderr.strip())
        name, _, lim = out.stdout.strip().partition(",")
        self.name = name.strip()
        try:
            self.rated_w = float(lim)
        except ValueError:
            self.rated_w = 0.0
        # power.draw.instant exists on newer drivers; plain power.draw is a ~1 s average
        chk = subprocess.run(["nvidia-smi", "-i", str(index), "--query-gpu=power.draw.instant",
                              "--format=csv,noheader,nounits"], capture_output=True, text=True, timeout=15)
        field = "power.draw"
        try:
            float(chk.stdout.strip()); field = "power.draw.instant"; self.kind = "nvidia-smi-instant"
        except ValueError:
            pass
        self.proc = subprocess.Popen(["nvidia-smi", "-i", str(index), "--query-gpu=" + field,
                                      "--format=csv,noheader,nounits", "-lms", "50"],
                                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, bufsize=1)
        self.last = None
        self.lk = threading.Lock()
        threading.Thread(target=self._pump, daemon=True).start()
        t0 = time.time()
        while self.last is None and time.time() - t0 < 5:
            time.sleep(0.05)
        if self.last is None:
            raise RuntimeError("nvidia-smi produced no power readings")

    def _pump(self):
        for line in self.proc.stdout:
            try:
                v = float(line.strip())
            except ValueError:
                continue
            with self.lk:
                self.last = v

    def read(self):
        with self.lk:
            return self.last

    def close(self):
        try:
            self.proc.terminate()
        except Exception:
            pass


def open_power_source(index):
    errs = []
    for cls in (NvmlPower, SmiPower):
        try:
            return cls(index)
        except Exception as e:  # noqa
            errs.append("%s: %s" % (cls.kind, e))
    raise RuntimeError("no GPU power source available (" + "; ".join(errs) + ")")


class ReplayPower:
    """Plays a recorded trace (time_s, watts, busy, filler) in a loop."""
    kind = "replay"

    def __init__(self, path):
        self.t, self.w = [], []
        with open(path, newline="") as f:
            for row in csv.DictReader(f):
                try:
                    self.t.append(float(row["time_s"]))
                    self.w.append(float(row["watts"]))
                except (KeyError, ValueError):
                    continue
        if len(self.t) < 2:
            raise RuntimeError("replay trace %s has no usable rows (need time_s,watts,busy,filler)" % path)
        t0 = self.t[0]
        self.t = [x - t0 for x in self.t]
        self.length = self.t[-1]
        self.name = "Replay " + os.path.basename(path)
        s = sorted(self.w)
        self.rated_w = round(s[int(0.98 * (len(s) - 1))], 1)
        self.idle_w = round(s[int(0.03 * (len(s) - 1))], 1)
        self.t_start = time.time()
        self.i = 0

    def read(self):
        t = (time.time() - self.t_start) % self.length
        if t < self.t[self.i]:
            self.i = 0
        while self.i + 1 < len(self.t) and self.t[self.i + 1] <= t:
            self.i += 1
        return self.w[self.i]

    def close(self):
        pass


# --------------------------------------------------------------------------
# Compute backends
# --------------------------------------------------------------------------
class TorchCompute:
    """Real GPU work: small MLP forward+backward (falls back to large matmuls)."""

    def __init__(self, device_index=0):
        try:
            import torch
        except ImportError:
            raise RuntimeError("PyTorch is not installed. Install a CUDA build (https://pytorch.org) "
                               "or use --replay trace.csv to run without a GPU.")
        if not torch.cuda.is_available():
            raise RuntimeError("PyTorch has no CUDA device available. Use --replay trace.csv to run without a GPU.")
        self.torch = torch
        torch.cuda.set_device(device_index)
        self.dev = torch.device("cuda", device_index)
        self.name = torch.cuda.get_device_name(device_index)
        free, _ = torch.cuda.mem_get_info(device_index)
        dim = 4096 if free > 3 * 2**30 else 2048
        self.mode = "mlp"
        try:
            nn = torch.nn
            self.model = nn.Sequential(nn.Linear(dim, dim), nn.GELU(), nn.Linear(dim, dim), nn.GELU(),
                                       nn.Linear(dim, dim)).to(self.dev)
            self.opt = torch.optim.SGD(self.model.parameters(), lr=1e-4)
            self.x = torch.randn(1024 if dim == 4096 else 2048, dim, device=self.dev)
            self.y = torch.randn_like(self.x)
            self.iterate()
        except Exception:
            self.mode = "matmul"
            n = 4096 if free > 2**30 else 2048
            self.a = torch.randn(n, n, device=self.dev, dtype=torch.float16)
            self.b = torch.randn(n, n, device=self.dev, dtype=torch.float16)
            self.iterate()

    def iterate(self):
        torch = self.torch
        if self.mode == "mlp":
            with torch.autocast("cuda", dtype=torch.float16):
                loss = torch.nn.functional.mse_loss(self.model(self.x), self.y)
            loss.backward()
            self.opt.step()
            self.opt.zero_grad(set_to_none=True)
        else:
            for _ in range(4):
                self.c = self.a @ self.b
        torch.cuda.synchronize()

    def burn_until(self, deadline, abort=None):
        """Run compute until monotonic `deadline` (or abort() is true)."""
        while time.monotonic() < deadline and not (abort and abort()):
            self.iterate()

    def close(self):
        pass


class NullCompute:
    """Replay mode: no GPU, just wait."""
    name = "none"

    def burn_until(self, deadline, abort=None):
        while time.monotonic() < deadline and not (abort and abort()):
            time.sleep(min(0.005, max(0.0, deadline - time.monotonic())))

    def close(self):
        pass


# --------------------------------------------------------------------------
# The rack
# --------------------------------------------------------------------------
class Bridge:
    def __init__(self, args, power, compute):
        self.a, self.power, self.compute = args, power, compute
        self.stop = threading.Event()
        self.ws = None
        self.busy = False
        self.filler = 0.0
        self.offset_ms = 0.0
        self.state = "FREE"
        self.step_n = 0
        self.pending = None
        self.lk = threading.Lock()
        self.step_evt = threading.Event()
        self.watts = 0.0
        self.acc = []                 # samples since the last power message
        self.t0 = time.monotonic()
        self.trace = None
        self.trace_w = None
        if args.trace:
            self.trace = open(args.trace, "w", newline="")
            self.trace_w = csv.writer(self.trace)
            self.trace_w.writerow(["time_s", "watts", "busy", "filler"])
        self.sent_power = 0

    # ---- helpers
    def send(self, obj):
        ws = self.ws
        if ws is None:
            return
        try:
            ws.send_json(obj)
        except Exception:
            pass

    def set_busy(self, n, on):
        self.busy = on
        self.send({"t": "busy", "n": n, "on": on, "cts": round(now_ms(), 1)})

    # ---- threads
    def sampler(self):
        nxt = time.monotonic()
        while not self.stop.is_set():
            try:
                w = self.power.read()
            except Exception:
                w = None
            if w is not None:
                with self.lk:
                    self.watts = w
                    self.acc.append(w)
                if self.trace_w:
                    self.trace_w.writerow(["%.3f" % (time.monotonic() - self.t0), "%.2f" % w,
                                           int(self.busy), "%.2f" % (0.0 if self.busy else self.filler)])
            nxt += SAMPLE_DT
            d = nxt - time.monotonic()
            if d > 0:
                time.sleep(d)
            else:
                nxt = time.monotonic()

    def power_sender(self):
        nxt = time.monotonic()
        while not self.stop.is_set():
            nxt += SEND_DT
            d = nxt - time.monotonic()
            if d > 0:
                time.sleep(d)
            else:
                nxt = time.monotonic()
            with self.lk:
                acc, self.acc = self.acc, []
                w = sum(acc) / len(acc) if acc else self.watts
            if self.ws is not None:
                self.send({"t": "power", "w": round(w, 2), "cts": round(now_ms(), 1)})
                self.sent_power += 1

    def worker(self):
        """Executes steps; between steps runs filler compute at the commanded duty cycle."""
        c = self.compute
        while not self.stop.is_set():
            with self.lk:
                step, self.pending = self.pending, None
            if step is None:
                self.idle_slice()
                continue
            self.step_evt.clear()
            n = int(step.get("n", self.step_n))
            self.step_n = n
            work = float(step.get("work_ms", 700)) / 1000.0
            if "filler" in step:
                self.filler = float(step["filler"])
            t_start = time.monotonic() + (float(step.get("start_in_ms", 0)) + self.offset_ms) / 1000.0
            # wait out the start delay (keep the floor running meanwhile)
            while time.monotonic() < t_start and not self.stop.is_set() and self.pending is None:
                self.idle_slice(t_start)
            if self.pending is not None or self.stop.is_set():
                continue
            self.set_busy(n, True)
            c.burn_until(time.monotonic() + work, self.stop.is_set)
            self.set_busy(n, False)

    def idle_slice(self, until=None):
        f = max(0.0, min(1.0, self.filler))
        t0 = time.monotonic()
        end = t0 + FILLER_WINDOW
        if until is not None:
            end = min(end, until)
        if f > 0.01:
            self.compute.burn_until(min(end, t0 + f * FILLER_WINDOW), lambda: self.pending is not None)
        rest = end - time.monotonic()
        if rest > 0 and self.pending is None:
            self.step_evt.wait(rest)

    def status_printer(self):
        while not self.stop.wait(1.0):
            with self.lk:
                w = self.watts
            print("%7.1f W  busy=%d  filler=%.2f  step=%d  state=%s  sent=%d" %
                  (w, int(self.busy), self.filler, self.step_n, self.state, self.sent_power), flush=True)

    # ---- protocol
    def handle(self, m):
        t = m.get("t")
        if t == "step":
            with self.lk:
                self.pending = m
            self.step_evt.set()
        elif t == "cmd":
            if "filler" in m:
                self.filler = float(m["filler"])
            if "offset_ms" in m:
                self.offset_ms = float(m["offset_ms"])
            if "state" in m:
                self.state = str(m["state"])
        elif t == "ping":
            self.send({"t": "pong", "sts": m.get("sts", 0), "cts": round(now_ms(), 1)})
        elif t == "welcome":
            print("registered as %s (%s)" % (m.get("label"), m.get("rack")), flush=True)

    def hello(self):
        return {"t": "hello", "name": self.name, "src": "gpu", "rated_w": self.rated_w, "idle_w": self.idle_w}

    def check_update_rate(self, seconds=1.5):
        """Load the GPU briefly while sampling power every 20 ms and report how often the
        reading really changes. A reading that refreshes slower than ~300 ms, or that averages
        over ~1 s, cannot show Ballast's 1.25 s busy/idle rhythm."""
        if isinstance(self.compute, NullCompute):
            return None
        vals, stop = [], threading.Event()

        def sample():
            while not stop.is_set():
                try:
                    vals.append(self.power.read())
                except Exception:
                    pass
                time.sleep(SAMPLE_DT)
        th = threading.Thread(target=sample, daemon=True); th.start()
        self.compute.burn_until(time.monotonic() + seconds)
        stop.set(); th.join(1)
        changes = sum(1 for i in range(1, len(vals)) if vals[i] != vals[i - 1])
        ms = 1000.0 * seconds / changes if changes else float("inf")
        verdict = ("good: the step rhythm will show" if ms <= 150 else
                   "slow: the rhythm will look flattened (expect a small, delayed swing)")
        print("power reading %s refreshes every ~%s ms under load; %s" %
              (self.power.kind, "%.0f" % ms if changes else "never", verdict), flush=True)
        return ms

    def run(self, deadline):
        # idle baseline measured before joining the fleet
        self.name = getattr(self.power, "name", None) or getattr(self.compute, "name", "GPU")
        samples = []
        for _ in range(25):
            try:
                w = self.power.read()
                if w is not None:
                    samples.append(w)
            except Exception:
                pass
            time.sleep(SAMPLE_DT)
        self.idle_w = round(getattr(self.power, "idle_w", None) or (sum(samples) / len(samples) if samples else 0.0), 1)
        self.rated_w = round(getattr(self.power, "rated_w", 0.0) or max(samples or [0.0]), 1)
        self.check_update_rate()
        for fn in (self.sampler, self.power_sender, self.worker, self.status_printer):
            threading.Thread(target=fn, daemon=True).start()
        try:
            while not self.stop.is_set() and (deadline is None or time.monotonic() < deadline):
                try:
                    ws = WSClient(self.a.host, self.a.port)
                except Exception as e:
                    print("connect failed (%s); retrying in 2 s" % e, file=sys.stderr, flush=True)
                    self.stop.wait(2.0)
                    continue
                self.ws = ws
                ws.send_json(self.hello())
                try:
                    while not self.stop.is_set() and (deadline is None or time.monotonic() < deadline):
                        text = ws.recv_text()
                        if text is None:
                            continue
                        try:
                            m = json.loads(text)
                        except ValueError:
                            continue
                        if isinstance(m, dict):
                            self.handle(m)
                except (EOFError, OSError) as e:
                    print("disconnected (%s)" % e, file=sys.stderr, flush=True)
                finally:
                    self.ws = None
                    self.busy = False
                    ws.close()
                if deadline is None or time.monotonic() < deadline:
                    self.stop.wait(1.0)
        finally:
            self.stop.set()
            time.sleep(0.1)
            if self.trace:
                self.trace.close()


def main():
    ap = argparse.ArgumentParser(description="Ballast GPU bridge: a real NVIDIA GPU as one Ballast rack")
    ap.add_argument("--host", default="127.0.0.1", help="ballast-ops host (default 127.0.0.1)")
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--trace", help="write CSV trace (time_s,watts,busy,filler) to this file")
    ap.add_argument("--replay", help="replay a recorded trace CSV instead of using a GPU")
    ap.add_argument("--duration", type=float, default=0, help="stop after N seconds (0 = run until Ctrl-C)")
    ap.add_argument("--gpu", type=int, default=0, help="GPU index (default 0)")
    args = ap.parse_args()

    try:
        if args.replay:
            power, compute = ReplayPower(args.replay), NullCompute()
        else:
            compute = TorchCompute(args.gpu)
            power = open_power_source(args.gpu)
            power.name = power.name or compute.name
    except RuntimeError as e:
        print("gpu_bridge: %s" % e, file=sys.stderr)
        return 2
    print("power source: %s; compute: %s" % (power.kind, "torch/" + compute.mode if hasattr(compute, "mode") else "none"),
          flush=True)
    b = Bridge(args, power, compute)
    deadline = time.monotonic() + args.duration if args.duration > 0 else None
    try:
        b.run(deadline)
    except KeyboardInterrupt:
        b.stop.set()
    power.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
