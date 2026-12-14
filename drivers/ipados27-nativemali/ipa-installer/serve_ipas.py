#!/usr/bin/env python3
"""Threaded HTTP server for TB375FC prepared IPAs with live /_log telemetry endpoint."""
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import sys
import time

ROOT = Path("/Users/imagination/Documents/Unixnu/local-artifacts/ipados27-bringup/m2d-root/ipas-prepared")
LOGF = Path("/Users/imagination/Documents/Unixnu/local-artifacts/ipados27-bringup/m2d-root/live-m21-http-ipa.log")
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


def main():
    srv = ThreadingHTTPServer(("0.0.0.0", 8765), Handler)
    print(f"Serving {ROOT} on 0.0.0.0:8765 (with POST /_log) ...", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
