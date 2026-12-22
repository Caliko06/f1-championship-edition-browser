#!/usr/bin/env python3
"""Static file server for FCE web builds (stdlib only): COOP/COEP, Range 206/416, .brc chunks, /perf.

Online routes (/rooms, /rooms/*, /room, /room/*, /practice, /practice/*) are proxied to the single
source of truth: deploy/worker.mjs via deploy/dev_server.mjs (or F1CE_ONLINE_UPSTREAM=host:port).

    python3 web/serve.py [dir=.] [port=8080] [host=127.0.0.1]
"""
import atexit, errno, http.client, json, os, re, signal, socket, subprocess, sys, threading, time, urllib.parse
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer

RANGE_RE = re.compile(r"^bytes=(\d*)-(\d*)$")
BRC_RE = re.compile(r"^/PS3_GAME/.+\.brc/\d+$")
UNSATISFIABLE = "416"
# Mirrors deploy/worker.mjs: brotli -q 11 siblings (<name>.br) served as-is to a GET that accepts br, and
# f1ce*.wasm?v=<hex stamp> answered immutable so V8 keeps the wasm code cache; the bare URL stays uncached.
PRECOMPRESSED = {"/f1ce.wasm": "application/wasm", "/f1ce_online.wasm": "application/wasm",
                 "/shader_seed.bin": "application/octet-stream"}
VERSIONED = ("/f1ce.wasm", "/f1ce_online.wasm")
VERSION_RE = re.compile(r"^[0-9a-fA-F]{8,64}$")
IMMUTABLE = "public, max-age=31536000, immutable"


def accepts_br(value):
    for part in (value or "").split(","):
        coding, *params = [x.strip() for x in part.strip().lower().split(";")]
        q = next((x for x in params if x.startswith("q=")), None)
        try:
            if coding == "br" and (q is None or float(q[2:]) > 0):
                return True
        except ValueError:
            continue
    return False


def is_versioned(raw):
    path, _, query = raw.partition("?")
    v = urllib.parse.parse_qs(query).get("v", [""])[0]
    return path in VERSIONED and bool(VERSION_RE.match(v))
HOST_LAST, HOST_WARNED = {}, False
ONLINE_PREFIXES = ("/rooms", "/room", "/practice", "/names")
DEV_SERVER = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "deploy", "dev_server.mjs")


def complain(where, err):
    print(f"{where}: {type(err).__name__}: {err}", file=sys.stderr, flush=True)


def is_online_path(raw_path):
    return any(raw_path == p or raw_path.startswith(p + "/") for p in ONLINE_PREFIXES)


def parse_range(value, size):
    """(start, end) to serve, None = ignore header and send whole file, UNSATISFIABLE = 416.

    Same rules as deploy/worker.mjs parseRange (RFC 9110 single well-formed range)."""
    m = RANGE_RE.match(value.strip())
    if not m or m.group(1, 2) == ("", ""):
        return None
    first, last = m.group(1, 2)
    if first == "":
        n = int(last)
        if n <= 0:
            return None
        return (max(size - n, 0), size - 1) if size else UNSATISFIABLE
    start = int(first)
    end = int(last) if last else size - 1
    if last and end < start:
        return None
    if start >= size:
        return UNSATISFIABLE
    return start, min(end, size - 1)


def host_line():
    global HOST_WARNED
    load, level, swap, pagein = os.getloadavg()[0], "?", "?", "?"
    try:
        level = subprocess.run(["sysctl", "-n", "kern.memorystatus_level"], capture_output=True, text=True, timeout=2).stdout.strip()
        vm = subprocess.run(["vm_stat"], capture_output=True, text=True, timeout=2).stdout
        now = {k: int(v) for k, v in re.findall(r"^(Swapouts|Pageins):\s+(\d+)", vm, re.M)}
        swap = now["Swapouts"] - HOST_LAST.get("Swapouts", now["Swapouts"])
        pagein = now["Pageins"] - HOST_LAST.get("Pageins", now["Pageins"])
        HOST_LAST.update(now)
    except (OSError, subprocess.SubprocessError, KeyError) as err:
        if not HOST_WARNED:
            HOST_WARNED = True
            complain("perf", err)
    return f"[perf] host ts={time.time() * 1000:.0f} load={load:.1f} memfree={level}% swapouts={swap} pageins={pagein}\n"


