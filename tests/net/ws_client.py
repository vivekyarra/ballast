#!/usr/bin/env python3
"""Integration tests for the Ballast net library (stdlib only).
usage: ws_client.py <path-to-echo_server>"""
import base64, hashlib, os, socket, struct, subprocess, sys, tempfile, time, json, shutil

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
failures = 0


class WS:
    def __init__(self, port, path, rcvbuf=None):
        s = socket.socket()
        if rcvbuf:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        s.settimeout(10)
        s.connect(("127.0.0.1", port))
        self.s = s
        key = base64.b64encode(os.urandom(16)).decode()
        s.sendall(("GET %s HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                   "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (path, key)).encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            d = s.recv(4096)
            if not d:
                raise Exception("closed during handshake")
            buf += d
        head, self.buf = buf.split(b"\r\n\r\n", 1)
        lines = head.decode().split("\r\n")
        assert lines[0].startswith("HTTP/1.1 101"), lines[0]
        hd = {l.split(":", 1)[0].lower(): l.split(":", 1)[1].strip() for l in lines[1:]}
        want = base64.b64encode(hashlib.sha1((key + GUID).encode()).digest()).decode()
        assert hd.get("sec-websocket-accept") == want, "bad accept"

    def send_frame(self, op, payload=b"", fin=True, mask=True):
        b0 = (0x80 if fin else 0) | op
        n = len(payload)
        mbit = 0x80 if mask else 0
        if n < 126:
            h = struct.pack("!BB", b0, mbit | n)
        elif n < 65536:
            h = struct.pack("!BBH", b0, mbit | 126, n)
        else:
            h = struct.pack("!BBQ", b0, mbit | 127, n)
        if mask:
            mk = os.urandom(4)
            m = bytes(b ^ mk[i & 3] for i, b in enumerate(payload)) if n < 4096 else \
                (int.from_bytes(payload, "big") ^ int.from_bytes((mk * (n // 4 + 1))[:n], "big")).to_bytes(n, "big")
            self.s.sendall(h + mk + m)
        else:
            self.s.sendall(h + payload)

    def _exact(self, n):
        while len(self.buf) < n:
            d = self.s.recv(65536)
            if not d:
                raise EOFError("connection closed")
            self.buf += d
        r, self.buf = self.buf[:n], self.buf[n:]
        return r

    def recv_frame(self):
        b0, b1 = self._exact(2)
        assert not (b1 & 0x80), "server frame must be unmasked"
        n = b1 & 0x7F
        if n == 126:
            n = struct.unpack("!H", self._exact(2))[0]
        elif n == 127:
            n = struct.unpack("!Q", self._exact(8))[0]
        return bool(b0 & 0x80), b0 & 0x0F, self._exact(n)

    def recv_text(self):
        fin, op, p = self.recv_frame()
        assert fin and op == 1, "expected text frame, got op %d" % op
        return p.decode()

    def close(self):
        self.s.close()


def http(port, req_path, method="GET", raw=None):
    s = socket.socket()
    s.settimeout(10)
    s.connect(("127.0.0.1", port))
    s.sendall((raw or "%s %s HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n" % (method, req_path)).encode())
    buf = b""
    while True:
        d = s.recv(65536)
        if not d:
            break
        buf += d
    s.close()
    head, _, body = buf.partition(b"\r\n\r\n")
    lines = head.decode().split("\r\n")
    status = int(lines[0].split()[1])
    hd = {l.split(":", 1)[0].lower(): l.split(":", 1)[1].strip() for l in lines[1:]}
    return status, hd, body


def check(name, fn):
    global failures
    t = time.time()
    try:
        fn()
        print("PASS %s (%.2fs)" % (name, time.time() - t))
    except Exception as e:  # noqa
        failures += 1
        import traceback
        print("FAIL %s: %r" % (name, e))
        traceback.print_exc()
    sys.stdout.flush()


def main():
    exe = sys.argv[1]
    root = tempfile.mkdtemp(prefix="blnet_")
    files = {"index.html": b"<h1>hi</h1>", "a.js": b"var a=1;", "a.css": b"a{}", "a.json": b'{"a":1}',
             "pic.png": b"\x89PNG\r\n\x1a\n" + os.urandom(64), "x.svg": b"<svg/>", "favicon.ico": os.urandom(32),
             "t.cfg": b"BALLAST,1\n", "t.dat": b"1,0,1\n", "big.dat": os.urandom(3 * 1024 * 1024)}
    os.makedirs(os.path.join(root, "sub"))
    for n, d in files.items():
        with open(os.path.join(root, n), "wb") as f:
            f.write(d)
    with open(os.path.join(root, "sub", "index.html"), "wb") as f:
        f.write(b"sub")
    srv = subprocess.Popen([exe, "0", root], stdout=subprocess.PIPE, universal_newlines=True)
    line = srv.stdout.readline()
    assert line.startswith("PORT "), line
    port = int(line.split()[1])

    def stats():
        return json.loads(http(port, "/api/stats")[2])

    # ---------------- HTTP ----------------
    def t_static_types():
        want = {"index.html": "text/html", "a.js": "application/javascript", "a.css": "text/css",
                "a.json": "application/json", "pic.png": "image/png", "x.svg": "image/svg+xml",
                "favicon.ico": "image/x-icon", "t.cfg": "text/plain", "t.dat": "text/plain"}
        for n, ct in want.items():
            st, hd, body = http(port, "/" + n)
            assert st == 200, (n, st)
            assert hd["content-type"].split(";")[0] == ct, (n, hd["content-type"])
            assert hd["access-control-allow-origin"] == "*"
            assert body == files[n], n
            assert int(hd["content-length"]) == len(files[n])
        assert http(port, "/sub/")[2] == b"sub"

    def t_errors():
        st, hd, _ = http(port, "/nope.html")
        assert st == 404 and hd["access-control-allow-origin"] == "*"
        assert http(port, None, raw="GET /../etc/passwd HTTP/1.1\r\nHost: x\r\n\r\n")[0] == 403
        assert http(port, None, raw="GET /%2e%2e/etc/passwd HTTP/1.1\r\nHost: x\r\n\r\n")[0] == 403
        assert http(port, None, raw="GET /sub/%2E%2E/index.html HTTP/1.1\r\nHost: x\r\n\r\n")[0] == 403
        assert http(port, "/index.html", method="POST")[0] == 405
        assert http(port, None, raw="garbage\r\n\r\n")[0] == 400

    def t_head_query_redirect():
        st, hd, body = http(port, "/index.html", method="HEAD")
        assert st == 200 and body == b"" and int(hd["content-length"]) == len(files["index.html"])
        st, hd, _ = http(port, "/")
        assert st == 302 and hd["location"] == "/index.html"
        st, hd, body = http(port, "/api/ping?x=1")
        assert st == 200 and hd["content-type"] == "application/json" and hd["access-control-allow-origin"] == "*"
        assert json.loads(body) == {"ok": True, "q": "x=1"}

    def t_big_file_with_stalled_reader():
        slow = socket.socket()
        slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        slow.settimeout(20)
        slow.connect(("127.0.0.1", port))
        slow.sendall(b"GET /big.dat HTTP/1.1\r\nHost: x\r\n\r\n")
        time.sleep(0.3)
        w = WS(port, "/ws/echo")  # server must still serve others
        w.send_frame(1, b"ping-while-streaming")
        assert w.recv_text() == "ping-while-streaming"
        w.close()
        assert http(port, "/a.css")[2] == b"a{}"
        buf = b""
        while True:
            d = slow.recv(65536)
            if not d:
                break
            buf += d
        slow.close()
        body = buf.partition(b"\r\n\r\n")[2]
        assert hashlib.sha256(body).digest() == hashlib.sha256(files["big.dat"]).digest(), "big file mismatch"

    # ---------------- WebSocket ----------------
    def t_echo_sizes():
        w = WS(port, "/ws/echo")
        for n in (5, 200, 70000, 65535, 65536, 125, 126):
            msg = (("%d:" % n) + "abcdefghij" * (n // 10 + 1))[:n]
            w.send_frame(1, msg.encode())
            got = w.recv_text()
            assert got == msg, "echo mismatch for size %d" % n
        w.close()

    def t_ping_fragment_close():
        w = WS(port, "/ws/echo")
        w.send_frame(9, b"hi")
        fin, op, p = w.recv_frame()
        assert op == 10 and p == b"hi"
        w.send_frame(1, b"Hel", fin=False)
        w.send_frame(9, b"mid")
        w.send_frame(0, b"lo ", fin=False)
        w.send_frame(0, b"world", fin=True)
        fin, op, p = w.recv_frame()
        assert op == 10 and p == b"mid", "pong should arrive between fragments"
        assert w.recv_text() == "Hello world"
        w.send_frame(8, struct.pack("!H", 1000))
        fin, op, p = w.recv_frame()
        assert op == 8 and struct.unpack("!H", p[:2])[0] == 1000
        try:
            assert w._exact(1) == b""
        except EOFError:
            pass
        w.close()

    def t_protocol_error():
        w = WS(port, "/ws/echo")
        w.send_frame(1, b"unmasked", mask=False)
        fin, op, p = w.recv_frame()
        assert op == 8 and struct.unpack("!H", p[:2])[0] == 1002
        w.close()

    def t_concurrent_64plus():
        n = 80
        ws = [WS(port, "/ws/room") for _ in range(n)]
        for i, w in enumerate(ws):
            w.send_frame(1, ("hello %d" % i).encode())
        for i, w in enumerate(ws):
            assert w.recv_text() == "hello %d" % i
        ws[7].send_frame(1, b"bcast")
        for w in ws:
            assert w.recv_text() == "B:bcast"
        for w in ws:
            w.close()
        deadline = time.time() + 5
        while time.time() < deadline:
            s = stats()
            if s["opens"] == s["closes"]:
                break
            time.sleep(0.1)
        s = stats()
        assert s["opens"] == s["closes"], s

    def t_slow_client_dropped():
        before = stats()
        slow = WS(port, "/ws/slow", rcvbuf=4096)
        ctl = WS(port, "/ws/ctl")
        ctl.send_frame(1, b"flood")
        time.sleep(1.0)
        ctl.send_frame(1, b"still alive")  # server must not have blocked
        assert ctl.recv_text() == "still alive"
        total = 0
        slow.s.settimeout(10)
        try:
            while True:
                d = slow.s.recv(65536)
                if not d:
                    break
                total += len(d)
        except ConnectionResetError:
            pass
        assert total < 200 * 65536, "slow client should have been cut off (got %d bytes)" % total
        deadline = time.time() + 5
        while time.time() < deadline and stats()["closes"] < before["closes"] + 1:
            time.sleep(0.1)
        assert stats()["closes"] >= before["closes"] + 1, "on_ws_close not called for dropped client"
        ctl.close()
        slow.close()

    check("http static content types + CORS", t_static_types)
    check("http 404/403/405/400", t_errors)
    check("http HEAD, query, redirect, on_http", t_head_query_redirect)
    check("http 3MB file, stalled reader does not block loop", t_big_file_with_stalled_reader)
    check("ws echo 5/200/70000 (+edge sizes)", t_echo_sizes)
    check("ws ping/pong, fragmentation, close", t_ping_fragment_close)
    check("ws unmasked frame -> close 1002", t_protocol_error)
    check("ws 80 concurrent connections + broadcast", t_concurrent_64plus)
    check("ws slow client dropped, loop not blocked", t_slow_client_dropped)

    srv.terminate()
    try:
        srv.wait(5)
    except subprocess.TimeoutExpired:
        srv.kill()
    shutil.rmtree(root, ignore_errors=True)
    print("INTEGRATION: %s" % ("ALL PASS" if not failures else "FAIL (%d)" % failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
