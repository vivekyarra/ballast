#!/usr/bin/env python3
"""
Ballast event analyst: turns a COMTRADE disturbance record (IEEE C37.111-2013 ASCII
.cfg + .dat, as written by target/dsp/comtrade.c) into a NERC-style plain-language
event report in Markdown.  Python standard library only.

  python3 tools/event_analyst.py EV0003 --dir /tmp/ballast/events
  python3 tools/event_analyst.py /tmp/ballast/events/EV0003.cfg
  python3 tools/event_analyst.py --all --dir /tmp/ballast/events

The numbers and the classification come from explicit rules (see classify()).
If ANTHROPIC_API_KEY is set, an optional LLM narrative built ONLY from the computed
measurements is appended under its own heading; the rule-based report is complete without it.
The grid in this system is simulated; reports say so.
"""
import argparse
import json
import math
import os
import sys
import urllib.request
from datetime import datetime, timedelta

V_LL_NOM_KV = 230.0
V_PH_NOM_KV = V_LL_NOM_KV / math.sqrt(3.0)   # phase-to-ground RMS at 1.0 pu
SAG_PU = 0.90                                # below this the event counts as a sag
FREQ_EVENT_HZ = 0.05                         # |df| at or above this = frequency event
OSC_BAND = (0.1, 5.0)
MODEL = "claude-sonnet-5-5"


# --------------------------------------------------------------------------
# COMTRADE parsing
# --------------------------------------------------------------------------
class Record:
    pass


def parse_ts(s):
    """'dd/mm/yyyy,hh:mm:ss.ffffff' -> datetime (UTC, naive) or None."""
    try:
        d, t = s.strip().split(",", 1)
        dd, mm, yy = d.split("/")
        hh, mi, ss = t.split(":")
        sec, _, frac = ss.partition(".")
        us = int((frac + "000000")[:6]) if frac else 0
        return datetime(int(yy), int(mm), int(dd), int(hh), int(mi), int(sec)) + timedelta(microseconds=us)
    except Exception:
        return None


def read_comtrade(cfg_path):
    with open(cfg_path, "r", errors="replace") as f:
        L = [l.strip() for l in f.read().splitlines() if l.strip() != ""]
    r = Record()
    head = L[0].split(",")
    r.station = head[0]
    r.device = head[1] if len(head) > 1 else ""
    r.rev = head[2] if len(head) > 2 else "1999"
    cnt = L[1].split(",")
    nA = int(cnt[1].upper().rstrip("A"))
    nD = int(cnt[2].upper().rstrip("D"))
    r.an = []   # (name, unit, a, b)
    for i in range(nA):
        p = L[2 + i].split(",")
        r.an.append((p[1].strip(), p[4].strip(), float(p[5]), float(p[6])))
    r.dg = [L[2 + nA + i].split(",")[1].strip() for i in range(nD)]
    k = 2 + nA + nD
    r.f_nom = float(L[k])
    nrates = int(L[k + 1])
    rate = L[k + 2].split(",")
    r.fs = float(rate[0])
    r.endsamp = int(rate[1]) if len(rate) > 1 else 0
    k += 2 + max(nrates, 1)
    r.t_start = parse_ts(L[k])
    r.t_trig = parse_ts(L[k + 1])
    r.fmt = L[k + 2].upper() if len(L) > k + 2 else "ASCII"
    if r.fmt != "ASCII":
        raise ValueError("only ASCII COMTRADE is supported (got %s)" % r.fmt)
    dat = os.path.splitext(cfg_path)[0] + ".dat"
    cols = [[] for _ in range(nA)]
    dcols = [[] for _ in range(nD)]
    ts = []
    with open(dat, "r", errors="replace") as f:
        for line in f:
            p = line.strip().split(",")
            if len(p) < 2 + nA + nD:
                continue
            try:
                ts.append(float(p[1]))
                for i in range(nA):
                    cols[i].append(r.an[i][2] * float(p[2 + i]) + r.an[i][3])
                for i in range(nD):
                    dcols[i].append(int(p[2 + nA + i]))
            except ValueError:
                continue
    if len(ts) < 2 * int(r.fs / r.f_nom):
        raise ValueError("record too short (%d samples)" % len(ts))
    r.n = len(ts)
    r.a = {r.an[i][0].upper(): cols[i] for i in range(nA)}
    r.d = {r.dg[i].upper(): dcols[i] for i in range(nD)}
    # time axis from the sample index (robust to a zero timestamp column), seconds from record start
    r.t = [i / r.fs for i in range(r.n)]
    trig = None
    if r.t_start and r.t_trig:
        trig = (r.t_trig - r.t_start).total_seconds()
    if (trig is None or not (0 <= trig <= r.t[-1])) and "TRIG" in r.d:
        trig = next((r.t[i] for i, v in enumerate(r.d["TRIG"]) if v), None)
    r.trig = trig if trig is not None else 0.5
    return r


