# serve.py + server-side link shaping: one byte bucket per Host header (separate hosts like 127.0.0.1 vs localhost
# give two local clients independent rate limits) + per-request delay = RTT.
#   python3 tools/shaped.py <site dir> <port> [bytes/s]   (needs web/serve.py next to it or in ../web)
# GET /__shape?rate=<B/s>&rtt=<ms> changes it live (rate 0 = unshaped). Every body: BODY start end bytes path range dest
import os, sys, time, threading
sys.path[:0] = [os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'web')]
from functools import partial
from urllib.parse import urlparse, parse_qs
from serve import Handler, ThreadingHTTPServer
root, port = sys.argv[1], int(sys.argv[2])
S = {'rate': int(sys.argv[3]) if len(sys.argv) > 3 else 0, 'rtt': 0.060}
lock = threading.Lock(); next_slot = {}; ST = {'last': time.time(), 'active': 0, 'bytes': 0}
import json
class Lab(Handler):
    def log_message(self, *a): pass
    def do_GET(self):
        u = urlparse(self.path)
        if u.path == '/__shape':
            q = parse_qs(u.query); S['rate'] = int(q.get('rate', ['0'])[0]); S['rtt'] = int(q.get('rtt', ['60'])[0]) / 1000
            print(f'SHAPE {time.time():.3f} rate={S["rate"]} rtt={S["rtt"]}', flush=True)
            self.send_response(204); self.end_headers(); return
        if u.path == '/__stat':
            b = json.dumps({'active': ST['active'], 'idle': time.time() - ST['last'], 'bytes': ST['bytes']}).encode()
            self.send_response(200); self.send_header('Content-Length', str(len(b))); self.end_headers(); self.wfile.write(b); return
        if S['rate'] and self.headers.get('Upgrade') is None: time.sleep(S['rtt'])
        return super().do_GET()
    def send_head(self):
        path = self.translate_path(self.path)
        if path.endswith('.wasm') and os.path.exists(path + '.br'):
            tag = '"' + str(os.stat(path).st_mtime_ns) + '"'
            if self.headers.get('If-None-Match') == tag:
                self.send_response(304); self.send_header('ETag', tag); self.end_headers(); return None
            f = open(path + '.br', 'rb')
            self.send_response(200); self.send_header('ETag', tag); self.send_header('Content-Type', 'application/wasm')
            self.send_header('Content-Encoding', 'br'); self.send_header('Content-Length', str(os.fstat(f.fileno()).st_size))
            self.end_headers(); return f
        if path.endswith('.js') and os.path.exists(path):   # prod: Cache-Control no-cache + ETag -> 304 revalidations
            tag = '"js' + str(os.stat(path).st_mtime_ns) + '"'
            if self.headers.get('If-None-Match') == tag:
                self.send_response(304); self.send_header('ETag', tag); self.send_header('Cache-Control', 'no-cache'); self.end_headers(); return None
            f = open(path, 'rb')
            self.send_response(200); self.send_header('ETag', tag); self.send_header('Cache-Control', 'no-cache')
            self.send_header('Content-Type', 'text/javascript'); self.send_header('Content-Length', str(os.fstat(f.fileno()).st_size))
            self.end_headers(); return f
        return super().send_head()
    def copyfile(self, source, output):
        start = time.time(); count = 0; ST['active'] += 1
        try:
            while data := source.read(32768):
                r = S['rate']
                if r:
                    with lock:
                        h = self.headers.get('Host', '')
                        next_slot[h] = max(time.monotonic(), next_slot.get(h, 0.0)) + len(data) / r
                        delay = next_slot[h] - time.monotonic()
                    time.sleep(max(0, delay))
                output.write(data); count += len(data); ST['bytes'] += len(data); ST['last'] = time.time()
        except (BrokenPipeError, ConnectionResetError) as err:
            print(f'ABORT {self.path} {type(err).__name__}', file=sys.stderr, flush=True)
        finally:
            ST['active'] -= 1; ST['last'] = time.time()
            print(f'BODY {start:.3f} {time.time():.3f} {count} {self.path} {self.headers.get("Range","-")} {self.headers.get("Sec-Fetch-Dest","-")} {self.headers.get("Host","-")}', flush=True)
class LabServer(ThreadingHTTPServer):
    request_queue_size = 64
    daemon_threads = True
print('shaped serving', root, port, flush=True)
LabServer(('127.0.0.1', port), partial(Lab, directory=root)).serve_forever()
