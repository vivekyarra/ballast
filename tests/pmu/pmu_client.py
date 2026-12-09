#!/usr/bin/env python3
"""Independent IEEE C37.118.2-2011 client for ballast-pmu (Python 3 stdlib only).

Written from the standard's frame layouts, not from the C source: it validates CRC-CCITT on every
frame, the CFG-2 field layout, the data frame layout, timing, and compares the phasors against
the plant's own values read from the shared memory (/dev/shm/ballast, read-only).

  pmu_client.py [--host H] [--port P] [--id N] [--rate R] [--auto] [--frames N]
"""
import argparse, math, mmap, os, socket, struct, sys, time

# ---------------------------------------------------------------- protocol helpers
def crc16(data):
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc

def cmd_frame(idcode, cmd):
    body = struct.pack(">HHHIIH", 0xAA41, 18, idcode, int(time.time()), 0, cmd)
    return body + struct.pack(">H", crc16(body))

class Fail(Exception):
    pass

def check(cond, msg):
    if not cond:
        raise Fail(msg)

class Stream:
    def __init__(self, host, port):
        self.s = socket.create_connection((host, port), timeout=5)
        self.buf = b""

    def send(self, b):
        self.s.sendall(b)

    def frame(self, timeout=3.0):
        """Next complete frame as (bytes, recv_time_real); None on timeout."""
        end = time.time() + timeout
        while True:
            if len(self.buf) >= 4:
                check(self.buf[0] == 0xAA, "lost frame sync (byte 0 = 0x%02X)" % self.buf[0])
                n = struct.unpack(">H", self.buf[2:4])[0]
                check(18 <= n <= 4096, "implausible FRAMESIZE %d" % n)
                if len(self.buf) >= n:
                    f, self.buf = self.buf[:n], self.buf[n:]
                    t = time.time()
                    check(crc16(f[:-2]) == struct.unpack(">H", f[-2:])[0], "CRC error in frame type %d" % ((f[1] >> 4) & 7))
                    return f, t
            left = end - time.time()
            if left <= 0:
                return None
            self.s.settimeout(left)
            try:
                d = self.s.recv(65536)
            except socket.timeout:
                return None
            check(d, "connection closed by server")
            self.buf += d

def header(f):
    sync, size, idc, soc, fr = struct.unpack(">HHHII", f[:14])
    check(sync >> 8 == 0xAA, "bad SYNC 0x%04X" % sync)
    check(size == len(f), "FRAMESIZE %d != received %d" % (size, len(f)))
    check((fr >> 24) == 0, "time quality byte not 0")
    return (sync >> 4) & 7, sync & 15, idc, soc, fr & 0xFFFFFF

# ---------------------------------------------------------------- CFG-2
def parse_cfg2(f, idcode, rate):
    typ, ver, idc, soc, fr = header(f)
    check(typ == 3, "expected CFG-2 (type 3), got %d" % typ)
    check(ver == 2, "SYNC version nibble %d (expected 2 for C37.118.2-2011)" % ver)
    check(idc == idcode, "IDCODE %d" % idc)
    o = 14
    tb = struct.unpack(">I", f[o:o + 4])[0]; o += 4
    check(tb == 1000000, "TIME_BASE %d" % tb)
    npmu = struct.unpack(">H", f[o:o + 2])[0]; o += 2
    check(npmu == 1, "NUM_PMU %d" % npmu)
    stn = f[o:o + 16].decode("ascii"); o += 16
    check(stn.strip() == "BALLAST PCC" and len(stn) == 16, "STN %r" % stn)
    pid, fmt, ph, an, dg = struct.unpack(">HHHHH", f[o:o + 10]); o += 10
    check(pid == idcode, "PMU IDCODE %d" % pid)
    check(fmt == 0x000F, "FORMAT 0x%04X (want float polar, float analog, float freq = 0x000F)" % fmt)
    check((ph, an, dg) == (5, 1, 1), "PHNMR/ANNMR/DGNMR = %d/%d/%d" % (ph, an, dg))
    names = [f[o + 16 * i:o + 16 * i + 16].decode("ascii") for i in range(ph + an + 16 * dg)]
    o += 16 * len(names)
    check([n.strip() for n in names[:5]] == ["VA", "VB", "VC", "V1", "I1"], "phasor names %r" % names[:5])
    check(names[5].strip() == "P_MW", "analog name %r" % names[5])
    dig = [n.strip() for n in names[6:]]
    check(dig[:3] == ["RT_ACTIVE", "OSC_ALARM", "MODE_ACTIVE"] and all(dig), "digital names %r" % dig)
    check(all(len(n) == 16 for n in names), "channel names must be 16 bytes")
    phunit = [struct.unpack(">I", f[o + 4 * i:o + 4 * i + 4])[0] for i in range(ph)]; o += 4 * ph
    o += 4 * an + 4 * dg
    check([u >> 24 for u in phunit] == [0, 0, 0, 0, 1], "PHUNIT types (0=V, 1=A): %r" % [u >> 24 for u in phunit])
    fnom, cfgcnt, drate = struct.unpack(">HHh", f[o:o + 6]); o += 6
    check(fnom & 1 == 0, "FNOM bit0 must be 0 (60 Hz)")
    check(drate == rate, "DATA_RATE %d != %d" % (drate, rate))
    check(o + 2 == len(f), "CFG-2 length mismatch: parsed %d + CHK, frame %d" % (o, len(f)))
    return dict(cfgcnt=cfgcnt, rate=drate, names=names, dig=dig, size=len(f))