def close_socket(sock):
    try:
        sock.shutdown(socket.SHUT_RDWR)
    except OSError as err:
        if err.errno not in (errno.ENOTCONN, errno.EBADF, errno.EINVAL):
            complain("sock shutdown", err)
    try:
        sock.close()
    except OSError as err:
        if err.errno not in (errno.EBADF,):
            complain("sock close", err)


class OnlineBackend:
    """Lazily manages one local deploy/dev_server.mjs process so all online routes execute worker.mjs."""

    def __init__(self):
        self.lock = threading.Lock()
        self.proc = None
        self.addr = None

    def address(self, site_dir):
        override = os.environ.get("F1CE_ONLINE_UPSTREAM", "").strip()
        if override:
            host, _, port_s = override.rpartition(":")
            return (host or "127.0.0.1", int(port_s))
        with self.lock:
            if self.addr and self.proc and self.proc.poll() is None:
                return self.addr
            if not os.path.isfile(DEV_SERVER):
                return None
            with socket.socket() as s:
                s.bind(("127.0.0.1", 0))
                port = s.getsockname()[1]
            cmd = ["node", DEV_SERVER, "--site", os.path.abspath(site_dir), "--port", str(port), "--quiet"]
            self.proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=sys.stderr)
            deadline = time.monotonic() + 10.0
            while time.monotonic() < deadline:
                if self.proc.poll() is not None:
                    self.proc = None
                    raise RuntimeError(f"dev_server.mjs exited early on :{port}")
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                        self.addr = ("127.0.0.1", port)
                        return self.addr
                except OSError:
                    time.sleep(0.03)
            self.stop_locked()
            raise RuntimeError(f"dev_server.mjs did not listen on :{port}")

    def stop_locked(self):
        proc, self.proc, self.addr = self.proc, None, None
        if proc and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=2)

    def stop(self):
        with self.lock:
            self.stop_locked()


BACKEND = OnlineBackend()
atexit.register(BACKEND.stop)


class BoundedReader:
    def __init__(self, fp, remaining):
        self.fp, self.remaining = fp, remaining

    def read(self, n=-1):
        if self.remaining <= 0:
            return b""
        data = self.fp.read(self.remaining if (n is None or n < 0) else min(n, self.remaining))
        self.remaining -= len(data)
        return data

    def close(self):
        self.fp.close()


