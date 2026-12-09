#!/usr/bin/env python3
"""Run Ballast's automated commissioning test against a running ballast-ops and print the
certificate. Exit code 0 if every required criterion passed.

  python3 tests/e2e/commission.py [host] [port] [--require C1,C2,C3,C4]
"""
import base64, json, os, socket, struct, sys, time

args = [a for a in sys.argv[1:] if not a.startswith("--")]
HOST = args[0] if args else "127.0.0.1"
PORT = int(args[1]) if len(args) > 1 else 8080
REQ = None
for a in sys.argv[1:]:
    if a.startswith("--require="):
        REQ = set(a.split("=", 1)[1].split(","))


def connect():
    s = socket.create_connection((HOST, PORT), timeout=10)
    k = base64.b64encode(os.urandom(16)).decode()
    s.sendall((f"GET /ws/ui HTTP/1.1\r\nHost: {HOST}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               f"Sec-WebSocket-Key: {k}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        buf += s.recv(4096)
    return s, buf.split(b"\r\n\r\n", 1)[1]


def main():
    s, buf = connect()

    def send(o):
        d = json.dumps(o).encode(); m = os.urandom(4)
        s.sendall(bytes([0x81, 0x80 | len(d)]) + m + bytes(b ^ m[i % 4] for i, b in enumerate(d)))

    def recv():
        nonlocal buf
        def need(n):
            nonlocal buf
            while len(buf) < n:
                c = s.recv(65536)
                if not c: raise EOFError
                buf += c
        need(2); n = buf[1] & 0x7F; o = 2
        if n == 126: need(4); n = struct.unpack(">H", buf[2:4])[0]; o = 4
        elif n == 127: need(10); n = struct.unpack(">Q", buf[2:10])[0]; o = 10
        need(o + n); p, buf = buf[o:o + n], buf[o + n:]
        return json.loads(p)

    send({"t": "commission", "action": "start"})
    t0 = time.time(); last = None
    while time.time() - t0 < 240:
        m = recv()
        if m.get("t") != "commission":
            continue
        if m["status"] == "running" and m.get("phase") != last:
            last = m["phase"]
            print(f"{time.time() - t0:6.1f}s  phase {m['phase']}/{m['phases']}  {m['title']}")
        elif m["status"] == "done":
            print(f"\nCOMMISSIONING {m['verdict']}")
            ok = True
            for r in m["results"]:
                mark = "N/A " if r.get("na") else "PASS" if r["pass"] else "FAIL"
                print(f"  {r['id']}  {mark}  {r['name']}: {r['measured']}  (limit {r['limit']})")
                if r.get("na"):
                    continue
                if (REQ is None or r["id"] in REQ) and not r["pass"]:
                    ok = False
            print("  evidence:", ", ".join(m.get("evidence", [])))
            return 0 if ok else 1
        elif m["status"] == "stopped":
            print("stopped"); return 1
    print("timeout"); return 1


if __name__ == "__main__":
    sys.exit(main())
