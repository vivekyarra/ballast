#!/usr/bin/env python3
"""
Verify web/js/qr.js (the wall's "Join as a rack" QR generator).

  1. Reed-Solomon against the ISO/IEC 18004 Annex I example ("01234567", 1-M): data codewords -> EC codewords.
  2. Format-information words against known values (L/mask 0 = 0x77C4, M/mask 0 = 0x5412).
  3. Round trip: render URLs (v1..v6, levels M and L) and decode them with OpenCV's QRCodeDetector, if
     cv2 + numpy are installed; otherwise fall back to an independent pure-Python check (format BCH,
     unmask, Reed-Solomon syndromes, payload parse).

Needs `node` on PATH.   python3 tools/test_qr.py
"""
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
QR_JS = os.path.join(HERE, "..", "web", "js", "qr.js").replace("\\", "/")
FAILS = []


def check(cond, msg):
    print(("  ok   " if cond else "  FAIL ") + msg)
    if not cond:
        FAILS.append(msg)


def node(js):
    out = subprocess.run(["node", "-e", js], capture_output=True, text=True, timeout=60)
    if out.returncode:
        raise RuntimeError(out.stderr)
    return json.loads(out.stdout)


URLS = [
    ("http://a.b/rack.html", None),
    ("http://192.168.1.23:8080/rack.html", None),                       # typical LAN
    ("http://192.168.100.100:8080/rack.html", None),
    ("https://ballast-demo.local:8443/rack.html", None),
    ("http://localhost:8080/rack.html", "L"),
    ("http://some-longer-hostname.example.org:8080/rack.html?x=1", None),
    ("http://10.0.0.2:8080/rack.html?room=" + "AbCdEfGhIj" * 6, "M"),   # v5/v6-M (~97 chars)
    ("http://10.0.0.2:8080/rack.html?room=" + "AbCdEfGhIj" * 9, "L"),   # v6-L (~127 chars)
    ("http://10.0.0.2:8080/rack.html?room=" + "AbCdEfGhIj" * 3, "M"),   # v4/v5-M (~67 chars)
    ("é unicode ok", None),
]

# ---- GF(256) / RS / syndrome helpers for the independent fallback decoder ----
EXP, LOG = [0] * 512, [0] * 256
_x = 1
for _i in range(255):
    EXP[_i], LOG[_x] = _x, _i
    _x <<= 1
    if _x & 0x100:
        _x ^= 0x11D
for _i in range(255, 512):
    EXP[_i] = EXP[_i - 255]


def gmul(a, b):
    return EXP[LOG[a] + LOG[b]] if a and b else 0


ECC = {"L": [None, (7, 1), (10, 1), (15, 1), (20, 1), (26, 1), (18, 2)],
       "M": [None, (10, 1), (16, 1), (26, 1), (18, 2), (24, 2), (16, 4)]}