# --------------------------------------------------------------------------
# Measurements
# --------------------------------------------------------------------------
def centered_rms(x, w):
    """RMS over a window of w samples centred on each sample (edges: shrunken window)."""
    n = len(x)
    cs = [0.0] * (n + 1)
    for i, v in enumerate(x):
        cs[i + 1] = cs[i] + v * v
    h = w // 2
    out = []
    for i in range(n):
        lo, hi = max(0, i - h), min(n, i - h + w)
        lo = max(0, min(lo, hi - 1))
        out.append(math.sqrt((cs[hi] - cs[lo]) / (hi - lo)))
    return out


def median(xs):
    s = sorted(xs)
    return s[len(s) // 2] if s else 0.0


def moving_mean(x, w):
    n = len(x)
    cs = [0.0] * (n + 1)
    for i, v in enumerate(x):
        cs[i + 1] = cs[i] + v
    out = []
    for i in range(n):
        lo, hi = max(0, i - w // 2), min(n, i - w // 2 + w)
        out.append((cs[hi] - cs[lo]) / max(hi - lo, 1))
    return out


def dominant_oscillation(p, fs):
    """Dominant oscillation of P in 0.1-5 Hz. Decimate to 100 Hz, remove mean and linear trend,
    Hann window, direct DFT on a 0.05 Hz grid. Returns (freq_hz, amplitude_mw_peak)."""
    m = max(1, int(round(fs / 100.0)))
    nb = len(p) // m
    x = [sum(p[i * m:(i + 1) * m]) / m for i in range(nb)]
    fd = fs / m
    n = len(x)
    if n < 16:
        return 0.0, 0.0
    tm, xm = (n - 1) / 2.0, sum(x) / n
    den = sum((i - tm) ** 2 for i in range(n))
    slope = sum((i - tm) * (x[i] - xm) for i in range(n)) / den if den else 0.0
    x = [x[i] - xm - slope * (i - tm) for i in range(n)]
    w = [0.5 - 0.5 * math.cos(2 * math.pi * i / (n - 1)) for i in range(n)]
    ws = sum(w)
    xw = [a * b for a, b in zip(x, w)]
    best_f, best_a = 0.0, 0.0
    f = OSC_BAND[0]
    while f <= OSC_BAND[1] + 1e-9:
        c = [math.cos(2 * math.pi * f * i / fd) for i in range(n)]
        s = [math.sin(2 * math.pi * f * i / fd) for i in range(n)]
        re = sum(a * b for a, b in zip(xw, c))
        im = sum(a * b for a, b in zip(xw, s))
        amp = 2.0 * math.hypot(re, im) / ws
        if amp > best_a:
            best_f, best_a = f, amp
        f += 0.05
    return round(best_f, 2), best_a


def runs_below(flags):
    """Longest contiguous run of True -> (start_idx, end_idx_exclusive) or None."""
    best, i, n = None, 0, len(flags)
    while i < n:
        if flags[i]:
            j = i
            while j < n and flags[j]:
                j += 1
            if best is None or j - i > best[1] - best[0]:
                best = (i, j)
            i = j
        else:
            i += 1
    return best


def analyze(r):
    m = {}
    fs, n = r.fs, r.n
    cyc = int(round(fs / r.f_nom))
    t, trig = r.t, r.trig
    i_trig = min(n - 1, max(0, int(round(trig * fs))))
    for ch in ("VA", "VB", "VC", "P", "F"):
        if ch not in r.a:
            raise ValueError("record has no %s channel" % ch)

    # voltage: mean of the three centred one-cycle phase RMS values, per unit of 230 kV LL
    rms = [centered_rms(r.a[c], cyc) for c in ("VA", "VB", "VC")]
    vpu = [(rms[0][i] + rms[1][i] + rms[2][i]) / 3.0 / V_PH_NOM_KV for i in range(n)]
    pre_hi = max(cyc * 2, i_trig - cyc)
    pre_lo = min(cyc, pre_hi - 1)
    pre = vpu[pre_lo:pre_hi] or vpu[:cyc]
    m["v_pre_pu"] = median(pre)
    post_lo = i_trig
    i_min = min(range(post_lo, n), key=lambda i: vpu[i])
    m["v_min_pu"] = vpu[i_min]
    m["v_min_t"] = t[i_min] - trig
    m["sag_depth_pu"] = max(0.0, 1.0 - m["v_min_pu"])
    seg = runs_below([v < SAG_PU for v in vpu])
    if seg:
        m["sag_t0"], m["sag_t1"] = t[seg[0]] - trig, t[seg[1] - 1] - trig
        m["sag_dur_ms"] = (seg[1] - seg[0]) / fs * 1000.0
    else:
        m["sag_t0"] = m["sag_t1"] = None
        m["sag_dur_ms"] = 0.0
    m["v_end_pu"] = median(vpu[-cyc * 2:-cyc // 2]) if n > cyc * 3 else vpu[-1]

    # frequency
    f_s = moving_mean(r.a["F"], max(1, int(0.05 * fs)))
    f_pre = median(f_s[pre_lo:pre_hi])
    m["f_pre_hz"] = f_pre
    j = max(range(i_trig, n), key=lambda i: abs(f_s[i] - f_pre))
    m["f_peak_hz"] = f_s[j]
    m["f_dev_hz"] = f_s[j] - f_pre
    m["f_peak_t"] = t[j] - trig
    m["f_min_hz"], m["f_max_hz"] = min(f_s[i_trig:]), max(f_s[i_trig:])

    # grid draw
    P = r.a["P"]
    m["p_pre_mw"] = median(P[pre_lo:pre_hi])
    m["p_end_mw"] = median(P[-int(fs):]) if n > fs * 1.2 else median(P[-cyc * 4:])
    m["p_min_mw"] = min(P[i_trig:])
    m["p_max_mw"] = max(P[i_trig:])
    m["load_lost_mw"] = max(0.0, m["p_pre_mw"] - m["p_end_mw"])
    m["load_lost_pct"] = 100.0 * m["load_lost_mw"] / m["p_pre_mw"] if m["p_pre_mw"] > 1e-6 else 0.0
    m["load_lost"] = m["load_lost_mw"] > max(5.0, 0.10 * m["p_pre_mw"])

    # ride-through
    rt = r.d.get("RT_ACTIVE")
    m["rt_available"] = rt is not None
    on = [i for i, v in enumerate(rt or []) if v]
    m["rt_active"] = bool(on)
    m["rt_t0"] = t[on[0]] - trig if on else None
    m["rt_t1"] = t[on[-1]] - trig if on else None

    # oscillation
    f_osc, a_osc = dominant_oscillation(P, fs)
    m["osc_hz"], m["osc_amp_mw"] = f_osc, a_osc
    m["osc_thresh_mw"] = max(3.0, 0.04 * abs(sum(P) / n))
    m["record_s"] = n / fs
    m["trig_s"] = trig
    m["fs"] = fs
    m["n"] = n
    return m


# --------------------------------------------------------------------------
# Classification (explicit rules, evaluated in order)
# --------------------------------------------------------------------------
def classify(m):
    """
    R1 SAG:  minimum voltage < 0.90 pu for >= 8 ms.
        R1a load lost (grid draw at end of record down by > max(5 MW, 10 %))  -> VOLTAGE SAG WITH LOAD LOSS
        R1b otherwise                                                        -> VOLTAGE SAG RIDDEN THROUGH
    R2 FREQ: |frequency deviation| >= 0.05 Hz after the trigger              -> FREQUENCY EVENT
    R3 OSC:  dominant P oscillation 0.1-5 Hz with amplitude >= max(3 MW, 4 % of mean P) -> FORCED OSCILLATION
    R4 otherwise                                                              -> NO SIGNIFICANT DISTURBANCE
    """
    if m["sag_dur_ms"] >= 8.0 and m["v_min_pu"] < SAG_PU:
        return "VOLTAGE SAG WITH LOAD LOSS" if m["load_lost"] else "VOLTAGE SAG RIDDEN THROUGH"
    if abs(m["f_dev_hz"]) >= FREQ_EVENT_HZ:
        return "FREQUENCY EVENT"
    if m["osc_amp_mw"] >= m["osc_thresh_mw"]:
        return "FORCED OSCILLATION"
    return "NO SIGNIFICANT DISTURBANCE"


# --------------------------------------------------------------------------
# Report
# --------------------------------------------------------------------------
def fmt_t(x):
    return "n/a" if x is None else "%+.3f s" % x


def build_report(ev_id, r, m, cls, info=None):
    info = info or {}
    o = []
    A = o.append
    when = r.t_trig.strftime("%Y-%m-%d %H:%M:%S UTC") if r.t_trig else "unknown time"
    A("# Event report %s: %s" % (ev_id, cls.title()))
    A("")
    A("> **Simulated grid.** The voltages, currents and frequencies in this record come from Ballast's plant "
      "model (a hardware-in-the-loop stand-in), not from a real utility. Ballast is a prototype controller, "
      "not a certified device. This report is generated by explicit rules from the recorded samples.")
    A("")
    A("## Headline")
    if cls == "VOLTAGE SAG WITH LOAD LOSS":
        A("Voltage fell to **%.2f pu** for **%.0f ms** and the facility **lost %.1f MW (%.0f %%)** of its grid draw. "
          "Ride-through was %s." % (m["v_min_pu"], m["sag_dur_ms"], m["load_lost_mw"], m["load_lost_pct"],
                                    "active but did not prevent the loss" if m["rt_active"] else "not active"))
    elif cls == "VOLTAGE SAG RIDDEN THROUGH":
        A("Voltage fell to **%.2f pu** for **%.0f ms**; the facility **kept its load** (%.1f MW before, %.1f MW after). "
          "Ride-through was %s." % (m["v_min_pu"], m["sag_dur_ms"], m["p_pre_mw"], m["p_end_mw"],
                                    "active" if m["rt_active"] else "not flagged in the record"))
    elif cls == "FREQUENCY EVENT":
        A("Frequency moved **%+.3f Hz** (to %.3f Hz) with no significant voltage sag; load changed by %.1f MW."
          % (m["f_dev_hz"], m["f_peak_hz"], m["p_end_mw"] - m["p_pre_mw"]))
    elif cls == "FORCED OSCILLATION":
        A("Facility power oscillated at **%.2f Hz** with **%.1f MW** peak amplitude (about %.0f %% of mean draw), "
          "consistent with synchronized training steps driving the grid connection."
          % (m["osc_hz"], m["osc_amp_mw"], 100 * m["osc_amp_mw"] / max(m["p_pre_mw"], 1e-6)))
    else:
        A("The recorder triggered but no voltage, frequency or power criterion was exceeded.")
    if info.get("detail"):
        A("")
        A("Controller log line: `%s`" % info["detail"])
    A("")
    A("## Timeline (relative to trigger, %s)" % when)
    tl = [(-r.trig, "Record starts (pre-trigger history)"), (0.0, "Recorder trigger")]
    if m["sag_t0"] is not None:
        tl.append((m["sag_t0"], "Voltage drops below %.2f pu" % SAG_PU))
        tl.append((m["v_min_t"], "Minimum voltage %.2f pu" % m["v_min_pu"]))
        tl.append((m["sag_t1"], "Voltage back above %.2f pu" % SAG_PU))
    if m["rt_active"]:
        tl.append((m["rt_t0"], "RT_ACTIVE asserted (ride-through supervisor engaged)"))
        tl.append((m["rt_t1"], "RT_ACTIVE last asserted"))
    if abs(m["f_dev_hz"]) >= FREQ_EVENT_HZ:
        tl.append((m["f_peak_t"], "Frequency extreme %.3f Hz" % m["f_peak_hz"]))
    tl.append((m["record_s"] - r.trig, "Record ends"))
    for tt, txt in sorted(tl, key=lambda x: x[0]):
        A("- `%s`  %s" % (fmt_t(tt), txt))
    A("")
    A("## Measurements")
    A("| Quantity | Value |")
    A("|---|---|")
    A("| Pre-fault voltage (positive-sequence approx.) | %.3f pu (%.1f kV LL) |" % (m["v_pre_pu"], m["v_pre_pu"] * V_LL_NOM_KV))
    A("| Minimum voltage | %.3f pu (%.1f kV LL) at %s |" % (m["v_min_pu"], m["v_min_pu"] * V_LL_NOM_KV, fmt_t(m["v_min_t"])))
    A("| Sag depth | %.2f pu |" % m["sag_depth_pu"])
    A("| Time below %.2f pu | %.0f ms |" % (SAG_PU, m["sag_dur_ms"]))
    A("| Frequency before / extreme / deviation | %.3f / %.3f Hz / %+.3f Hz |" % (m["f_pre_hz"], m["f_peak_hz"], m["f_dev_hz"]))
    A("| Grid draw before | %.1f MW |" % m["p_pre_mw"])
    A("| Grid draw minimum / maximum after trigger | %.1f / %.1f MW |" % (m["p_min_mw"], m["p_max_mw"]))
    A("| Grid draw at end of record | %.1f MW |" % m["p_end_mw"])
    A("| Load lost | %.1f MW (%.0f %%) |" % (m["load_lost_mw"], m["load_lost_pct"]))
    A("| Ride-through active (RT_ACTIVE) | %s |" % ("yes" if m["rt_active"] else ("no" if m["rt_available"] else "channel missing")))
    A("| Dominant power oscillation (0.1-5 Hz) | %.2f Hz, %.1f MW peak |" % (m["osc_hz"], m["osc_amp_mw"]))
    A("| Record | %.2f s at %.0f Hz (%d samples) |" % (m["record_s"], m["fs"], m["n"]))
    A("")
    A("## Interpretation")
    A("**Classification: %s.**" % cls)
    A("")
    if cls.startswith("VOLTAGE SAG"):
        A("Rule R1 applied: the one-cycle RMS voltage stayed under %.2f pu for at least 8 ms." % SAG_PU)
        if m["load_lost"]:
            A("Grid draw at the end of the record is %.1f MW below the pre-fault draw (threshold: the larger of "
              "5 MW or 10 %%), so load was shed. In a data center this usually means racks transferred to UPS or "
              "tripped on under-voltage; the recovery then appears to the grid as a sudden load step." % m["load_lost_mw"])
        else:
            A("Grid draw returned to within the load-loss threshold, so the facility rode through the sag.")
    elif cls == "FREQUENCY EVENT":
        A("Rule R2 applied: frequency deviated by %.3f Hz (threshold %.2f Hz) without a qualifying sag." % (abs(m["f_dev_hz"]), FREQ_EVENT_HZ))
    elif cls == "FORCED OSCILLATION":
        A("Rule R3 applied: the largest spectral component of P in 0.1-5 Hz is %.2f Hz at %.1f MW peak, above the "
          "%.1f MW threshold. A training loop whose GPUs start and stop together turns the facility into a periodic "
          "load at the step rate, which can excite grid or generator modes." % (m["osc_hz"], m["osc_amp_mw"], m["osc_thresh_mw"]))
    else:
        A("Rule R4: no criterion exceeded.")
    A("")
    A("_Method notes:_ voltage is the mean of the three phase one-cycle RMS values (centred window) divided by "
      "%.1f kV phase-to-ground (%.0f kV LL nominal); frequency is smoothed over 50 ms; oscillation uses a Hann-windowed "
      "DFT of P, so with a %.1f s record the frequency resolution is only about %.1f Hz."
      % (V_PH_NOM_KV, V_LL_NOM_KV, m["record_s"], 1.0 / m["record_s"]))
    A("")
    A("## What Ballast did")
    if m["rt_active"]:
        A("- The ride-through supervisor was **active** from %s to %s (RT_ACTIVE)." % (fmt_t(m["rt_t0"]), fmt_t(m["rt_t1"])))
        if cls == "VOLTAGE SAG RIDDEN THROUGH":
            A("- Grid draw changed from %.1f MW to %.1f MW: the facility load was held through the sag." % (m["p_pre_mw"], m["p_end_mw"]))
        elif cls == "VOLTAGE SAG WITH LOAD LOSS":
            A("- Despite ride-through, %.1f MW was lost; the sag was probably deeper or longer than the hold-up capability." % m["load_lost_mw"])
    elif m["rt_available"]:
        A("- The ride-through supervisor was **not active** during this record (RT_ACTIVE never asserted); this is what "
          "Ballast bypass or a disabled supervisor looks like.")
    else:
        A("- The record has no RT_ACTIVE channel, so the supervisor state is unknown.")
    if cls == "FORCED OSCILLATION":
        A("- The record alone does not show the damping actions (power floor, stagger, energy storage); compare the "
          "oscillation amplitude with and without Ballast ACTIVE in the live telemetry.")
    A("")
    A("## Recommended follow-up")
    if cls == "VOLTAGE SAG WITH LOAD LOSS":
        if not m["rt_active"]:
            A("1. Confirm Ballast was in ACTIVE mode; this record shows no ride-through. Re-run the same sag in ACTIVE mode and compare.")
        A("2. Commissioning check: verify the ride-through voltage threshold covers a %.2f pu sag and the hold time exceeds %.0f ms." % (m["v_min_pu"], m["sag_dur_ms"]))
        A("3. Review ride-through settings and ESS state of charge; consider a longer hold or a higher ESS discharge limit.")
        A("4. Check rack UPS transfer thresholds so racks do not transfer for sags the controller can hold.")
        A("5. Stage the load recovery (stagger) to avoid a re-start surge after the %.1f MW loss." % m["load_lost_mw"])
    elif cls == "VOLTAGE SAG RIDDEN THROUGH":
        A("1. No corrective action needed. Log the event and confirm ESS state of charge has recovered.")
        A("2. Commissioning check: repeat at a deeper or longer sag to find the margin of the ride-through setting.")
        if not m["rt_active"]:
            A("3. The load held without RT_ACTIVE; verify that is expected for this depth (%.2f pu)." % m["v_min_pu"])
    elif cls == "FORCED OSCILLATION":
        A("1. Make sure Ballast is ACTIVE, then confirm the %.2f Hz component falls below the alarm threshold." % m["osc_hz"])
        A("2. Check that the oscillation frequency matches the training step rate (1 / step period) to confirm the source.")
        A("3. Review power floor (filler) and stagger settings; measure real rack power with the GPU bridge to validate the model.")
        A("4. If the frequency is near a known grid inter-area or plant mode, escalate to the transmission operator.")
    elif cls == "FREQUENCY EVENT":
        A("1. Verify the frequency excursion against the grid-side source; this simulator injects it.")
        A("2. Confirm load stayed in range (%.1f MW to %.1f MW)." % (m["p_min_mw"], m["p_max_mw"]))
    else:
        A("1. Check the trigger configuration; a trigger with no measurable event may be set too sensitively.")
    A("")
    A("---")
    A("_Generated by tools/event_analyst.py from %s.cfg/.dat (station %s). Rule-based; simulated grid._" % (ev_id, r.station))
    return "\n".join(o) + "\n"


# --------------------------------------------------------------------------
# Optional LLM narrative (only measurements are sent; silent on any failure)
# --------------------------------------------------------------------------
def llm_narrative(ev_id, cls, m):
    key = os.environ.get("ANTHROPIC_API_KEY")
    if not key:
        return None
    try:
        facts = {k: (round(v, 4) if isinstance(v, float) else v) for k, v in m.items()}
        prompt = ("You are a grid-event analyst. Write a short (under 150 words) plain-language narrative of this event "
                  "for an operations manager, using only these computed measurements. The grid is simulated; say so. "
                  "Do not invent numbers.\nEvent: %s\nClassification: %s\nMeasurements (JSON): %s"
                  % (ev_id, cls, json.dumps(facts, sort_keys=True)))
        body = json.dumps({"model": MODEL, "max_tokens": 500,
                           "messages": [{"role": "user", "content": prompt}]}).encode()
        req = urllib.request.Request("https://api.anthropic.com/v1/messages", data=body, method="POST",
                                     headers={"content-type": "application/json", "x-api-key": key,
                                              "anthropic-version": "2023-06-01"})
        with urllib.request.urlopen(req, timeout=20) as resp:
            data = json.loads(resp.read().decode())
        text = "".join(b.get("text", "") for b in data.get("content", []) if b.get("type") == "text").strip()
        return text or None
    except Exception:
        return None


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------
def load_index(d):
    try:
        with open(os.path.join(d, "index.json")) as f:
            idx = json.load(f)
        if isinstance(idx, dict):
            idx = idx.get("events", [])
        return {e["id"]: e for e in idx if isinstance(e, dict) and "id" in e}
    except Exception:
        return {}


def process(cfg_path, info=None, quiet=False):
    ev_id = os.path.splitext(os.path.basename(cfg_path))[0]
    r = read_comtrade(cfg_path)
    m = analyze(r)
    cls = classify(m)
    rep = build_report(ev_id, r, m, cls, info)
    nar = llm_narrative(ev_id, cls, m)
    if nar:
        rep += ("\n## AI-generated narrative (optional)\n_Written by %s from the computed measurements above only; "
                "not part of the rule-based analysis._\n\n%s\n" % (MODEL, nar))
    out = os.path.splitext(cfg_path)[0] + ".report.md"
    with open(out, "w", encoding="utf-8") as f:
        f.write(rep)
    if not quiet:
        print(rep)
    print("wrote %s" % out, file=sys.stderr)
    return out


def main():
    ap = argparse.ArgumentParser(description="Ballast event analyst: COMTRADE -> Markdown event report")
    ap.add_argument("event", nargs="?", help="event id (EV0003) or path to a .cfg/.dat file")
    ap.add_argument("--dir", default="/tmp/ballast/events", help="events directory (default /tmp/ballast/events)")
    ap.add_argument("--all", action="store_true", help="process every event in index.json (or every .cfg in --dir)")
    args = ap.parse_args()
    if not args.event and not args.all:
        ap.error("give an event id / .cfg path, or --all")
    try:
        if args.all:
            idx = load_index(args.dir)
            ids = sorted(idx) or sorted(f[:-4] for f in os.listdir(args.dir) if f.endswith(".cfg"))
            bad = 0
            for i in ids:
                cfg = os.path.join(args.dir, i + ".cfg")
                try:
                    process(cfg, idx.get(i), quiet=True)
                except Exception as e:
                    bad += 1
                    print("%s: %s" % (i, e), file=sys.stderr)
            return 1 if bad else 0
        ev = args.event
        if ev.lower().endswith((".cfg", ".dat")):
            cfg = os.path.splitext(ev)[0] + ".cfg"
        else:
            cfg = os.path.join(args.dir, ev + ".cfg")
        d = os.path.dirname(os.path.abspath(cfg))
        process(cfg, load_index(d).get(os.path.basename(cfg)[:-4]))
        return 0
    except (OSError, ValueError, IndexError) as e:
        print("event_analyst: %s" % e, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