# ---------------------------------------------------------------- data frame

def parse_data(f, idcode):
    typ, ver, idc, soc, fr = header(f)
    check(typ == 0, "expected data frame, got type %d" % typ)
    check(idc == idcode, "IDCODE %d" % idc)
    check(len(f) == 72, "data frame size %d (expected 72)" % len(f))
    stat = struct.unpack(">H", f[14:16])[0]
    ph = struct.unpack(">" + "ff" * 5, f[16:56])
    freq, dfreq, p, dig = struct.unpack(">fffH", f[56:70])
    return dict(soc=soc, frac=fr, stat=stat, mag=ph[0::2], ang=ph[1::2], freq=freq, dfreq=dfreq, p=p, dig=dig)

# ---------------------------------------------------------------- plant (shared memory, read only)
class Shm:
    RING = 4800 * 8
    def __init__(self):
        self.ok = False
        try:
            fd = os.open("/dev/shm/ballast", os.O_RDONLY)
            self.m = mmap.mmap(fd, 0, prot=mmap.PROT_READ)
            os.close(fd)
            magic = struct.unpack_from("<I", self.m, 0)[0]
            self.ok = magic == 0x42414C4C
            if self.ok:
                # only cross-check against a LIVE local plant: a segment left over from an earlier
                # run (or a PMU stream from another machine, e.g. the QNX target) is not comparable
                h0 = self.head(); time.sleep(0.3)
                self.ok = self.head() > h0
        except OSError:
            pass

    def head(self):
        return struct.unpack_from("<Q", self.m, 8)[0]

    def sample(self, i):
        o = 16 + (i % self.RING) * 64
        idx, ts, va, vb, vc, ia, ib, ic, p, f, vpu = struct.unpack_from("<Qd9f", self.m, o)
        return idx, p, f, vpu

    def window(self, c, half=40):
        """(mean p_mw, mean f_hz, mean v_pu) over samples c-half..c+half-1, None if overwritten."""
        ps = fs = vs = 0.0
        for i in range(c - half, c + half):
            idx, p, f, v = self.sample(i)
            if idx != i:
                return None
            ps += p; fs += f; vs += v
        n = 2 * half
        return ps / n, fs / n, vs / n