RAW = [0, 26, 44, 70, 100, 134, 172]
MASKS = [lambda x, y: (x + y) % 2 == 0, lambda x, y: y % 2 == 0, lambda x, y: x % 3 == 0,
         lambda x, y: (x + y) % 3 == 0, lambda x, y: (x // 3 + y // 2) % 2 == 0,
         lambda x, y: (x * y) % 2 + (x * y) % 3 == 0, lambda x, y: ((x * y) % 2 + (x * y) % 3) % 2 == 0,
         lambda x, y: ((x + y) % 2 + (x * y) % 3) % 2 == 0]


def bch15(data5):
    r = data5
    for _ in range(10):
        r = (r << 1) ^ ((r >> 9) * 0x537)
    return ((data5 << 10) | r) ^ 0x5412


def decode_independent(mod):
    """Decode a matrix with code written independently of qr.js (reads both format copies)."""
    n = len(mod)
    v = (n - 17) // 4
    g = lambda x, y: mod[y][x]
    f1 = sum(g(8, i) << i for i in range(6)) | g(8, 7) << 6 | g(8, 8) << 7 | g(7, 8) << 8 | \
        sum(g(14 - i, 8) << i for i in range(9, 15))
    f2 = sum(g(n - 1 - i, 8) << i for i in range(8)) | sum(g(8, n - 15 + i) << i for i in range(8, 15))
    assert f1 == f2, "format copies differ"
    data5 = next(d for d in range(32) if bch15(d) == f1)
    ecl = {1: "L", 0: "M"}[data5 >> 3]
    mask = data5 & 7
    # function-pattern map
    fn = [[False] * n for _ in range(n)]
    def box(x0, y0, x1, y1):
        for y in range(max(0, y0), min(n, y1 + 1)):
            for x in range(max(0, x0), min(n, x1 + 1)):
                fn[y][x] = True
    box(0, 0, 8, 8); box(n - 8, 0, n - 1, 8); box(0, n - 8, 8, n - 1)
    for i in range(n):
        fn[6][i] = fn[i][6] = True
    pos = {1: [], 2: [6, 18], 3: [6, 22], 4: [6, 26], 5: [6, 30], 6: [6, 34]}[v]
    for a in pos:
        for b in pos:
            if (a, b) in ((6, 6), (6, pos[-1]), (pos[-1], 6)):
                continue
            box(a - 2, b - 2, a + 2, b + 2)
    # codewords
    bits = []
    right = n - 1
    while right >= 1:
        if right == 6:
            right = 5
        for vert in range(n):
            for j in range(2):
                x = right - j
                y = n - 1 - vert if ((right + 1) & 2) == 0 else vert
                if not fn[y][x]:
                    bits.append(g(x, y) ^ (1 if MASKS[mask](x, y) else 0))
        right -= 2
    cw = [int("".join(map(str, bits[i:i + 8])), 2) for i in range(0, RAW[v] * 8, 8)]
    ecc, nb = ECC[ecl][v]
    blk = (RAW[v] - ecc * nb) // nb
    # de-interleave and check Reed-Solomon syndromes of each block
    data = []
    for b in range(nb):
        d = [cw[i * nb + b] for i in range(blk)]
        e = [cw[blk * nb + i * nb + b] for i in range(ecc)]
        word = d + e
        for k in range(ecc):                       # S_k = word(alpha^k) must be 0
            s = 0
            for c in word:
                s = gmul(s, EXP[k]) ^ c
            assert s == 0, "RS syndrome %d nonzero in block %d" % (k, b)
        data += d
    bs = "".join("%08d" % int(bin(c)[2:]) for c in data)
    assert bs[:4] == "0100", "not byte mode"
    cnt = int(bs[4:12], 2)
    payload = bytes(int(bs[12 + 8 * i:20 + 8 * i], 2) for i in range(cnt))
    return payload.decode("utf-8"), v, ecl


def main():
    print("Reed-Solomon / format vectors")
    spec_data = [0x10, 0x20, 0x0C, 0x56, 0x61, 0x80, 0xEC, 0x11, 0xEC, 0x11, 0xEC, 0x11, 0xEC, 0x11, 0xEC, 0x11]
    spec_ecc = [0xA5, 0x24, 0xD4, 0xC1, 0xED, 0x36, 0xC7, 0x87, 0x2C, 0x55]
    got = node("const q=require(%s);console.log(JSON.stringify(q._rsRemainder(%s,10)))" % (json.dumps(QR_JS), spec_data))
    check(got == spec_ecc, "RS EC codewords for ISO 18004 Annex I example match (%s)" % " ".join("%02X" % b for b in got))
    fmt = node("const q=require(%s);console.log(JSON.stringify([q._formatBits('L',0),q._formatBits('M',0)]))" % json.dumps(QR_JS))
    check(fmt == [0x77C4, 0x5412], "format words L/mask0=0x77C4, M/mask0=0x5412 (%s)" % [hex(x) for x in fmt])

    print("Encode URLs")
    js = ("const q=require(%s);const U=%s;console.log(JSON.stringify(U.map(u=>{const r=q.encode(u[0],u[1]?{ecl:u[1]}:{});"
          "return r&&{v:r.version,e:r.ecl,m:r.mask,s:r.size,mod:r.modules}})))") % (json.dumps(QR_JS), json.dumps(URLS))
    res = node(js)
    try:
        import cv2
        import numpy as np
    except ImportError:
        cv2 = None
        print("  (cv2 not available: using the independent pure-Python decoder only)")
    versions = set()
    for (url, lvl), r in zip(URLS, res):
        check(r is not None, "encodes %r" % url[:48])
        if r is None:
            continue
        versions.add(r["v"])
        try:
            txt, v, ecl = decode_independent(r["mod"])
            check(txt == url and v == r["v"] and ecl == r["e"],
                  "independent decode ok: v%d-%s mask %d" % (r["v"], r["e"], r["m"]))
        except Exception as e:  # noqa
            check(False, "independent decode of %r: %s" % (url[:40], e))
        if cv2 is not None:
            n = r["s"] + 8
            img = np.full((n, n), 255, np.uint8)
            for y in range(r["s"]):
                for x in range(r["s"]):
                    if r["mod"][y][x]:
                        img[y + 4, x + 4] = 0
            img = cv2.resize(img, (n * 8, n * 8), interpolation=cv2.INTER_NEAREST)
            dec, pts, _ = cv2.QRCodeDetector().detectAndDecode(img)
            check(dec == url, "OpenCV decodes v%d-%s: %r" % (r["v"], r["e"], dec[:48]))
    check(len(versions) >= 5 and 6 in versions, "covered versions %s" % sorted(versions))
    too_long = node("const q=require(%s);console.log(JSON.stringify(q.encode('x'.repeat(200))))" % json.dumps(QR_JS))
    check(too_long is None, "over-long text returns null (no crash)")
    print("\n%s (%d failures)" % ("PASS" if not FAILS else "FAIL", len(FAILS)))
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()
