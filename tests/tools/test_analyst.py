#!/usr/bin/env python3
"""event_analyst tests: synthesize COMTRADE pairs (same layout as target/dsp/comtrade.c) with known events."""
import math, os, sys, tempfile, unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools"))
import event_analyst as ea  # noqa

FS, PRE, POST = 4800, 0.5, 2.0


def write_record(base, v=lambda t: 1.0, p=lambda t: 100.0, f=lambda t: 60.0, rt=lambda t: 0):
    n_pre, total = int(PRE * FS), int((PRE + POST) * FS)
    cfg = ["BALLAST,BL-TEST,2013", "10,8A,2D",
           "1,VA,A,,kV,0.01,0,0,-32767,32767,1,1,P", "2,VB,B,,kV,0.01,0,0,-32767,32767,1,1,P",
           "3,VC,C,,kV,0.01,0,0,-32767,32767,1,1,P", "4,IA,A,,kA,0.00005,0,0,-32767,32767,1,1,P",
           "5,IB,B,,kA,0.00005,0,0,-32767,32767,1,1,P", "6,IC,C,,kA,0.00005,0,0,-32767,32767,1,1,P",
           "7,P,,,MW,0.01,0,0,-32767,32767,1,1,P", "8,F,,,Hz,0.0001,60,0,-32767,32767,1,1,P",
           "1,TRIG,,,0", "2,RT_ACTIVE,,,0", "60", "1", "%d,%d" % (FS, total),
           "01/01/2026,12:00:00.000000", "01/01/2026,12:00:00.500000", "ASCII", "1.0", "0,0", "0,0"]
    with open(base + ".cfg", "w", newline="") as fh:
        fh.write("\n".join(cfg) + "\n")
    vpk = 230.0 / math.sqrt(3) * math.sqrt(2)
    rows = []
    for i in range(total):
        t = (i - n_pre) / FS
        ph = 2 * math.pi * 60 * t
        va = [vpk * v(t) * math.sin(ph - k * 2 * math.pi / 3) for k in range(3)]
        ia = [0.2 * math.sin(ph - k * 2 * math.pi / 3) for k in range(3)]
        row = [i + 1, int(i * 1e6 / FS)] + [round(x / 0.01) for x in va] + [round(x / 0.00005) for x in ia] + \
              [round(p(t) / 0.01), round((f(t) - 60) / 1e-4), 1 if i >= n_pre else 0, rt(t)]
        rows.append(",".join(map(str, row)))
    with open(base + ".dat", "w", newline="") as fh:
        fh.write("\n".join(rows) + "\n")


def run(tmp, name, **kw):
    base = os.path.join(tmp, name)
    write_record(base, **kw)
    r = ea.read_comtrade(base + ".cfg")
    m = ea.analyze(r)
    return m, ea.classify(m), r, base


def sag(t, depth=0.7, dur=0.3, t0=0.1):
    return depth if t0 <= t < t0 + dur else 1.0


class AnalystTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="blan_")

    def test_sag_ridden_through(self):
        m, cls, r, base = run(self.tmp, "EV0001", v=sag, rt=lambda t: 1 if 0.1 <= t < 1.1 else 0)
        self.assertAlmostEqual(m["v_pre_pu"], 1.0, delta=0.02)
        self.assertAlmostEqual(m["v_min_pu"], 0.7, delta=0.02)
        self.assertAlmostEqual(m["sag_depth_pu"], 0.3, delta=0.02)
        self.assertAlmostEqual(m["sag_dur_ms"], 300, delta=20)
        self.assertTrue(m["rt_active"])
        self.assertFalse(m["load_lost"])
        self.assertEqual(cls, "VOLTAGE SAG RIDDEN THROUGH")
        out = ea.process(base + ".cfg", quiet=True)
        with open(out, encoding="utf-8") as fh:
            txt = fh.read()
        for h in ("## Headline", "## Timeline", "## Measurements", "## Interpretation", "## What Ballast did",
                  "## Recommended follow-up", "Simulated grid"):
            self.assertIn(h, txt)

    def test_sag_with_load_loss(self):
        p = lambda t: 12.0 if t > 0.12 else 100.0
        m, cls, r, _ = run(self.tmp, "EV0002", v=sag, p=p)
        self.assertEqual(cls, "VOLTAGE SAG WITH LOAD LOSS")
        self.assertAlmostEqual(m["load_lost_mw"], 88.0, delta=1.0)
        self.assertFalse(m["rt_active"])

    def test_forced_oscillation(self):
        p = lambda t: 100.0 + 15.0 * math.sin(2 * math.pi * 0.83 * t)
        m, cls, r, _ = run(self.tmp, "EV0003", p=p)
        self.assertEqual(cls, "FORCED OSCILLATION")
        self.assertAlmostEqual(m["osc_hz"], 0.83, delta=0.15)
        self.assertAlmostEqual(m["osc_amp_mw"], 15.0, delta=4.0)

    def test_frequency_event(self):
        f = lambda t: 59.8 if 0.1 < t < 1.5 else 60.0
        m, cls, r, _ = run(self.tmp, "EV0004", f=f)
        self.assertEqual(cls, "FREQUENCY EVENT")
        self.assertAlmostEqual(m["f_dev_hz"], -0.2, delta=0.02)

    def test_quiet(self):
        m, cls, r, _ = run(self.tmp, "EV0005")
        self.assertEqual(cls, "NO SIGNIFICANT DISTURBANCE")


if __name__ == "__main__":
    unittest.main(verbosity=2)
