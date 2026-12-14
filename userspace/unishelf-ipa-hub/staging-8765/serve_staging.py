#!/usr/bin/env python3
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import time

ROOT = Path(__file__).resolve().parent
LOGF = ROOT / "install.log"
LOGF.write_text("")

class Handler(SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(ROOT), **kwargs)

    def do_POST(self):
        if self.path == "/_log":
            n = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(n).decode("utf-8", errors="replace").rstrip("\r\n")
            ts = time.strftime("%H:%M:%S")
            line = f"[TABLET {ts}] {body}"
            print(line, flush=True)
            with LOGF.open("a") as f:
                f.write(line + "\n")
            self.send_response(200)
            self.send_header("Content-Length", "2")
            self.end_headers()
            self.wfile.write(b"OK")
            return
        self.send_response(404)
        self.end_headers()

    def log_message(self, fmt, *args):
        if args and "/_log" in str(args[0]):
            return
        ts = time.strftime("%H:%M:%S")
        line = f"[HTTP {ts}] {self.address_string()} {fmt % args}"
        print(line, flush=True)
        with LOGF.open("a") as f:
            f.write(line + "\n")

if __name__ == "__main__":
    srv = ThreadingHTTPServer(("0.0.0.0", 8765), Handler)
    print(f"Serving {ROOT} on 0.0.0.0:8765 ...", flush=True)
    srv.serve_forever()