class Handler(SimpleHTTPRequestHandler):
    # Unbuffered rfile guarantees zero over-read past HTTP headers before raw WebSocket TCP splicing.
    rbufsize = 0
    protocol_version = "HTTP/1.1"
    extensions_map = {
        **SimpleHTTPRequestHandler.extensions_map,
        ".html": "text/html", ".htm": "text/html", ".js": "text/javascript", ".mjs": "text/javascript",
        ".wasm": "application/wasm", ".data": "application/octet-stream", ".json": "application/json",
        ".css": "text/css", ".svg": "image/svg+xml", ".png": "image/png", ".jpg": "image/jpeg",
        ".ico": "image/x-icon", ".webp": "image/webp", ".txt": "text/plain", ".xml": "application/xml",
        ".webmanifest": "application/manifest+json", ".wad": "application/octet-stream", ".bin": "application/octet-stream",
        ".awb": "application/octet-stream",
    }

    def end_headers(self):
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        self.send_header("X-Content-Type-Options", "nosniff")
        req_path = getattr(self, "path", "").split("?", 1)[0]
        if getattr(self, "status", 0) in (200, 206, 304) and is_versioned(getattr(self, "path", "")):
            self.send_header("Cache-Control", IMMUTABLE)
        elif req_path in ("/f1ce.js", "/f1ce_online.js"):
            self.send_header("Cache-Control", "no-cache")
        else:
            self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def send_response(self, code, message=None):
        self.status = code
        super().send_response(code, message)

    def send_json(self, obj, status=200):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def send_text(self, status, text):
        body = text.encode()
        self.send_response(status)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def read_exact(self, length):
        # rbufsize = 0 makes rfile a raw SocketIO whose read(n) may return short on TCP-split POST bodies.
        buf = bytearray()
        while len(buf) < length:
            chunk = self.rfile.read(length - len(buf))
            if not chunk:
                break
            buf.extend(chunk)
        return bytes(buf)

    def read_content_length(self, cap):
        raw_len = self.headers.get("Content-Length")
        if raw_len is None or raw_len == "":
            return 0
        length = int(raw_len)
        if length < 0:
            raise ValueError("negative Content-Length")
        return min(length, cap)

    def proxy_online(self):
        raw_path = self.path.split("?", 1)[0].rstrip("/") or "/"
        try:
            addr = BACKEND.address(self.directory)
        except Exception as err:
            complain("online backend", err)
            return self.send_text(503, "online backend unavailable\n")
        if addr is None:
            if raw_path == "/rooms" and self.command in ("GET", "HEAD"):
                return self.send_json({"active": None, "rooms": [], "players": 0})
            return self.send_text(503, "online backend unavailable\n")
        if self.headers.get("Upgrade", "").lower() == "websocket":
            return self.proxy_ws(addr)
        return self.proxy_http(addr)

    def proxy_http(self, addr):
        try:
            length = self.read_content_length(1 << 20)
        except ValueError as err:
            complain("proxy content-length", err)
            return self.send_text(400, "invalid content-length\n")
        body = self.read_exact(length) if length > 0 else None
        fwd = {k: v for k, v in self.headers.items() if k.lower() not in ("host", "connection", "content-length")}
        fwd["Host"] = f"{addr[0]}:{addr[1]}"
        conn = http.client.HTTPConnection(addr[0], addr[1], timeout=15)
        try:
            conn.request(self.command, self.path, body=body, headers=fwd)
            resp = conn.getresponse()
            data = resp.read()
        except Exception as err:
            complain("proxy http", err)
            return self.send_text(502, "online backend error\n")
        finally:
            conn.close()
        self.send_response(resp.status, resp.reason)
        skip = {
            "connection", "keep-alive", "transfer-encoding", "date", "server", "content-length",
            "cross-origin-opener-policy", "cross-origin-embedder-policy", "cross-origin-resource-policy",
            "x-content-type-options", "cache-control",
        }
        for k, v in resp.getheaders():
            if k.lower() not in skip:
                self.send_header(k, v)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if self.command != "HEAD" and data:
            self.wfile.write(data)

    def proxy_ws(self, addr):
        self.close_connection = True
        upstream = None
        try:
            upstream = socket.create_connection(addr, timeout=10)
            upstream.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            upstream.settimeout(None)
            lines = [f"{self.command} {self.path} HTTP/1.1\r\n", f"Host: {addr[0]}:{addr[1]}\r\n"]
            for k, v in self.headers.items():
                if k.lower() != "host":
                    lines.append(f"{k}: {v}\r\n")
            lines.append("\r\n")
            upstream.sendall("".join(lines).encode("latin-1"))

            def pump(src, dst):
                try:
                    while True:
                        chunk = src.recv(65536)
                        if not chunk:
                            break
                        dst.sendall(chunk)
                except OSError as err:
                    if err.errno not in (errno.EBADF, errno.ECONNRESET, errno.EPIPE, errno.ENOTCONN):
                        complain("ws proxy pump", err)
                finally:
                    try:
                        dst.shutdown(socket.SHUT_WR)
                    except OSError as err:
                        if err.errno not in (errno.ENOTCONN, errno.EBADF, errno.EINVAL):
                            complain("ws proxy shutdown", err)

            t = threading.Thread(target=pump, args=(self.connection, upstream), daemon=True)
            t.start()
            pump(upstream, self.connection)
            t.join(timeout=2)
        except OSError as err:
            complain("ws proxy", err)
        finally:
            if upstream is not None:
                close_socket(upstream)

    def do_OPTIONS(self):
        self.send_response(204)
        self.send_header("Allow", "GET, HEAD, POST, DELETE, OPTIONS")
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_HEAD(self):
        raw_path = self.path.split("?", 1)[0].rstrip("/") or "/"
        if is_online_path(raw_path):
            return self.proxy_online()
        return super().do_HEAD()

    def do_GET(self):
        raw_path = self.path.split("?", 1)[0].rstrip("/") or "/"
        if is_online_path(raw_path):
            return self.proxy_online()
        return super().do_GET()

    def do_POST(self):
        raw_path = self.path.split("?", 1)[0].rstrip("/") or "/"
        if is_online_path(raw_path):
            return self.proxy_online()
        if raw_path.endswith("/perf"):
            try:
                length = self.read_content_length(1 << 20)
            except ValueError as err:
                complain("perf content-length", err)
                return self.send_text(400, "invalid content-length\n")
            body = self.read_exact(length) if length > 0 else b""
            line = host_line().encode()
            with open(os.path.join(self.directory, "..", "perf.log"), "ab") as f:
                f.write(body + line)
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(line)))
            self.end_headers()
            self.wfile.write(line)
            return
        self.refuse_method()

    def do_DELETE(self):
        raw_path = self.path.split("?", 1)[0].rstrip("/") or "/"
        if is_online_path(raw_path):
            return self.proxy_online()
        self.refuse_method()

    def refuse_method(self):
        body = b"method not allowed\n"
        self.send_response(405)
        self.send_header("Allow", "GET, HEAD, POST, DELETE, OPTIONS")
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    do_PUT = do_PATCH = do_CONNECT = do_TRACE = refuse_method

    def send_head(self):
        url_path = urllib.parse.unquote(self.path.split("?", 1)[0])
        if BRC_RE.match(url_path):
            return self.send_brc(url_path)
        path = self.translate_path(self.path)
        if os.path.isdir(path):
            return super().send_head()
        if (url_path in PRECOMPRESSED and self.command == "GET" and not self.headers.get("Range")
                and accepts_br(self.headers.get("Accept-Encoding"))):
            fp = self.open_br_sibling(path)
            if fp is not None:
                self.send_response(200)
                self.send_header("Content-Type", PRECOMPRESSED[url_path])
                self.send_header("Content-Encoding", "br")
                self.send_header("Vary", "accept-encoding")
                self.send_header("Content-Length", str(os.fstat(fp.fileno()).st_size))
                self.end_headers()
                return fp
        try:
            fp = open(path, "rb")
        except OSError:
            self.send_error(404, "File not found")
            return None
        try:
            size, ctype = os.fstat(fp.fileno()).st_size, self.guess_type(path)
            header = None if self.command == "HEAD" else self.headers.get("Range")
            span = parse_range(header, size) if header else None
            if span is UNSATISFIABLE:
                fp.close()
                self.send_response(416)
                self.send_header("Content-Range", f"bytes */{size}")
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return None
            if span is not None:
                start, end = span
                fp.seek(start)
                self.send_response(206)
                self.send_header("Content-Type", ctype)
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
                self.send_header("Content-Length", str(end - start + 1))
                self.end_headers()
                return BoundedReader(fp, end - start + 1)
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Length", str(size))
            self.end_headers()
            return fp
        except Exception:
            fp.close()
            raise

    # <path>.br, only while it is at least as new as <path>: deploy.py leaves f1ce.wasm.br in the site dir and a later
    # local build rewrites f1ce.wasm, so an older sibling is a previous engine, never served in its place.
    def open_br_sibling(self, path):
        try:
            if os.stat(path + ".br").st_mtime < os.stat(path).st_mtime:
                return None
            return open(path + ".br", "rb")
        except OSError:
            return None

    # /PS3_GAME/<path>.brc/<i>: brotli of reader grid chunk i (tools/stage_brc.py, staged under <site>/brc/).
    def send_brc(self, url_path):
        parts = url_path.lstrip("/").split("/")
        if any(p in ("", ".", "..") or "\\" in p for p in parts):
            self.send_error(404, "File not found")
            return None
        try:
            fp = open(os.path.join(self.directory, "brc", *parts), "rb")
        except OSError:
            self.send_error(404, "File not found")
            return None
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Encoding", "br")
        self.send_header("Content-Length", str(os.fstat(fp.fileno()).st_size))
        self.end_headers()
        return fp


class Server(ThreadingHTTPServer):
    request_queue_size = 64


def main(argv):
    directory = argv[1] if len(argv) > 1 else "."
    port = int(argv[2]) if len(argv) > 2 else 8080
    host = argv[3] if len(argv) > 3 else "127.0.0.1"
    if not os.path.isdir(directory):
        sys.exit(f"serve.py: not a directory: {directory}")
    server = Server((host, port), lambda *a, **kw: Handler(*a, directory=directory, **kw))
    server.daemon_threads = True

    def on_term(*_):
        BACKEND.stop()
        raise SystemExit(0)

    signal.signal(signal.SIGTERM, on_term)
    print(f"serving {os.path.abspath(directory)} on http://{host}:{port}/ (COOP/COEP, Range, online->worker.mjs)", flush=True)
    try:
        server.serve_forever()
    except (KeyboardInterrupt, SystemExit):
        print("\nserve.py: stopped", flush=True)
    finally:
        server.server_close()
        BACKEND.stop()


if __name__ == "__main__":
    main(sys.argv)
