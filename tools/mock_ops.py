#!/usr/bin/env python3
"""
Ballast mock ops server (Python 3, standard library only).

Stands in for the real QNX `ballast-ops` + plant + controller so the web UIs
(web/wall.html, web/console.html, web/rack.html) can be developed and demoed
without the real backend.  It speaks docs/PROTOCOL.md:

  HTTP : / -> /wall.html, static web/, /events/, /events/<id>.cfg|.dat, /api/status
  WS   : /ws/rack (phones), /ws/ui (wall + console)

Simulation (all modeled; nothing here is real grid data):
  * N simulated racks + any connected phone racks run a 1.2 s training step
    (700 ms compute).  Rack power = idle + (busy-idle) * activity.
  * BYPASS: every rack starts in lock-step -> big facility oscillation at 0.83 Hz.
  * ACTIVE: filler ~0.55 + staggered offsets + ESS -> oscillation shrinks.
  * Sag/frequency injection creates a COMTRADE (IEEE C37.111-2013 ASCII) record
    in a temp directory and an `event` message.
  * Spectrum (0.1..20 Hz, 0.1 Hz bins) is computed once per second with a DFT.

Commissioning test (the video "autopilot"): {"t":"commission","action":"start"|"stop"} from a UI client
runs 6 phases (baseline OFF, grid fault OFF, Ballast ON, grid fault ON, gateway stress, verdict), broadcasts
{"t":"commission","status":"running",...} at ~2 Hz and a final status "done" message with results + COMTRADE
evidence; GET /commissioning.json returns the last "done" message.  `--fast` (or BALLAST_MOCK_FAST=1)
shortens every phase so CI finishes in seconds.

Usage:  python3 tools/mock_ops.py --port 8080 [--fast]
"""
import argparse
import asyncio
import base64
import hashlib
import json
import math
import mimetypes
import os
import random
import re
import struct
import sys
import tempfile
import time
from collections import deque
from datetime import datetime, timedelta, timezone
from operator import mul
from pathlib import Path
from urllib.parse import urlsplit, unquote

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

# ---- constants mirroring target/common/ballast.h / PROTOCOL.md -------------
MAX_RACKS = 16
BUSY_MW, IDLE_MW, COOLING_MW = 12.0, 3.0, 8.0
ESS_MAX_MW, ESS_MWH = 40.0, 20.0
V_LL_KV = 230.0
FS_COMTRADE = 4800
PRE_S, POST_S = 0.5, 2.0

STEP_PERIOD_MS, WORK_MS, START_LEAD_MS = 1200, 700, 40
FILLER_ACTIVE = 0.55
STAGGER_SPAN_MS = STEP_PERIOD_MS - WORK_MS - START_LEAD_MS - 10  # offset+work stays inside the period

ESS_SLEW_MW = 3.0         # max ESS change per sim tick (= 120 MW/s)
SIM_DT = 0.025            # 40 Hz internal sim; telemetry every 2nd tick = 20 Hz
HIST_N = 800              # 20 s of power at 40 Hz for the DFT
N_BINS = 200              # 0.1 .. 20.0 Hz


# ---- commissioning test (docs: commission messages) ---------------------------
COMM_PHASES = [  # (title, caption, seconds)
    ("Baseline, Ballast OFF",
     "Ballast is bypassed. Every rack starts each training step together, so facility power swings.", 25),
    ("Grid fault, Ballast OFF",
     "A 0.7 pu voltage sag hits. Every rack's power supply jumps to backup at once.", 12),
    ("Ballast ON",
     "Ballast re-engages: a power floor, staggered rack starts and the battery flatten the swing.", 30),
    ("Grid fault, Ballast ON",
     "The same sag again. Ride-through holds the load and no rack drops off the grid.", 12),
    ("Stress the gateway",
     "The UI gateway is flooded with traffic. Recording and control must not notice.", 15),
    ("Verdict",
     "Comparing every measurement with the example limits.", 5),
]
COMM_FAST_S = [3, 3, 6, 3, 2, 1]          # --fast durations
COMM_LIMITS = {"osc_mw": 5.0, "ramp_mw_s": 150.0}   # example limits for demonstration


def clamp(x, lo, hi):
    return lo if x < lo else hi if x > hi else x


# ---- DFT tables --------------------------------------------------------------
HANN = [0.5 - 0.5 * math.cos(2 * math.pi * n / (HIST_N - 1)) for n in range(HIST_N)]
HANN_SUM = sum(HANN)
COS_T = [[math.cos(2 * math.pi * 0.1 * (k + 1) * n * SIM_DT) for n in range(HIST_N)] for k in range(N_BINS)]
SIN_T = [[math.sin(2 * math.pi * 0.1 * (k + 1) * n * SIM_DT) for n in range(HIST_N)] for k in range(N_BINS)]


# ============================================================================
# Minimal WebSocket (RFC 6455) server side
# ============================================================================
def ws_frame(opcode, payload):
    n = len(payload)
    if n < 126:
        hdr = struct.pack("!BB", 0x80 | opcode, n)
    elif n < 65536:
        hdr = struct.pack("!BBH", 0x80 | opcode, 126, n)
    else:
        hdr = struct.pack("!BBQ", 0x80 | opcode, 127, n)
    return hdr + payload


