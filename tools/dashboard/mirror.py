"""Live mirror of the board's round display, for the FROST console.

The firmware (main/display_mirror.cpp) streams frames over the serial console
while the console keeps asking for them:

    FROST MIRROR ON <fps> <scale>   (resent every 10 s; the board stops 30 s after the last one)
    FROST MIRROR OFF | SNAP

    FMIR F <seq> <w> <h> <bytes> <crc32>
    FMIR D <seq> <offset> <base64>
    FMIR E <seq>

Frame bytes are PackBits RLE of little-endian RGB565; the browser decodes them.
"""

import base64
import binascii
import threading
import time
import zlib

RENEW_S = 10        # resend ON this often while someone is watching
WATCH_S = 4         # a page poll counts as "watching" for this long
IDLE_OFF_S = 8      # send OFF once nobody has watched for this long


class Mirror:
    def __init__(self, board):
        self.board = board
        self.lock = threading.Lock()
        self.partial = None
        self.frame = None            # {"seq", "w", "h", "data" (base64), "at", "bytes"}
        self.times = []              # arrival times, for the fps readout
        self.dropped = 0
        self.want = {"at": 0, "fps": 4, "scale": 2}
        self.sent = {"at": 0, "fps": None, "scale": None, "on": False}
        self.note = None
        self.tick_lock = threading.Lock()
        threading.Thread(target=self._keepalive, daemon=True).start()

    # Board calls this for every FMIR line (they never reach the serial log).
    def on_line(self, line):
        parts = line.split(" ")
        if len(parts) < 3:
            return
        kind = parts[1]
        try:
            if kind == "F" and len(parts) >= 7:
                self.partial = {"seq": int(parts[2]), "w": int(parts[3]), "h": int(parts[4]),
                                "bytes": int(parts[5]), "crc": int(parts[6], 16), "chunks": {}}
            elif kind == "D" and len(parts) >= 5 and self.partial and int(parts[2]) == self.partial["seq"]:
                self.partial["chunks"][int(parts[3])] = base64.b64decode(parts[4], validate=True)
            elif kind == "E" and self.partial and int(parts[2]) == self.partial["seq"]:
                self._finish(self.partial)
                self.partial = None
        except (ValueError, binascii.Error):
            self.dropped += 1
            self.partial = None

    def _finish(self, p):
        data = b"".join(p["chunks"][k] for k in sorted(p["chunks"]))
        if len(data) != p["bytes"] or zlib.crc32(data) != p["crc"]:
            self.dropped += 1
            return
        now = time.time()
        with self.lock:
            self.frame = {"seq": p["seq"], "w": p["w"], "h": p["h"], "bytes": len(data),
                          "data": base64.b64encode(data).decode("ascii"), "at": now}
            self.times = [t for t in self.times if now - t < 5] + [now]

    def watch(self, fps, scale):
        """A page is showing the mirror: keep the stream on with these settings."""
        self.want = {"at": time.time(), "fps": max(1, min(8, int(fps))), "scale": max(1, min(3, int(scale)))}
        self._tick()

    def snap(self):
        self.board.send_line("FROST MIRROR SNAP")

    def _send(self, text):
        try:
            self.board.send_line(text)
            self.note = None
            return True
        except Exception as exc:  # monitor not attached
            self.note = str(exc)
            return False

    def board_restarted(self):
        """The board rebooted, so its mirror is off: ask again on the next tick."""
        self.sent["on"] = False
        self.partial = None

    def _tick(self):
        with self.tick_lock:
            self._tick_locked()

    def _tick_locked(self):
        now, w, s = time.time(), self.want, self.sent
        attached = self.board.ser is not None
        if not attached:
            s["on"] = False
            return
        watching = now - w["at"] < WATCH_S
        if watching:
            changed = (w["fps"], w["scale"]) != (s["fps"], s["scale"])
            if not s["on"] or changed or now - s["at"] > RENEW_S:
                if self._send(f"FROST MIRROR ON {w['fps']} {w['scale']}"):
                    s.update(at=now, fps=w["fps"], scale=w["scale"], on=True)
        elif s["on"] and now - w["at"] > IDLE_OFF_S:
            if self._send("FROST MIRROR OFF"):
                s.update(at=now, on=False, fps=None, scale=None)

    def _keepalive(self):
        while True:
            time.sleep(1)
            try:
                self._tick()
            except Exception:
                pass

    def status(self, since=0):
        now = time.time()
        with self.lock:
            f = self.frame
            fps = round((len(self.times) - 1) / (self.times[-1] - self.times[0]), 1) if len(self.times) > 1 else 0.0
        out = {"on": self.sent["on"], "fps": fps if f and now - f["at"] < 5 else 0.0, "dropped": self.dropped,
               "attached": self.board.ser is not None, "note": self.note, "now": now}
        if f:
            out.update(seq=f["seq"], w=f["w"], h=f["h"], bytes=f["bytes"], at=f["at"])
            if f["seq"] != since:
                out["data"] = f["data"]
        return out
