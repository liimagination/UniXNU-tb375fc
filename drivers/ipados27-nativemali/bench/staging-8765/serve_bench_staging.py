#!/usr/bin/env python3
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import json, time

ROOT = Path(__file__).resolve().parent
LOGF = ROOT / "install.log"
REPORTF = ROOT / "malibench-report.json"
LOGF.write_text("")

class Handler(SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(ROOT), **kwargs)

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(n)
        ts = time.strftime("%H:%M:%S")
        if self.path == "/_log":
            body = raw.decode("utf-8", errors="replace").rstrip("\r\n")
            line = f"[TABLET {ts}] {body}"
            print(line, flush=True)
            with LOGF.open("a") as f:
                f.write(line + "\n")
            self.send_response(200)
            self.send_header("Content-Length", "2")
            self.end_headers()
            self.wfile.write(b"OK")
            return
        if self.path == "/_bench":
            REPORTF.write_bytes(raw)
            line = f"[BENCH {ts}] RECEIVED MaliBench report ({len(raw)} B) -> {REPORTF}"
            print(line, flush=True)
            with LOGF.open("a") as f:
                f.write(line + "\n")
            try:
                rep = json.loads(raw.decode("utf-8"))
                for it in rep.get("items", []):
                    print(f"  {it['id']:3s} {it['title']:28s} {it['value']:8.2f} {it['unit']:9s} ({it.get('detail','')})", flush=True)
            except Exception as e:
                print(f"  parse err: {e}", flush=True)
            self.send_response(200)
            self.send_header("Content-Length", "2")
            self.end_headers()
            self.wfile.write(b"OK")
            return
        self.send_response(404)
        self.end_headers()

    def log_message(self, fmt, *args):
        if args and ("/_log" in str(args[0]) or "/_bench" in str(args[0])):
            return
        ts = time.strftime("%H:%M:%S")
        line = f"[HTTP {ts}] {self.address_string()} {fmt % args}"
        print(line, flush=True)
        with LOGF.open("a") as f:
            f.write(line + "\n")

if __name__ == "__main__":
    srv = ThreadingHTTPServer(("0.0.0.0", 8765), Handler)
    print(f"Serving MaliBench staging + /_bench collector on 0.0.0.0:8765 ...", flush=True)
    srv.serve_forever()
