"""FROST Aqua Console: a local web console for the FROST Aqua (ESP32-C3) board.

    python server.py                       # then open http://127.0.0.1:8766
    python server.py --aqua-port COM12     # connect to this port at start
    python server.py --port 9000

Needs Python 3.9+ and pyserial (pip install pyserial) for USB. Bluetooth (Web Bluetooth) and the
simulated Aqua work in Chrome or Edge without it. The Aura console uses port 8765, so this one
defaults to 8766 and both can run at once, each with its own board on its own COM port.
Building and flashing looks for Aqua firmware folders (PlatformIO or ESP-IDF) next to this folder,
for example a clone of frost-aqua-firmware.
"""
import argparse
import json
import os
import secrets
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import aqua  # noqa: E402

OUT = os.path.join(HERE, "out")


def load_token():
    """Keep the page token across restarts so open tabs keep working (out/ is not committed)."""
    path = os.path.join(OUT, "console_token.txt")
    try:
        with open(path, encoding="utf-8") as fh:
            tok = fh.read().strip()
        if len(tok) >= 24:
            return tok
    except OSError:
        pass
    tok = secrets.token_urlsafe(24)
    os.makedirs(OUT, exist_ok=True)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(tok)
    return tok


TOKEN = load_token()
AQUA = None


def act(name, body):
    if name == "aqua_connect":
        return AQUA.connect(body.get("port"))
    if name == "aqua_disconnect":
        return AQUA.disconnect()
    if name == "aqua_find":
        dev = AQUA.find()
        if not dev:
            raise RuntimeError("No Aqua answered on the ESP32 USB ports")
        return AQUA.connect(dev)
    if name == "aqua_send":
        return AQUA.send_line(body.get("line"))
    if name == "aqua_reset":
        return AQUA.reset()
    if name == "aqua_flash":
        return AQUA.flash_start(body.get("dir"), bool(body.get("flash", True)))
    raise ValueError(f"Unknown action {name}")


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def send(self, code, obj, ctype="application/json"):
        data = obj if isinstance(obj, bytes) else json.dumps(obj, default=str).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def page(self, name):
        with open(os.path.join(HERE, "web", name), encoding="utf-8") as fh:
            html = fh.read().replace("__FROST_TOKEN__", TOKEN)
        return self.send(200, html.encode(), "text/html; charset=utf-8")

    def do_GET(self):
        u = urlparse(self.path)
        try:
            if u.path in ("/", "/index.html", "/aqua"):
                return self.page("aqua.html")
            if u.path == "/aqua/display":
                return self.page("aqua_display.html")
            if u.path == "/api/aqua":
                since = int((parse_qs(u.query).get("since") or ["0"])[0] or 0)
                return self.send(200, {**AQUA.status(brief=False), **AQUA.since(since)})
            if u.path == "/api/live":
                return self.send(200, {"aqua": AQUA.status()})
            return self.send(404, {"error": "not found"})
        except (ConnectionAbortedError, ConnectionResetError, BrokenPipeError):
            pass
        except Exception as exc:
            return self.send(500, {"error": str(exc)})

    def do_POST(self):
        u = urlparse(self.path)
        # Only this PC's pages may act on the board.
        if self.headers.get("X-Frost-Token") != TOKEN or self.headers.get("Host", "").split(":")[0] not in ("127.0.0.1", "localhost"):
            return self.send(403, {"error": "Reload the page and try again"})
        if not u.path.startswith("/api/act/"):
            return self.send(404, {"error": "not found"})
        try:
            length = int(self.headers.get("Content-Length") or 0)
            body = json.loads(self.rfile.read(length) or b"{}")
            return self.send(200, {"ok": True, "output": act(u.path.rsplit("/", 1)[1], body)})
        except Exception as exc:
            return self.send(400, {"ok": False, "output": str(exc)})


def main():
    global AQUA
    ap = argparse.ArgumentParser(description="FROST Aqua console")
    ap.add_argument("--port", type=int, default=8766, help="web port (default 8766; the Aura console uses 8765)")
    ap.add_argument("--aqua-port", help="Aqua serial port, e.g. COM12 (default: the one picked in the page)")
    ap.add_argument("--avoid-port", action="append", default=[], help="a COM port never to open (e.g. the Aura board's)")
    args = ap.parse_args()
    avoid = set(args.avoid_port)
    AQUA = aqua.Aqua(OUT, os.path.dirname(HERE), args.aqua_port,
                     aura_port=lambda: next(iter(avoid), None))

    class Server(ThreadingHTTPServer):
        allow_reuse_address = os.name != "nt"

    try:
        srv = Server(("127.0.0.1", args.port), Handler)
    except OSError as exc:
        print(f"Port {args.port} is already in use ({exc}). Is the Aqua console already running?")
        sys.exit(1)
    print(f"FROST Aqua console: http://127.0.0.1:{args.port}  Ctrl+C to stop.")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
