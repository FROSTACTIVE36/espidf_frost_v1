"""Macros tab: live tuning of firmware timing and threshold values (main/frost_tune.cpp).

The page lists every value the firmware reports with `FROST TUNE LIST`, grouped by
module (RTC, Scale, Audio, Display, IR), and sends SET / SAVE / RESET over USB serial.
Test buttons send the firmware's EOL commands so the effect of a change can be checked.
"""

import re
import threading
import time

ITEM_RX = re.compile(r"FROST_TUNE: ITEM (.*?) \| (.*)$")
KV_RX = re.compile(r"(\w+)=(\S+)")
KEY_RX = re.compile(r"^[a-z]{2,4}\.[a-z_]{2,12}$")
MODULES = ["RTC", "SCALE", "AUDIO", "DISPLAY", "IR"]

# Test commands the page may send (module -> list of (label, command)).
TESTS = {
    "RTC": [("Read clock", "FROST EOL RTC"), ("Health check", "FROST EOL HEALTH")],
    "SCALE": [("Raw reading", "FROST EOL SCALE RAW"), ("Weight (g)", "FROST EOL SCALE READ"), ("Tare (empty dock)", "FROST EOL SCALE TARE"), ("Health (stuck / no data / overload)", "FROST EOL HEALTH")],
    "AUDIO": [("Play test tone", "FROST EOL AUDIO"), ("Volume max", "FROST BLE SET VOLUME 30"), ("Volume 20", "FROST BLE SET VOLUME 20")],
    "DISPLAY": [("Red", "FROST EOL DISPLAY 0"), ("Green", "FROST EOL DISPLAY 1"), ("Blue", "FROST EOL DISPLAY 2"),
                ("White", "FROST EOL DISPLAY 3"), ("Grid", "FROST EOL DISPLAY 5"), ("Back to normal", "FROST EOL DISPLAY OFF")],
    "IR": [("Read sensor", "FROST EOL IR")],
    "ALL": [("Active errors", "FROST ERR LIST"), ("Re-read values", "FROST TUNE LIST")],
}
ALLOWED = {cmd for tests in TESTS.values() for _, cmd in tests}

# Hardware module switches (FROST MOD ...): errors from an "off" module are ignored by the firmware.
HW_MODULES = ["SCALE", "RTC", "AUDIO", "SD", "WIFI", "BLE", "IR", "DISPLAY", "OTA", "USB", "SERIAL"]
MODS_RX = re.compile(r"MODULES off=(\S+)(?: all=(\S+))?")


class Tune:
    def __init__(self, board):
        self.board = board
        self.lock = threading.Lock()
        self.items = {}         # key -> dict
        self.order = []
        self.listed_at = None
        self.replies = []       # recent FROST_TUNE / FROST_EOL / FROST_ERR lines
        self._pending = {}      # key -> new items while a LIST is arriving
        self.hw_off = None      # list of modules switched off, None until the board reports
        self.hw_all = list(HW_MODULES)

    def on_line(self, line):
        tag = next((t for t in ("FROST_TUNE:", "FROST_EOL:", "FROST_ERR:") if t in line), None)
        if not tag:
            return
        body = line.split(tag, 1)[1].strip()
        if body.startswith(tag):  # some modules repeat their tag inside the message
            body = body[len(tag):].strip()
        with self.lock:
            m = MODS_RX.search(body) if tag == "FROST_ERR:" else None
            if m:
                self.hw_off = [] if m.group(1) == "none" else m.group(1).split(",")
                if m.group(2):
                    self.hw_all = m.group(2).split(",")
            if tag == "FROST_TUNE:":
                m = ITEM_RX.search(line)
                if m:
                    kv = dict(KV_RX.findall(m.group(1)))
                    key = kv.get("key")
                    if key:
                        item = {"key": key, "mod": kv.get("mod", ""), "unit": kv.get("unit", ""), "desc": m.group(2).strip(),
                                "val": _num(kv.get("val")), "def": _num(kv.get("def")), "min": _num(kv.get("min")),
                                "max": _num(kv.get("max")), "saved": kv.get("saved") == "1"}
                        if key not in self.items:
                            self.order.append(key)
                        self.items[key] = item
                    return
                if body.startswith("END"):
                    self.listed_at = time.time()
                m = re.match(r"SET key=(\S+) val=(\S+)", body)
                if m and m.group(1) in self.items:
                    self.items[m.group(1)]["val"] = _num(m.group(2))
            self.replies.append({"t": time.time(), "line": f"{tag} {body}"})
            del self.replies[:-40]

    # -- actions ------------------------------------------------------------------
    def list(self):
        self.board.send_line("FROST TUNE LIST")
        return "Asked the board for its macro values"

    def set(self, key, value):
        key = str(key or "")
        if not KEY_RX.match(key):
            raise ValueError("Unknown key")
        try:
            v = float(value)
        except (TypeError, ValueError):
            raise ValueError("Value must be a number")
        self.board.send_line(f"FROST TUNE SET {key} {v:g}")
        return f"Set {key} = {v:g} (live; Save to keep it after a restart)"

    def save(self):
        self.board.send_line("FROST TUNE SAVE")
        time.sleep(0.3)
        self.board.send_line("FROST TUNE LIST")
        return "Saved changed values on the board (NVS)"

    def reset(self, which):
        which = str(which or "").strip()
        if which and which.upper() not in MODULES and not KEY_RX.match(which):
            raise ValueError("Unknown key or module")
        self.board.send_line(("FROST TUNE RESET " + which).strip())
        time.sleep(0.3)
        self.board.send_line("FROST TUNE LIST")
        return "Back to defaults: " + (which or "all values")

    def modules_list(self):
        self.board.send_line("FROST MOD LIST")
        return "Asked the board which modules are off"

    def module_set(self, name, on):
        name = str(name or "").upper()
        if name == "ALL" and on:
            self.board.send_line("FROST MOD ALL ON")
            return "All modules on: every error is reported again"
        if name not in HW_MODULES:
            raise ValueError("Unknown module")
        self.board.send_line(f"FROST MOD {'ON' if on else 'OFF'} {name}")
        return f"{name} {'on: its errors are reported' if on else 'off: its errors are ignored'} (saved on the board)"

    def test(self, cmd):
        if cmd not in ALLOWED:
            raise ValueError("Unknown test command")
        self.board.send_line(cmd)
        return f"Sent {cmd}"

    def status(self):
        with self.lock:
            return {"items": [self.items[k] for k in self.order], "listed_at": self.listed_at,
                    "replies": list(self.replies), "tests": TESTS, "modules": MODULES,
                    "hw_off": self.hw_off, "hw_all": self.hw_all,
                    "attached": bool(self.board.ser)}


def _num(text):
    try:
        return float(text)
    except (TypeError, ValueError):
        return None
