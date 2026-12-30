#!/usr/bin/env python3
"""Test server for plat/tests/http_test.cpp, and its launcher. Linux.

  python3 http_test_server.py <http_test binary> [--public] [--ipsw FILE]...

Starts an HTTP and an HTTPS server on 127.0.0.1, makes a throw-away CA with the openssl tool, runs
the test against them and stops them. --ipsw serves that file (read only) for the range reader.
"""
import gzip
import os
import shutil
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

PAT_LEN = 65537


def make_pattern():
    x, out = 1, bytearray()
    for _ in range(PAT_LEN):
        x = (x * 1103515245 + 12345) & 0xFFFFFFFF
        out.append((x >> 16) & 0xFF)
    return bytes(out)


PAT = make_pattern()
PAT2 = PAT * 18   # any slice of up to 1 MiB without wrapping


def pattern(off, n):
    while n:
        take = min(n, 1 << 20)
        at = off % PAT_LEN
        yield PAT2[at:at + take]
        off += take
        n -= take


def pat_bytes(off, n):
    return b"".join(pattern(off, n))


lock = threading.Lock()
counts = {}
stats = {"connections": 0, "drops": 0}
ipsw_files = []


def count(key):
    with lock:
        counts[key] = counts.get(key, 0) + 1
        return counts[key]


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    timeout = 30
    disable_nagle_algorithm = True

    def log_message(self, *args):
        pass

    def reply(self, code, headers=(), body=b"", length=None):
        self.send_response(code)
        for k, v in headers:
            self.send_header(k, v)
        self.send_header("Content-Length", str(len(body) if length is None else length))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def drop(self):
        with lock:
            stats["drops"] += 1
        self.wfile.flush()
        self.close_connection = True

    def requested_range(self, size):
        v = self.headers.get("Range")
        if not v or not v.startswith("bytes="):
            return None
        a, _, b = v[6:].partition("-")
        a = int(a)
        b = min(int(b), size - 1) if b else size - 1
        return a, b

    def send_chunked(self, data_iter):
        for piece in data_iter:
            self.wfile.write(b"%x\r\n" % len(piece) + piece + b"\r\n")
        self.wfile.write(b"0\r\n\r\n")

    def do_HEAD(self):
        self.do_GET()

    def do_PUT(self):
        self.do_GET()

    def do_POST(self):
        self.do_GET()

    def do_GET(self):
        try:
            self.route()
        except (BrokenPipeError, ConnectionResetError, ssl.SSLError, TimeoutError):
            self.close_connection = True

    def route(self):
        url = urlsplit(self.path)
        q = {k: v[0] for k, v in parse_qs(url.query).items()}
        path = url.path
        body = b""
        if "Content-Length" in self.headers:
            body = self.rfile.read(int(self.headers["Content-Length"]))

        if path == "/data":
            return self.data(q)
        if path.startswith("/ipsw/"):
            return self.ipsw(int(path[6:]), q)
        if path == "/echo":
            text = "method=%s\n" % self.command
            text += "".join("%s: %s\n" % (k.lower(), v) for k, v in self.headers.items())
            text += "body=%s\n" % body.decode("latin1")
            return self.reply(200, [("X-Test-Header", "  Mixed Case  ")], text.encode("latin1"))
        if path == "/stats":
            with lock:
                text = "connections=%d drops=%d" % (stats["connections"], stats["drops"])
            return self.reply(200, body=text.encode())
        if path == "/status":
            size = int(q.get("size", 32))
            return self.reply(int(q["code"]), [("X-Where", "error")], b"E" * size)
        if path == "/flaky":
            if count("flaky" + q["key"]) <= int(q["n"]):
                return self.reply(503, body=b"busy")
            return self.reply(200, body=b"fine")
        if path == "/redirect":
            return self.reply(int(q.get("code", 302)), [("Location", q["to"]), ("X-Hop", "1")], b"moved")
        if path == "/loop":
            return self.reply(302, [("Location", "/loop")])
        if path == "/cookie-set":
            return self.reply(302, [("Location", "/echo"), ("Set-Cookie", "t=12; Path=/")])
        if path == "/slow":
            time.sleep(float(q["delay"]))
            return self.reply(200, body=b"late")
        if path == "/stall":
            size = int(q["size"])
            self.reply(200, body=pat_bytes(0, size // 2), length=size)
            self.wfile.flush()
            time.sleep(float(q.get("delay", 8)))
            self.close_connection = True
            return
        if path == "/trickle":
            n, every = int(q["n"]), float(q["every"])
            self.send_response(200)
            self.send_header("Content-Length", str(n))
            self.end_headers()
            for i in range(n):
                time.sleep(every)
                self.wfile.write(PAT[i:i + 1])
                self.wfile.flush()
            return
        if path == "/cut":
            size = int(q["size"])
            if q.get("chunked"):   # no last chunk
                self.send_response(200)
                self.send_header("Transfer-Encoding", "chunked")
                self.end_headers()
                data = pat_bytes(0, size // 2)
                self.wfile.write(b"%x\r\n" % len(data) + data + b"\r\n")
            else:
                self.reply(200, body=pat_bytes(0, size // 2), length=size)
            return self.drop()
        if path == "/chunked":
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            size = int(q["size"])
            data = pat_bytes(0, size)
            return self.send_chunked(data[i:i + 7001] for i in range(0, size, 7001))
        if path == "/gzip":
            # enc=gzip|deflate|br, force: encode unasked, cut: stop half way (HTTP framing still whole),
            # multi: two gzip members, empty: no bytes at all, chunked: chunked framing.
            data = pat_bytes(0, int(q["size"]))
            seen = self.headers.get("Accept-Encoding", "")
            enc = q.get("enc", "gzip")
            head = [("X-Seen-Accept-Encoding", seen)]
            if "gzip" in seen or q.get("force"):
                head.append(("Content-Encoding", enc))
                if q.get("multi"):
                    half = len(data) // 2
                    data = gzip.compress(data[:half]) + gzip.compress(data[half:])
                elif enc == "deflate":
                    data = zlib.compress(data)
                elif enc != "br":
                    data = gzip.compress(data)
                if q.get("cut"):
                    # Two members: cut inside the second. At the joint it would be a complete gzip file.
                    data = data[:len(data) * 3 // 4] if q.get("multi") else data[:len(data) // 2]
                if q.get("empty"):
                    data = b""
            if q.get("chunked"):
                self.send_response(200)
                for k, v in head:
                    self.send_header(k, v)
                self.send_header("Transfer-Encoding", "chunked")
                self.end_headers()
                return self.send_chunked(data[i:i + 7001] for i in range(0, len(data), 7001))
            return self.reply(int(q.get("code", 200)), head, data)
        if path == "/silent-close":   # keep-alive offered, then closed behind the client's back
            self.reply(200, body=b"ok")
            self.wfile.flush()
            self.close_connection = True
            return
        self.reply(404, body=b"not found")

    def data(self, q):
        size = int(q.get("size", 1000))
        mode = q.get("mode", "")
        key = mode + q.get("key", "")
        rng = self.requested_range(size)
        probe = rng == (0, 0)
        etag, modified, total = '"v1"', "Tue, 01 Dec 2026 10:00:00 GMT", size
        n = 0 if probe else count(key)

        if mode == "404" and not probe:
            return self.reply(404, body=b"gone")
        if mode == "404all":
            return self.reply(404, body=b"gone")
        if mode == "503all":
            return self.reply(503, body=b"busy")
        if mode == "503" and not probe and n <= int(q["n"]):
            return self.reply(503, body=b"busy")
        if mode == "ignore":
            rng = None
        # "changes": the probe sees v1, later requests see something else.
        if mode == "etag" and not probe:
            etag = '"v%d"' % (n + 1)
        if mode == "lm" and not probe:
            modified = "Tue, 01 Dec 2026 10:00:%02d GMT" % (n % 60)
        if mode == "total" and not probe:
            total = size + 1
        if mode == "mirror" and n == 1:
            etag = '"other"'

        head = [("ETag", etag), ("Last-Modified", modified), ("Accept-Ranges", "bytes")]
        if rng is None:
            self.send_response(200)
            for k, v in head:
                self.send_header(k, v)
            self.send_header("Content-Length", str(size))
            self.end_headers()
            if self.command != "HEAD":
                for piece in pattern(0, size):
                    self.wfile.write(piece)
            return
        a, b = rng
        if a >= size or b < a:
            return self.reply(416, [("Content-Range", "bytes */%d" % size)])
        n_bytes = b - a + 1
        shift = 1 if mode == "badcr" and not probe else 0
        head.append(("Content-Range", "bytes %d-%d/%d" % (a + shift, b + shift, total)))
        if mode == "gzip206" and not probe:
            head.append(("Content-Encoding", "gzip"))
        if not probe:
            half = n_bytes // 2
            if mode == "short_close" or (mode == "drop" and n <= int(q.get("n", 1))):
                self.reply(206, head, pat_bytes(a, half), length=n_bytes)
                return self.drop()
            if mode == "dropalways":
                chunk = int(q["chunk"])
                if n_bytes > chunk:
                    self.reply(206, head, pat_bytes(a, chunk), length=n_bytes)
                    return self.drop()
            if mode == "short_cl":
                return self.reply(206, head, pat_bytes(a, half))
            if mode == "short_chunked":
                self.send_response(206)
                for k, v in head:
                    self.send_header(k, v)
                self.send_header("Transfer-Encoding", "chunked")
                self.end_headers()
                return self.send_chunked([pat_bytes(a, half)])
            if mode == "long":
                return self.reply(206, head, pat_bytes(a, n_bytes + 100))
        self.send_response(206)
        for k, v in head:
            self.send_header(k, v)
        self.send_header("Content-Length", str(n_bytes))
        self.end_headers()
        if self.command != "HEAD":
            for piece in pattern(a, n_bytes):
                self.wfile.write(piece)

    def ipsw(self, index, q):
        name = ipsw_files[index]
        size = os.path.getsize(name)
        rng = self.requested_range(size)
        if rng is None:
            return self.reply(500, body=b"range only")
        a, b = rng
        n_bytes = b - a + 1
        every = int(q.get("dropevery", 0))
        cut = every and n_bytes > 1 and count("ipsw%d" % index) % every == 0
        self.send_response(206)
        self.send_header("ETag", '"ipsw"')
        self.send_header("Content-Range", "bytes %d-%d/%d" % (a, b, size))
        self.send_header("Content-Length", str(n_bytes))
        self.end_headers()
        left = n_bytes // 2 if cut else n_bytes
        with open(name, "rb") as f:
            f.seek(a)
            while left:
                piece = f.read(min(left, 1 << 20))
                if not piece:
                    break
                self.wfile.write(piece)
                left -= len(piece)
        if cut:
            self.drop()


class Server(ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 64
    context = None

    def get_request(self):
        sock, addr = self.socket.accept()
        with lock:
            stats["connections"] += 1
        if self.context:
            sock = self.context.wrap_socket(sock, server_side=True, do_handshake_on_connect=False)
        return sock, addr

    def handle_error(self, request, client_address):
        pass   # clients that hang up or refuse the certificate are part of the test


def openssl(*args):
    subprocess.run(["openssl", *args], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def make_certs(d):
    """A CA and a server certificate for the name localhost only, so 127.0.0.1 is the wrong host."""
    ca, ca_key = os.path.join(d, "ca.pem"), os.path.join(d, "ca.key")
    key, csr, crt, ext = (os.path.join(d, n) for n in ("srv.key", "srv.csr", "srv.pem", "ext.cnf"))
    openssl("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=Test CA",
            "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign",
            "-keyout", ca_key, "-out", ca)
    openssl("req", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=localhost", "-keyout", key, "-out", csr)
    with open(ext, "w") as f:
        f.write("subjectAltName=DNS:localhost\nbasicConstraints=CA:FALSE\nextendedKeyUsage=serverAuth\n")
    openssl("x509", "-req", "-in", csr, "-CA", ca, "-CAkey", ca_key, "-CAcreateserial", "-days", "2",
            "-extfile", ext, "-out", crt)
    return ca, crt, key


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    test, rest = sys.argv[1], sys.argv[2:]
    public = "--public" in rest
    for i, a in enumerate(rest):
        if a == "--ipsw":
            ipsw_files.append(os.path.abspath(rest[i + 1]))
    tmp = tempfile.mkdtemp(prefix="http_test.")
    servers = []
    try:
        ca, crt, key = make_certs(tmp)
        plain = Server(("127.0.0.1", 0), Handler)
        tls = Server(("127.0.0.1", 0), Handler)
        tls.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.context.load_cert_chain(crt, key)
        for s in (plain, tls):
            threading.Thread(target=s.serve_forever, daemon=True).start()
            servers.append(s)
        env = {k: v for k, v in os.environ.items() if not k.lower().endswith("_proxy")}
        args = [test, "--http", str(plain.server_port), "--https", str(tls.server_port), "--ca", ca, "--tmp", tmp]
        if public:
            args.append("--public")
        for i, name in enumerate(ipsw_files):
            args += ["--ipsw", name, str(i)]
        return subprocess.run(args, env=env, timeout=900).returncode
    finally:
        for s in servers:
            s.shutdown()
            s.server_close()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