# ---------------------------------------------------------------- tests
def run(a):
    VNOM = 230e3 / math.sqrt(3)
    st = Stream(a.host, a.port)
    shm = Shm()
    if not shm.ok:
        print("NOTE: no live local plant (/dev/shm/ballast); cross-checks against the plant skipped")

    if not a.auto:
        st.send(cmd_frame(a.id, 0x0005))
        got = st.frame()
        check(got, "no CFG-2 reply")
        cfg = parse_cfg2(got[0], a.id, a.rate)
        print("PASS CFG-2: %d bytes, CRC ok, stn BALLAST PCC, 5 phasors + 1 analog + 1 digital word, FORMAT 0x000F, rate %d" % (cfg["size"], cfg["rate"]))
        st.send(cmd_frame(a.id, 0x0003))
        got = st.frame()
        check(got and header(got[0])[0] == 1, "no HDR reply")
        print("PASS HDR frame (%d bytes)" % len(got[0]))
        st.send(cmd_frame(a.id, 0x0004))
        got = st.frame()
        check(got and header(got[0])[0] == 2, "no CFG-1 reply")
        print("PASS CFG-1 request answered with CFG-1-typed frame")
        st.send(cmd_frame(a.id + 1, 0x0005))      # wrong IDCODE must be ignored
        check(st.frame(0.3) is None, "reply to a command with the wrong IDCODE")
        check(st.frame(0.5) is None, "data frames arrived before 'turn on' (transmission must start OFF)")
        print("PASS transmission starts OFF; wrong-IDCODE command ignored")
        st.send(cmd_frame(a.id, 0x0002))
    else:
        print("auto-start mode: expecting data without a turn-on command")

    frames = []
    t_end = time.time() + 30
    while len(frames) < a.frames and time.time() < t_end:
        got = st.frame()
        check(got, "data stream stalled after %d frames" % len(frames))
        f, trecv = got
        typ = header(f)[0]
        if typ != 0:
            continue
        d = parse_data(f, a.id)
        d["trecv"] = trecv
        d["head"] = shm.head() if shm.ok else 0
        frames.append(d)
    check(len(frames) >= a.frames, "only %d data frames" % len(frames))
    print("PASS %d data frames, all CRC-valid, 72 bytes, IDCODE %d" % (len(frames), a.id))

    # --- timing
    ts = [d["soc"] + d["frac"] / 1e6 for d in frames]
    check(all(b > a_ for a_, b in zip(ts, ts[1:])), "timestamps not strictly increasing")
    steps = [b - a_ for a_, b in zip(ts, ts[1:])]
    check(max(steps) < 1.5 / a.rate and min(steps) > 0.5 / a.rate, "timestamp step out of range: %.4f..%.4f" % (min(steps), max(steps)))
    for d in frames:
        k = round(d["frac"] * a.rate / 1e6)
        check(abs(round(k * 1e6 / a.rate) - d["frac"]) <= 1, "FRACSEC %d not on a frame boundary" % d["frac"])
    rate_ts = (len(ts) - 1) / (ts[-1] - ts[0])
    rate_rx = (len(frames) - 1) / (frames[-1]["trecv"] - frames[0]["trecv"])
    check(abs(rate_ts - a.rate) < 0.01 * a.rate, "timestamp rate %.3f" % rate_ts)
    check(abs(rate_rx - a.rate) < 0.1 * a.rate, "arrival rate %.3f" % rate_rx)
    lat = [d["trecv"] - (d["soc"] + d["frac"] / 1e6) for d in frames]
    print("PASS timing: monotonic, on boundaries, %.2f fps by timestamp, %.2f fps on arrival, latency %.1f..%.1f ms"
          % (rate_ts, rate_rx, min(lat) * 1e3, max(lat) * 1e3))
    check(all(d["stat"] == 0x2030 for d in frames), "STAT words: %s" % sorted({hex(d["stat"]) for d in frames}))
    print("PASS STAT = 0x2030 on all frames (data valid; PMU-sync-error + unlocked>1000 s set, as documented)")

    # --- values
    nan = [d for d in frames if any(math.isnan(x) for x in (*d["mag"], *d["ang"], d["freq"], d["dfreq"], d["p"]))]
    check(not nan, "%d frames contain NaN" % len(nan))
    worst = dict(v=0, f=0, p=0, pa=0, ph=0, rot=0, rocof=0)
    checked = 0
    for d in frames:
        va, vb, vc, v1, i1 = d["mag"]
        a1 = d["ang"]
        # phase symmetry: VB lags VA by 120, VC leads by 120
        w = lambda x: (x + math.pi) % (2 * math.pi) - math.pi
        worst["rot"] = max(worst["rot"], abs(math.degrees(w(a1[1] - a1[0] + 2 * math.pi / 3))),
                           abs(math.degrees(w(a1[2] - a1[0] - 2 * math.pi / 3))))
        phi = w(a1[3] - a1[4])                       # voltage angle minus current angle
        worst["ph"] = max(worst["ph"], abs(math.degrees(phi) - math.degrees(math.acos(0.98))))
        pc = 3 * v1 * i1 * math.cos(phi) / 1e6
        worst["pa"] = max(worst["pa"], abs(pc - d["p"]) / d["p"])
        check(abs(d["dig"]) < 16, "digital word 0x%X" % d["dig"])
        if shm.ok:
            T = d["soc"] + d["frac"] / 1e6
            back = int(round((d["trecv"] - T) * 4800))
            c = d["head"] - back
            pw = shm.window(c)
            if pw is None:
                continue
            checked += 1
            p_pl, f_pl, vpu = pw
            worst["v"] = max(worst["v"], abs(v1 / (VNOM * vpu) - 1))
            worst["f"] = max(worst["f"], abs(d["freq"] - f_pl))
            worst["p"] = max(worst["p"], abs(d["p"] - p_pl) / p_pl)
            worst["rocof"] = max(worst["rocof"], abs(d["dfreq"]))
    check(worst["rot"] < 1.0, "phase rotation error %.2f deg" % worst["rot"])
    check(worst["ph"] < 1.0, "V1-I1 angle off from plant power factor by %.2f deg" % worst["ph"])
    check(worst["pa"] < 0.05, "P != 3 V1 I1 cos(phi): %.1f %%" % (100 * worst["pa"]))
    print("PASS 3-phase symmetry (<%.2f deg), V1-I1 angle matches pf 0.98 (<%.2f deg), P = 3|V1||I1|cos(phi) within %.2f %%"
          % (worst["rot"], worst["ph"], 100 * worst["pa"]))
    if shm.ok:
        check(checked >= a.frames // 2, "too few frames comparable with plant (%d)" % checked)
        check(worst["v"] < 0.02, "|V1| vs 132.8 kV * v_pu: %.2f %%" % (100 * worst["v"]))
        check(worst["f"] < 0.005, "FREQ vs plant f_hz: %.2f mHz" % (1e3 * worst["f"]))
        check(worst["p"] < 0.05, "analog P_MW vs plant: %.2f %%" % (100 * worst["p"]))
        print("PASS vs plant (%d frames): |V1| = 132.8 kV*v_pu within %.2f %%, FREQ within %.2f mHz, P_MW within %.2f %%, max |ROCOF| %.3f Hz/s"
              % (checked, 100 * worst["v"], 1e3 * worst["f"], 100 * worst["p"], worst["rocof"]))
    mean_v1 = sum(d["mag"][3] for d in frames) / len(frames)
    print("     mean |V1| = %.1f V, |I1| = %.1f A, f = %.4f Hz, P = %.2f MW" % (
        mean_v1, sum(d["mag"][4] for d in frames) / len(frames), sum(d["freq"] for d in frames) / len(frames),
        sum(d["p"] for d in frames) / len(frames)))

    # --- turn off
    st.send(cmd_frame(a.id, 0x0001))
    time.sleep(0.3)
    st.buf = b""
    while st.frame(0.05):
        pass
    check(st.frame(0.5) is None, "frames still arriving after 'turn off'")
    print("PASS turn-off stops the stream")
    st.send(cmd_frame(a.id, 0x0005))
    got = st.frame()
    check(got and header(got[0])[0] == 3, "CFG-2 not answered while off")
    print("PASS commands still answered while off")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=4712)
    ap.add_argument("--id", type=int, default=1)
    ap.add_argument("--rate", type=int, default=30)
    ap.add_argument("--auto", action="store_true", help="server runs with -a: no turn-on command")
    ap.add_argument("--frames", type=int, default=90)
    a = ap.parse_args()
    try:
        run(a)
    except Fail as e:
        print("FAIL:", e)
        return 1
    print("ALL PASS")
    return 0

if __name__ == "__main__":
    sys.exit(main())