class WSConn:
    def __init__(self, reader, writer, path):
        self.reader, self.writer, self.path = reader, writer, path
        self.closed = False
        self.rack = None  # Rack object for /ws/rack connections

    def send_raw(self, frame):
        if self.closed:
            return
        try:
            if self.writer.transport.get_write_buffer_size() > 4_000_000:
                self.close()  # hopelessly slow client
                return
            self.writer.write(frame)
        except Exception:
            self.closed = True

    def send(self, obj):
        text = obj if isinstance(obj, str) else json.dumps(obj, separators=(",", ":"))
        self.send_raw(ws_frame(1, text.encode()))

    def close(self):
        if not self.closed:
            self.closed = True
            try:
                self.writer.write(ws_frame(8, b""))
                self.writer.close()
            except Exception:
                pass

    async def recv(self):
        """Return next text message, or None when the connection ends."""
        buf = bytearray()
        try:
            while True:
                b0, b1 = await self.reader.readexactly(2)
                fin, op, masked, ln = b0 & 0x80, b0 & 0x0F, b1 & 0x80, b1 & 0x7F
                if ln == 126:
                    ln = struct.unpack("!H", await self.reader.readexactly(2))[0]
                elif ln == 127:
                    ln = struct.unpack("!Q", await self.reader.readexactly(8))[0]
                mask = await self.reader.readexactly(4) if masked else None
                payload = await self.reader.readexactly(ln) if ln else b""
                if mask and ln:
                    key = (mask * (ln // 4 + 1))[:ln]
                    payload = (int.from_bytes(payload, "big") ^ int.from_bytes(key, "big")).to_bytes(ln, "big")
                if op == 8:
                    return None
                if op == 9:
                    self.send_raw(ws_frame(10, payload))
                    continue
                if op == 10:
                    continue
                buf += payload
                if fin:
                    return buf.decode("utf-8", "replace")
        except (asyncio.IncompleteReadError, ConnectionError, OSError):
            return None


# ============================================================================
# COMTRADE generation (IEEE C37.111-2013, ASCII)
# ============================================================================
class Scenario:
    """Analytic description of an event, used to synthesize the record."""

    def __init__(self, kind, active, depth=1.0, dur_s=0.0, df=0.0, base_p=100.0, osc_amp=0.0,
                 osc_hz=0.833, dropped=False):
        self.kind, self.active, self.depth, self.dur_s, self.df = kind, active, depth, dur_s, df
        self.base_p, self.osc_amp, self.osc_hz, self.dropped = base_p, osc_amp, osc_hz, dropped

    def v(self, t):
        if self.kind != "SAG":
            return 1.0
        env = clamp(t / 0.004, 0, 1) - clamp((t - self.dur_s) / 0.004, 0, 1)
        return 1.0 - (1.0 - self.depth) * env

    def f(self, t):
        f = 60.0 + 0.0008 * self.osc_amp * math.sin(2 * math.pi * self.osc_hz * t + 1.0)
        if self.kind == "FREQ":
            f += self.df * (clamp(t / 0.15, 0, 1) - clamp((t - self.dur_s) / 0.5, 0, 1))
        return f

    def p(self, t):
        p = self.base_p + self.osc_amp * math.sin(2 * math.pi * self.osc_hz * t)
        if self.kind == "SAG" and self.dropped and 0.02 < t < self.dur_s + 2.0:
            p *= 0.12
        if self.kind == "SAG" and self.active and 0 < t < self.dur_s:
            p += 6.0  # ESS support shows as slightly less than commanded draw dip
        return p

    def rt(self, t):
        return 1 if (self.kind == "SAG" and self.active and -0.001 < t < self.dur_s + 1.0) else 0


def write_comtrade(base, sc, trig_dt):
    """Write base.cfg/base.dat. 0.5 s pre + 2.0 s post at 4800 Hz, trigger at t=0."""
    n_pre, n_post = int(PRE_S * FS_COMTRADE), int(POST_S * FS_COMTRADE)
    total = n_pre + n_post
    first_dt = trig_dt - timedelta(seconds=PRE_S)

    def stamp(d):
        return d.strftime("%d/%m/%Y,%H:%M:%S.") + "%06d" % d.microsecond

    ev_id = Path(base).name
    cfg = [
        "BALLAST,BL-MOCK-01,2013",
        "10,8A,2D",
        "1,VA,A,,kV,0.01,0,0,-32767,32767,1,1,P",
        "2,VB,B,,kV,0.01,0,0,-32767,32767,1,1,P",
        "3,VC,C,,kV,0.01,0,0,-32767,32767,1,1,P",
        "4,IA,A,,kA,0.00005,0,0,-32767,32767,1,1,P",
        "5,IB,B,,kA,0.00005,0,0,-32767,32767,1,1,P",
        "6,IC,C,,kA,0.00005,0,0,-32767,32767,1,1,P",
        "7,P,,,MW,0.01,0,0,-32767,32767,1,1,P",
        "8,F,,,Hz,0.0001,60,0,-32767,32767,1,1,P",
        "1,TRIG,,,0",
        "2,RT_ACTIVE,,,0",
        "60",
        "1",
        "%d,%d" % (FS_COMTRADE, total),
        stamp(first_dt),
        stamp(trig_dt),
        "ASCII",
        "1",
        "0,0",
        "0,0",
    ]
    with open(base + ".cfg", "w", newline="") as fh:
        fh.write("\r\n".join(cfg) + "\r\n")

    vpk = V_LL_KV / math.sqrt(3) * math.sqrt(2)
    w = 2 * math.pi * 60.0
    d120 = 2 * math.pi / 3
    lines = []
    for i in range(total):
        t = (i - n_pre) / FS_COMTRADE
        v, f, p = sc.v(t), sc.f(t), sc.p(t)
        ph = w * t
        ipk = math.sqrt(2) * p / (math.sqrt(3) * V_LL_KV * v)
        ia = [ipk * math.sin(ph - 0.2 - k * d120) for k in range(3)]
        va = [vpk * v * math.sin(ph - k * d120) for k in range(3)]
        row = [
            i + 1,
            int(round(i * 1e6 / FS_COMTRADE)),
            *(int(round(x / 0.01)) for x in va),
            *(int(round(x / 0.00005)) for x in ia),
            int(round(p / 0.01)),
            int(round((f - 60.0) / 0.0001)),
            1 if i >= n_pre else 0,
            sc.rt(t),
        ]
        lines.append(",".join(map(str, row)))
    with open(base + ".dat", "w", newline="") as fh:
        fh.write("\r\n".join(lines) + "\r\n")
    return ev_id


# ============================================================================
# Simulation
# ============================================================================
class Rack:
    def __init__(self, rid, src, name, ws=None):
        self.id, self.src, self.name, self.ws = rid, src, name, ws
        self.label = "RACK-%02d" % rid
        self.busy = False
        self.act = 0.0
        self.p_mw = IDLE_MW
        self.filler = 0.0
        self.offset_ms = 0
        self.online = True
        self.gone_at = None
        self.on_ups_until = 0.0
        self.on_on = self.on_off = 0.0
        self.step_n = 0

    def to_json(self, t):
        return {"id": self.id, "label": self.label, "src": self.src, "name": self.name,
                "busy": bool(self.busy and self.online), "p_mw": round(self.p_mw, 2),
                "filler": round(self.filler, 2), "offset_ms": int(self.offset_ms),
                "online": self.online, "on_ups": t < self.on_ups_until}


class Sim:
    def __init__(self, events_dir, sim_racks=5):
        self.events_dir = Path(events_dir)
        self.t = 0.0
        self.tick = 0
        self.mode = "ACTIVE"
        self.stress = False
        self.wcet = 38.0
        self.racks = {}               # id -> Rack
        self.step_n = 100
        self.next_step_t = 0.5
        self.ui_clients = set()
        self.quiet = True
        self.events = []              # list of dicts {id,ts,kind,detail,files}
        self.acked = set()
        self.event_seq = 0
        self.events_base = 0
        self.p_hist = deque([100.0] * HIST_N, maxlen=HIST_N)
        self.p_lp = 100.0
        self.ess = 0.0
        self.soc = 0.55
        self.v = 1.0
        self.f_dev = 0.0
        self.sag_start = self.sag_end = -1e9
        self.sag_depth = 1.0
        self.freq_end, self.freq_df = -1e9, 0.0
        self.stagger_until = 0.0
        self.rt_state = "NORMAL"
        self.osc_amp, self.osc_hz, self.osc_alarm = 0.0, 0.0, False
        self.spectrum = [0.0] * N_BINS
        self.last_osc_event = -1e9
        self.samples = 0
        self.ctl_ticks = 0
        self.last_telemetry = None
        self.p_grid = 100.0
        self.pending_tasks = set()
        self.fast = False
        self.p_prev = 100.0
        self.dp_hist = deque([0.0] * 40, maxlen=40)   # |dP/dt| samples over the last 1 s
        self.ramp_mw_s = 0.0
        self.score = {"bypass": self.empty_score(), "active": self.empty_score()}
        self.comm = None              # running test state
        self.comm_msg = None          # last "running" message (sent to late joiners)
        self.comm_done = {}           # last "done" message
        self.set_sim_racks(sim_racks)
        self.assign_offsets(notify=False)

    @staticmethod
    def empty_score():
        return {"osc_mw": None, "racks_dropped": None, "ramp_mw_s": None}

    # ---- fleet management ---------------------------------------------------
    def free_id(self):
        for i in range(MAX_RACKS):
            if i not in self.racks:
                return i
        return None

    def sim_count(self):
        return sum(1 for r in self.racks.values() if r.src == "sim")

    def set_sim_racks(self, count):
        count = int(clamp(count, 0, 12))
        phones = sum(1 for r in self.racks.values() if r.src == "phone")
        count = min(count, MAX_RACKS - phones)
        while self.sim_count() > count:
            rid = max(r.id for r in self.racks.values() if r.src == "sim")
            del self.racks[rid]
        while self.sim_count() < count:
            rid = self.free_id()
            if rid is None:
                break
            self.racks[rid] = Rack(rid, "sim", "Simulated rack")
        self.assign_offsets()

    def add_phone(self, name, ws):
        rid = self.free_id()
        if rid is None:  # evict a simulated rack to make room
            sims = [r.id for r in self.racks.values() if r.src == "sim"]
            if not sims:
                return None
            del self.racks[max(sims)]
            rid = self.free_id()
        rack = Rack(rid, "phone", name, ws)
        self.racks[rid] = rack
        self.assign_offsets()
        return rack

    def remove_phone(self, rack):
        rack.online = False
        rack.busy = False
        rack.ws = None
        rack.gone_at = self.t + 4.0

    def filler_cmd(self):
        return FILLER_ACTIVE if self.mode == "ACTIVE" else 0.0

    def assign_offsets(self, notify=True):
        live = sorted((r for r in self.racks.values() if r.online), key=lambda r: r.id)
        n = max(len(live), 1)
        for i, r in enumerate(live):
            r.offset_ms = int(i * STAGGER_SPAN_MS / n) if self.mode == "ACTIVE" else 0
            r.filler = self.filler_cmd()
        if notify:
            for r in live:
                if r.src == "phone" and r.ws:
                    r.ws.send(self.cmd_for(r))

    def cmd_for(self, r):
        return {"t": "cmd", "filler": r.filler, "offset_ms": r.offset_ms,
                "state": "FLOOR" if self.mode == "ACTIVE" else "FREE"}

    # ---- operator commands --------------------------------------------------
    def set_mode(self, mode):
        if mode not in ("ACTIVE", "BYPASS") or mode == self.mode:
            return
        self.mode = mode
        if mode == "ACTIVE":
            self.stagger_until = self.t + 3.0
        self.assign_offsets()

    def inject_sag(self, depth, dur_ms):
        depth, dur_ms = clamp(float(depth), 0.3, 0.98), clamp(float(dur_ms), 20, 5000)
        self.sag_start, self.sag_end, self.sag_depth = self.t, self.t + dur_ms / 1000.0, depth
        live = [r for r in self.racks.values() if r.online]
        dropped = 0
        if self.mode == "BYPASS" and depth < 0.8:
            dropped = len(live)
            for r in live:
                r.on_ups_until = self.sag_end + 2.0
        active = self.mode == "ACTIVE"
        detail = "V=%.2f pu for %d ms; %s; %d racks dropped" % (
            depth, dur_ms, "ride-through held" if active else "no ride-through", dropped)
        sc = Scenario("SAG", active, depth=depth, dur_s=dur_ms / 1000.0, base_p=self.p_lp,
                      osc_amp=self.osc_amp, osc_hz=self.osc_hz or 0.833, dropped=dropped > 0)
        self.schedule_event("SAG", detail, sc)
        return dropped

    def inject_freq(self, df, dur_ms):
        df, dur_ms = clamp(float(df), -1.0, 1.0), clamp(float(dur_ms), 100, 10000)
        self.freq_df, self.freq_end = df, self.t + dur_ms / 1000.0
        detail = "f=%.2f Hz for %d ms; mode %s; load held" % (60.0 + df, dur_ms, self.mode)
        sc = Scenario("FREQ", self.mode == "ACTIVE", df=df, dur_s=dur_ms / 1000.0, base_p=self.p_lp,
                      osc_amp=self.osc_amp, osc_hz=self.osc_hz or 0.833)
        self.schedule_event("FREQ", detail, sc)

    def schedule_event(self, kind, detail, sc):
        """Recorder finishes the record POST_S after the trigger, then announces it."""
        trig_dt = datetime.now(timezone.utc)
        self.event_seq += 1
        ev_id = "EV%04d" % self.event_seq
        task = asyncio.ensure_future(self._finish_event(ev_id, kind, detail, sc, trig_dt))
        self.pending_tasks.add(task)
        task.add_done_callback(self.pending_tasks.discard)

    async def _finish_event(self, ev_id, kind, detail, sc, trig_dt):
        await asyncio.sleep(POST_S)
        base = str(self.events_dir / ev_id)
        await asyncio.get_running_loop().run_in_executor(None, write_comtrade, base, sc, trig_dt)
        ev = {"id": ev_id, "ts": round(self.t * 1000.0, 1), "kind": kind, "detail": detail,
              "files": ["/events/%s.cfg" % ev_id, "/events/%s.dat" % ev_id]}
        self.events.append(ev)
        self.broadcast(dict(t="event", **ev))

    # ---- broadcasting -------------------------------------------------------
    def broadcast(self, obj):
        if not self.ui_clients:
            return
        frame = ws_frame(1, json.dumps(obj, separators=(",", ":")).encode())
        for ws in list(self.ui_clients):
            ws.send_raw(frame)

    # ---- physics / control step --------------------------------------------
    def step(self):
        self.t += SIM_DT
        t = self.t
        self.tick += 1
        active = self.mode == "ACTIVE"

        # training-step scheduler
        if t >= self.next_step_t:
            self.step_n += 1
            t0 = self.next_step_t
            self.next_step_t += STEP_PERIOD_MS / 1000.0
            for r in self.racks.values():
                if not r.online:
                    continue
                if r.src == "sim":
                    jit = random.uniform(-0.002, 0.002) if active else random.uniform(-0.012, 0.012)
                    r.on_on = t0 + (START_LEAD_MS + r.offset_ms) / 1000.0 + jit
                    r.on_off = r.on_on + WORK_MS / 1000.0
                    r.step_n = self.step_n
                elif r.ws:
                    r.ws.send({"t": "step", "n": self.step_n, "start_in_ms": START_LEAD_MS,
                               "work_ms": WORK_MS, "period_ms": STEP_PERIOD_MS, "filler": r.filler})
        if self.tick % 80 == 0:
            for r in self.racks.values():
                if r.src == "phone" and r.ws:
                    r.ws.send({"t": "ping", "sts": round(t * 1000.0, 1)})

        # racks
        total = 0.0
        for rid in [i for i, r in self.racks.items() if r.gone_at is not None and t > r.gone_at]:
            del self.racks[rid]
        for r in self.racks.values():
            if r.src == "sim":
                r.busy = r.on_on <= t < r.on_off
            dropped = t < r.on_ups_until or not r.online
            target = 1.0 if r.busy else r.filler
            r.act += (target - r.act) * 0.4
            r.p_mw = 0.0 if dropped else IDLE_MW + (BUSY_MW - IDLE_MW) * r.act
            if r.src == "phone" and not r.online:
                r.p_mw = 0.0
            total += r.p_mw

        # ride-through supervisor
        in_sag = self.sag_start <= t < self.sag_end
        if active and in_sag:
            self.rt_state = "HOLD"
        elif active and self.sag_end > 0 and t < self.sag_end + 1.0:
            self.rt_state = "RECOVER"
        elif active and t < self.stagger_until:
            self.rt_state = "STAGGER"
        else:
            self.rt_state = "NORMAL"

        # facility power, ESS
        p_raw = total + COOLING_MW + random.gauss(0, 0.05)
        self.p_lp += (p_raw - self.p_lp) * (SIM_DT / 3.0)
        ess_t = 0.0
        if active:
            ess_t = 0.9 * (p_raw - self.p_lp) + (14.0 if self.rt_state == "HOLD" else 0.0)
            if self.soc < 0.12:
                ess_t = min(ess_t, 0.0)
        ess_t = clamp(ess_t, -ESS_MAX_MW, ESS_MAX_MW)
        self.ess += clamp((ess_t - self.ess) * 0.6, -ESS_SLEW_MW, ESS_SLEW_MW)   # inverter slew limit
        self.soc = clamp(self.soc - self.ess * SIM_DT / 3600.0 / ESS_MWH + (0.55 - self.soc) * 0.0004 * SIM_DT, 0.05, 0.98)
        p_grid = p_raw - self.ess
        self.p_grid = p_grid
        self.p_hist.append(p_grid)
        self.dp_hist.append(abs(p_grid - self.p_prev) / SIM_DT)
        self.p_prev = p_grid
        self.ramp_mw_s = max(self.dp_hist)

        # voltage / frequency (modeled: facility swings leak into the PCC)
        self.v += ((self.sag_depth if in_sag else 1.0) - self.v) * 0.6
        v_pu = self.v - 0.00012 * (p_grid - self.p_lp) + random.gauss(0, 0.0004)
        df_t = self.freq_df if t < self.freq_end else 0.0
        self.f_dev += (df_t - self.f_dev) * 0.15
        f_hz = 60.0 + self.f_dev - 0.0009 * (p_grid - self.p_lp) + random.gauss(0, 0.0015)

        self.samples += int(4800 * SIM_DT)
        self.ctl_ticks += int(1000 * SIM_DT)

        if random.random() < 0.002:
            self.wcet = max(self.wcet, 38.0 + random.uniform(0, 4))
        if self.tick % 2 == 0:
            tel = {"t": "telemetry", "ts": round(t * 1000.0, 1),
                   "p_mw": round(p_grid, 2), "v_pu": round(v_pu, 4), "f_hz": round(f_hz, 4),
                   "ess_mw": round(self.ess, 2), "soc": round(self.soc, 3),
                   "osc_amp_mw": round(self.osc_amp, 2), "osc_hz": round(self.osc_hz, 2),
                   "osc_alarm": self.osc_alarm, "mode": self.mode, "rt_state": self.rt_state,
                   "racks": [r.to_json(t) for r in sorted(self.racks.values(), key=lambda r: r.id)],
                   "counters": {"samples": self.samples, "lost": 0, "ctl_ticks": self.ctl_ticks,
                                "ctl_missed": 0, "events": self.events_base + len(self.events)},
                   "ctl_exec_us": round(3.0 + random.uniform(0, 0.6) + (0.2 if self.stress else 0), 2),
                   "ctl_wcet_us": round(self.wcet, 1), "stress": self.stress,
                   "ramp_mw_s": round(self.ramp_mw_s, 1), "score": self.score,
                   "sched": {"plant": "FIFO 40 cpumask 0x1", "rec": "FIFO 50 cpumask 0x2",
                             "ctl": "FIFO 30 cpumask 0x4", "ops": "SPORADIC 10"}}
            self.last_telemetry = tel
            if not self.quiet:
                self.broadcast(tel)

        self.comm_tick()

        if self.tick % 40 == 0:
            self.update_spectrum()
            if not self.quiet:
                self.broadcast({"t": "spectrum", "f0": 0.1, "df": 0.1,
                                "amp": [round(a, 3) for a in self.spectrum], "window_s": 20})
                self.broadcast(self.wave_msg(v_pu))

    def wave_msg(self, v_pu):
        n = 160  # two cycles at 4800 Hz
        vpk = V_LL_KV / math.sqrt(3) * math.sqrt(2) * v_pu
        ipk = math.sqrt(2) * self.p_grid / (math.sqrt(3) * V_LL_KV * max(v_pu, 0.2))
        ph0 = 2 * math.pi * 60.0 * self.t
        va, ia = [], []
        for i in range(n):
            ph = ph0 + 2 * math.pi * 60.0 * i / FS_COMTRADE
            va.append(round(vpk * math.sin(ph), 2))
            ia.append(round(ipk * math.sin(ph - 0.2), 4))
        return {"t": "wave", "fs": FS_COMTRADE, "va": va, "ia": ia}

    def update_spectrum(self):
        xs = list(self.p_hist)
        mean = sum(xs) / len(xs)
        xw = [(x - mean) * w for x, w in zip(xs, HANN)]
        amps = [2.0 * math.hypot(sum(map(mul, xw, COS_T[k])), sum(map(mul, xw, SIN_T[k]))) / HANN_SUM
                for k in range(N_BINS)]
        self.spectrum = amps
        i = max(range(1, N_BINS - 1), key=lambda k: amps[k])  # skip the 0.1 Hz bin
        a, b, c = amps[i - 1], amps[i], amps[i + 1]
        den = a - 2 * b + c
        delta = 0.5 * (a - c) / den if abs(den) > 1e-9 else 0.0
        self.osc_hz = (i + 1 + delta) * 0.1
        self.osc_amp = b - 0.25 * (a - c) * delta
        if not self.osc_alarm and self.osc_amp > 8.0:
            self.osc_alarm = True
            if self.t - self.last_osc_event > 30.0 and not self.quiet:
                self.last_osc_event = self.t
                sc = Scenario("OSC", self.mode == "ACTIVE", base_p=self.p_lp, osc_amp=self.osc_amp, osc_hz=self.osc_hz)
                self.schedule_event("OSC", "Oscillation %.2f Hz, %.1f MW amplitude; mode %s" %
                                    (self.osc_hz, self.osc_amp, self.mode), sc)
        elif self.osc_alarm and self.osc_amp < 5.0:
            self.osc_alarm = False

    # ---- commissioning test --------------------------------------------------
    def osc_window(self, secs):
        """Oscillation amplitude: half the peak-to-peak of facility power over the last `secs`."""
        xs = list(self.p_hist)[-max(2, int(secs / SIM_DT)):]
        return (max(xs) - min(xs)) / 2.0

    def comm_running_msg(self, remaining=None):
        c = self.comm
        title, caption = ("Starting", "Preparing the facility for the test.") if c["phase"] == 0 else c["texts"][c["phase"] - 1]
        left = max(0.0, c["end"] - self.t) if remaining is None else remaining
        return {"t": "commission", "status": "running", "phase": c["phase"], "phases": len(c["durs"]),
                "title": title, "caption": caption, "t_left": round(left, 1)}

    def comm_send_running(self):
        self.comm_msg = self.comm_running_msg()
        self.broadcast(self.comm_msg)

    def comm_start(self):
        if self.comm:
            return
        durs = COMM_FAST_S if self.fast else [p[2] for p in COMM_PHASES]
        self.score = {"bypass": self.empty_score(), "active": self.empty_score()}
        self.comm = {"phase": 0, "t0": self.t, "end": self.t + (0.3 if self.fast else 1.0), "durs": durs,
                     "texts": [(p[0], p[1]) for p in COMM_PHASES], "prev_mode": self.mode, "prev_stress": self.stress,
                     "seq0": self.event_seq, "sag_done": False, "ramp": 0.0, "dropped": {}, "ramp_by": {}, "osc": {}}
        self.comm_send_running()

    def comm_finish(self, status):
        c, self.comm = self.comm, None
        self.stress = c["prev_stress"]
        self.set_mode(c["prev_mode"])
        self.comm_msg = None
        return c

    def comm_stop(self):
        if not self.comm:
            return
        self.comm_finish("stopped")
        self.broadcast({"t": "commission", "status": "stopped"})

    def comm_enter(self, k):
        c = self.comm
        c["phase"], c["t0"] = k, self.t
        c["end"] = self.t + c["durs"][k - 1]
        c["sag_done"], c["ramp"] = False, 0.0
        if k == 1:
            self.set_mode("BYPASS")
        elif k == 3:
            self.set_mode("ACTIVE")
        elif k == 5:
            self.stress = True
        elif k == 6:
            self.stress = False
            self.comm_verdict()
        self.comm_send_running()

    def comm_tick(self):
        c = self.comm
        if not c:
            return
        t, k = self.t, c["phase"]
        dur = c["end"] - c["t0"]
        if k in (1, 3):                    # steady-state phases: peak ramp over the measurement window only
            if t >= c["end"] - min(4.0, 0.6 * dur):
                c["ramp"] = max(c["ramp"], self.ramp_mw_s)
        elif k in (2, 4):
            c["ramp"] = max(c["ramp"], self.ramp_mw_s)
            if not c["sag_done"] and t >= c["t0"] + (0.3 if self.fast else 1.0):
                c["sag_done"] = True
                c["dropped"][k] = self.inject_sag(0.7, 200)
        if t >= c["end"]:
            side = "bypass" if k in (1, 2) else "active"
            if k in (1, 3):
                self.score[side]["osc_mw"] = round(self.osc_window(min(2.4, dur)), 1)
            if k in (2, 4):
                self.score[side]["racks_dropped"] = c["dropped"].get(k, 0)
            if k in (1, 2, 3, 4):
                prev = c["ramp_by"].get(side, 0.0)
                c["ramp_by"][side] = max(prev, c["ramp"])
                self.score[side]["ramp_mw_s"] = round(c["ramp_by"][side])
            if k == 6:
                msg = c["done"]
                self.comm_finish("done")
                self.comm_done = msg
                self.broadcast(msg)
            else:
                self.comm_enter(k + 1)
        elif self.tick % 20 == 0:          # ~2 Hz progress
            self.comm_send_running()

    def comm_verdict(self):
        c = self.comm
        b, a = self.score["bypass"], self.score["active"]
        new = [e for e in self.events if int(e["id"][2:]) > c["seq0"]]
        sags = [e for e in new if e["kind"] == "SAG"]
        def drop(was, now):
            return "-%d%%" % round(100.0 * (was - now) / was) if was and now < was else "n/a"
        lost, missed = 0, 0                # the mock never loses samples or misses control deadlines
        results = [
            {"id": "C1", "name": "Forced oscillation (Ballast ON)", "limit": "<= %.1f MW" % COMM_LIMITS["osc_mw"],
             "measured": "%.1f MW (was %.1f MW, %s)" % (a["osc_mw"], b["osc_mw"], drop(b["osc_mw"], a["osc_mw"])),
             "pass": a["osc_mw"] <= COMM_LIMITS["osc_mw"]},
            {"id": "C2", "name": "Ride-through on 0.7 pu sag", "limit": "0 racks dropped",
             "measured": "%d racks dropped (was %d)" % (a["racks_dropped"], b["racks_dropped"]),
             "pass": a["racks_dropped"] == 0},
            {"id": "C3", "name": "Ramp rate (99th pct, 50 ms), Ballast ON", "limit": "<= %d MW/s" % COMM_LIMITS["ramp_mw_s"],
             "measured": "%d MW/s (was %d MW/s, %s)" % (a["ramp_mw_s"], b["ramp_mw_s"], drop(b["ramp_mw_s"], a["ramp_mw_s"])),
             "pass": a["ramp_mw_s"] <= COMM_LIMITS["ramp_mw_s"]},
            {"id": "C4", "name": "Disturbance records captured", "limit": ">= 2 COMTRADE",
             "measured": "%d COMTRADE record%s written" % (len(sags), "" if len(sags) == 1 else "s"),
             "pass": len(sags) >= 2},
            {"id": "C5", "name": "1 kHz control loop isolated from gateway stress", "limit": "stress >= baseline - 5 pts",
             "measured": "%.1f%% of ticks on time under stress vs %.1f%% baseline (mock)" % (100.0 - missed * 0.01, 100.0),
             "pass": missed <= 500},
            {"id": "C6", "name": "Gateway priority escalation", "limit": "refused",
             "measured": "refused (EPERM) (mock)", "pass": True},
        ]
        c["done"] = {"t": "commission", "status": "done",
                     "verdict": "PASS" if all(r["pass"] for r in results) else "FAIL",
                     "ts": int(time.time() * 1000), "results": results,
                     "evidence": ["/events/%s.cfg" % e["id"] for e in new][:6]}

    def warm_up(self, seconds=30.0):
        for _ in range(int(seconds / SIM_DT)):
            self.step()
        self.quiet = False
        self.events_base = 0


# ============================================================================
# HTTP / WS server
# ============================================================================
class Server:
    def __init__(self, sim, web_dir, events_dir):
        self.sim, self.web_dir, self.events_dir = sim, Path(web_dir).resolve(), Path(events_dir)

    async def handle(self, reader, writer):
        try:
            line = await asyncio.wait_for(reader.readline(), 15)
            if not line:
                return
            parts = line.decode("latin1").split()
            if len(parts) < 2:
                return
            method, target = parts[0], parts[1]
            headers = {}
            while True:
                h = await asyncio.wait_for(reader.readline(), 15)
                if h in (b"\r\n", b"\n", b""):
                    break
                k, _, v = h.decode("latin1").partition(":")
                headers[k.strip().lower()] = v.strip()
            path = unquote(urlsplit(target).path)
            if headers.get("upgrade", "").lower() == "websocket" and path in ("/ws/ui", "/ws/rack"):
                await self.websocket(reader, writer, path, headers)
            else:
                await self.http(writer, method, path)
        except (asyncio.TimeoutError, ConnectionError, OSError, asyncio.IncompleteReadError):
            pass
        finally:
            try:
                writer.close()
            except Exception:
                pass

    # ---- HTTP ---------------------------------------------------------------
    async def http(self, writer, method, path):
        def respond(status, body=b"", ctype="text/plain; charset=utf-8", extra=""):
            head = "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %d\r\nCache-Control: no-cache\r\n" \
                   "Access-Control-Allow-Origin: *\r\nConnection: close\r\n%s\r\n" % (status, ctype, len(body), extra)
            writer.write(head.encode() + (b"" if method == "HEAD" else body))

        if method not in ("GET", "HEAD"):
            respond("405 Method Not Allowed", b"method not allowed")
        elif path == "/":
            respond("302 Found", b"", extra="Location: /wall.html\r\n")
        elif path in ("/events", "/events/"):
            lst = [{"id": e["id"], "ts": e["ts"], "kind": e["kind"], "detail": e["detail"]} for e in self.sim.events]
            respond("200 OK", json.dumps(lst).encode(), "application/json")
        elif re.fullmatch(r"/events/EV\d{4}\.(cfg|dat)", path):
            f = self.events_dir / path.split("/")[-1]
            if f.is_file():
                respond("200 OK", f.read_bytes(), "text/plain; charset=utf-8")
            else:
                respond("404 Not Found", b"no such event file")
        elif path == "/commissioning.json":
            respond("200 OK", json.dumps(self.sim.comm_done or {}).encode(), "application/json")
        elif path == "/api/status":
            respond("200 OK", json.dumps(self.sim.last_telemetry or {}).encode(), "application/json")
        else:
            f = (self.web_dir / path.lstrip("/")).resolve()
            if self.web_dir in f.parents and f.is_file():
                ctype = mimetypes.guess_type(str(f))[0] or "application/octet-stream"
                if ctype.startswith("text/") or ctype in ("application/javascript", "application/json"):
                    ctype += "; charset=utf-8"
                respond("200 OK", f.read_bytes(), ctype)
            else:
                respond("404 Not Found", b"not found")
        await writer.drain()

    # ---- WebSocket ----------------------------------------------------------
    async def websocket(self, reader, writer, path, headers):
        key = headers.get("sec-websocket-key", "")
        accept = base64.b64encode(hashlib.sha1((key + WS_GUID).encode()).digest()).decode()
        writer.write(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Accept: %s\r\n\r\n" % accept).encode())
        await writer.drain()
        ws = WSConn(reader, writer, path)
        try:
            if path == "/ws/ui":
                await self.ui_session(ws)
            else:
                await self.rack_session(ws)
        finally:
            ws.close()

    async def ui_session(self, ws):
        sim = self.sim
        sim.ui_clients.add(ws)
        try:
            if sim.comm_msg:
                ws.send(sim.comm_msg)
            if sim.last_telemetry:
                ws.send(sim.last_telemetry)
                ws.send({"t": "spectrum", "f0": 0.1, "df": 0.1, "amp": [round(a, 3) for a in sim.spectrum], "window_s": 20})
            while True:
                text = await ws.recv()
                if text is None:
                    break
                try:
                    m = json.loads(text)
                except ValueError:
                    continue
                self.ui_command(m)
        finally:
            sim.ui_clients.discard(ws)

    def ui_command(self, m):
        sim, t = self.sim, m.get("t")
        try:
            if t == "commission":
                if m.get("action") == "start":
                    sim.comm_start()
                elif m.get("action") == "stop":
                    sim.comm_stop()
            elif sim.comm and t in ("set_mode", "inject", "stress", "sim_racks"):
                pass                           # manual controls are locked while the test runs
            elif t == "set_mode":
                sim.set_mode(str(m.get("mode", "")).upper())
            elif t == "inject":
                if m.get("kind") == "sag":
                    sim.inject_sag(m.get("depth_pu", 0.7), m.get("dur_ms", 200))
                elif m.get("kind") == "freq":
                    sim.inject_freq(m.get("df_hz", -0.2), m.get("dur_ms", 3000))
            elif t == "stress":
                sim.stress = bool(m.get("on"))
            elif t == "ack":
                sim.acked.add(str(m.get("id")))
            elif t == "sim_racks":
                sim.set_sim_racks(int(m.get("count", 0)))
        except (TypeError, ValueError):
            pass

    async def rack_session(self, ws):
        sim, rack = self.sim, None
        try:
            while True:
                text = await ws.recv()
                if text is None:
                    break
                try:
                    m = json.loads(text)
                except ValueError:
                    continue
                t = m.get("t")
                if t == "hello" and rack is None:
                    rack = sim.add_phone(str(m.get("name", "Phone"))[:31], ws)
                    if rack is None:
                        ws.close()
                        return
                    ws.rack = rack
                    ws.send({"t": "welcome", "rack": rack.id, "label": rack.label})
                    ws.send(sim.cmd_for(rack))
                elif t == "busy" and rack is not None:
                    rack.busy = bool(m.get("on"))
                    rack.step_n = int(m.get("n", rack.step_n))
                elif t == "pong":
                    pass  # clock offset estimate (cts - sts) would be derived here
        finally:
            if rack is not None:
                sim.remove_phone(rack)


async def sim_loop(sim, t_start):
    real0 = time.monotonic()
    while True:
        now = time.monotonic() - real0 + t_start
        if now - sim.t > 2.0:  # fell far behind (suspend); resync
            sim.t = now - SIM_DT
        while sim.t + SIM_DT <= now:
            sim.step()
        await asyncio.sleep(max(0.002, sim.t + SIM_DT - (time.monotonic() - real0 + t_start)))


async def main_async(args):
    events_dir = Path(tempfile.mkdtemp(prefix="ballast_events_"))
    sim = Sim(events_dir, args.sim_racks)
    sim.fast = args.fast or os.environ.get("BALLAST_MOCK_FAST", "") not in ("", "0")
    t0 = time.monotonic()
    sim.warm_up(30.0)
    server = Server(sim, args.web, events_dir)
    srv = await asyncio.start_server(server.handle, args.host, args.port)
    print("Ballast mock ops: http://%s:%d/  (wall.html, console.html, rack.html)" %
          ("localhost" if args.host in ("0.0.0.0", "::") else args.host, args.port), flush=True)
    print("web dir: %s   events dir: %s   warm-up %.2fs" % (args.web, events_dir, time.monotonic() - t0), flush=True)
    async with srv:
        await sim_loop(sim, sim.t)


def main():
    ap = argparse.ArgumentParser(description="Ballast mock ops server (stdlib only)")
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--sim-racks", type=int, default=5, help="initial simulated racks (0-12)")
    ap.add_argument("--fast", action="store_true",
                    help="shorten the commissioning test phases (also BALLAST_MOCK_FAST=1) for CI")
    ap.add_argument("--web", default=str(Path(__file__).resolve().parent.parent / "web"))
    args = ap.parse_args()
    try:
        asyncio.run(main_async(args))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
