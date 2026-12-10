"""Audio upload diagnostics: follows the board's serial log while the mobile app sends audio.

Keeps every line that belongs to the transfer (BLE link and commands, upload mode, Wi-Fi, SD card hand-over,
HTTP requests, results) and tracks the steps of the flow in docs/AUDIO_UPLOAD.md, so the Console's
"Audio upload log" page can show where a transfer stops and why. The upload token is never shown in full.
"""
import collections
import re
import threading
import time

TOKEN_RX = re.compile(r"(token=)([0-9a-fA-F]{8,})")
STEP_IDS = ["ble", "start", "network", "card", "ready", "http", "receive", "result", "stop"]

# (pattern, category). The first match decides the category of a line.
KEEP = [
    (re.compile(r"FROST_BLE: (BLE connected|BLE disconnected|Connection failed|MTU updated)"), "ble"),
    (re.compile(r"FROST_BLE: Command received: AUDIO:"), "ble_cmd"),
    (re.compile(r"FROST_BLE: Status: (AUDIO|TRACKS|DEVICE_ID|OK:AUDIO|ERROR:AUDIO)"), "ble_reply"),
    (re.compile(r"FROST_BLE: Command received:"), "ble_cmd_other"),
    (re.compile(r"AUDIO_UPLOAD: HTTP"), "http"),
    (re.compile(r"AUDIO_UPLOAD: "), "upload"),
    (re.compile(r"SD_SHARE: |sdmmc|sdspi|vfs_fat", re.I), "card"),
    (re.compile(r"WIFI|wifi:|Wi-Fi|esp_netif|sta ip|softAP|station: .* (join|leave)", re.I), "wifi"),
    (re.compile(r"DFPLAYER|dfplayer|AUDIO_MGR|audio_manager", re.I), "player"),
    (re.compile(r"httpd", re.I), "http"),
    (re.compile(r"\bOTA\b"), "ota"),
    (re.compile(r"Guru Meditation|abort\(\)|Backtrace:|rst:0x", re.I), "crash"),
]


def redact(line):
    return TOKEN_RX.sub(lambda m: m.group(1) + "…" + m.group(2)[-4:], line)


def level_of(line):
    if line.startswith("E (") or "ERROR" in line or "failed" in line.lower() or " 4" in line and "HTTP reply" in line:
        return "error"
    if line.startswith("W (") or "HTTP reply" in line:
        return "warn"
    return "info"


class AudioDiag:
    def __init__(self, board=None):
        self.board = board
        self.lock = threading.Lock()
        self.lines = collections.deque(maxlen=4000)
        self.seq = 0
        self.reset_session()
        self.ble = {"connected": None, "mtu": None, "at": None}

    def reset_session(self):
        self.session = {"started_at": None, "mode": None, "ip": None, "ssid": None, "token_tail": None,
                        "status_polls": 0, "http": [], "files": [], "errors": [], "state": None,
                        "steps": {k: None for k in STEP_IDS}}

    def _step(self, key, ok, text):
        st = self.session["steps"]
        st[key] = {"ok": ok, "text": text, "at": time.time()}

    def on_line(self, line):
        if "Command=0x42" in line or "SYSTEM: state=" in line:   # periodic DFPlayer status query / CPU report
            return
        cat = next((c for rx, c in KEEP if rx.search(line)), None)
        if cat is None or cat == "ble_cmd_other":
            # still note any command, so "the app never sent an AUDIO command" can be told apart from "nothing at all"
            if cat == "ble_cmd_other" and "JSON_CHUNK" not in line:
                with self.lock:
                    self._add(line, "ble_cmd")
            return
        with self.lock:
            self._add(line, cat)
            self._track(line, cat)

    def _add(self, line, cat):
        self.seq += 1
        self.lines.append({"seq": self.seq, "t": time.time(), "cat": cat, "level": level_of(line), "line": redact(line)})

    def _track(self, line, cat):
        s = self.session
        if cat == "ble":
            if "BLE connected" in line:
                self.ble.update(connected=True, at=time.time())
                self._step("ble", True, "Phone connected over BLE")
            elif "BLE disconnected" in line:
                self.ble.update(connected=False, at=time.time())
                if s["started_at"] and not s["steps"]["stop"]:
                    s["errors"].append("BLE disconnected during upload mode (the board keeps upload mode for 2 min)")
            elif "MTU updated" in line:
                m = re.search(r"MTU updated: (\d+)", line)
                self.ble["mtu"] = int(m.group(1)) if m else None
            elif "Connection failed" in line:
                self._step("ble", False, "BLE connection failed")
            return
        if cat == "ble_cmd":
            if "AUDIO:UPLOAD_START" in line:
                self.reset_session()
                s = self.session
                s["started_at"] = time.time()
                self._step("ble", True, "App sent " + line.split("Command received: ", 1)[-1].strip())
            elif "AUDIO:UPLOAD_STATUS" in line:
                s["status_polls"] += 1
            return
        if cat in ("upload", "ble_reply"):
            m = re.search(r"(AUDIO_UPLOAD_[A-Z_]+[^\r\n]*)", line)
            state = m.group(1).strip() if m else None
            if state:
                s["state"] = redact(state)
            if state and state.startswith("AUDIO_UPLOAD_STARTED"):
                if not s["started_at"]:
                    self.reset_session(); s = self.session; s["started_at"] = time.time()
                self._step("start", True, "Upload mode started")
            elif state and state.startswith("AUDIO_UPLOAD_READY"):
                r = re.search(r"mode=(\w+)(?: ssid=(\S+))? ip=(\S+) port=(\d+) token=([0-9a-fA-F]+)", state)
                if r:
                    s.update(mode=r.group(1), ssid=r.group(2), ip=r.group(3), token_tail=r.group(5)[-4:])
                    self._step("network", True, f"{'Home Wi-Fi' if r.group(1) == 'home' else 'Access point ' + (r.group(2) or '')}, IP {r.group(3)}")
                self._step("card", True, "SD card on the ESP32")
                self._step("ready", True, "Ready, waiting for the phone's HTTP upload")
            elif state and state.startswith("AUDIO_UPLOAD_BUSY"):
                self._step("receive", True, "Receiving a file")
            elif state and state.startswith("AUDIO_UPLOAD_OK"):
                s["files"].append(redact(state[len("AUDIO_UPLOAD_OK:"):]))
                self._step("receive", True, "File received")
                self._step("result", True, "Saved " + state[len("AUDIO_UPLOAD_OK:"):])
            elif state and state.startswith("AUDIO_UPLOAD_ERROR"):
                reason = state.split(":", 1)[-1]
                s["errors"].append(reason)
                key = {"HOME_WIFI": "network", "NO_WIFI_CREDENTIALS": "network", "WIFI_AP": "network",
                       "SD_MOUNT": "card", "SERVER": "ready", "OTA_BUSY": "start", "BUSY": "start"}.get(reason.split()[0], "result")
                self._step(key, False, reason)
            elif state and (state.startswith("AUDIO_UPLOAD_STOPPED") or state.startswith("AUDIO_UPLOAD_STOPPING")):
                self._step("stop", True, "Upload mode ended")
            if "Upload mode ended" in line:
                self._step("stop", True, line.split("Upload mode ended", 1)[-1].strip(" ()") or "Upload mode ended")
            if "Home Wi-Fi not reachable" in line:
                self._step("network", False, "Home Wi-Fi not reachable, trying the access point")
            if "Card hand-over timed out" in line:
                self._step("card", False, "SD card hand-over timed out")
            if "Receiving " in line and "KB" not in line:
                self._step("receive", True, line.split("AUDIO_UPLOAD: ", 1)[-1])
            if "ended early" in line:
                s["errors"].append(line.split("AUDIO_UPLOAD: ", 1)[-1])
            return
        if cat == "http":
            if "AUDIO_UPLOAD: HTTP reply" in line:
                rep = line.split("HTTP reply ", 1)[-1]
                s["errors"].append("HTTP " + rep)
                if s["http"]:
                    s["http"][-1]["reply"] = rep
                return
            m = re.search(r"HTTP (\w+) (\S+) from (\S+) len=(\d+) type=(.*?) token=(\w+)", line)
            if m:
                s["http"].append({"at": time.time(), "method": m.group(1), "path": m.group(2), "from": m.group(3),
                                  "len": int(m.group(4)), "type": m.group(5), "token": m.group(6), "reply": None})
                if m.group(1) != "OPTIONS":
                    self._step("http", m.group(6) == "ok",
                               f"{m.group(1)} {m.group(2)} from {m.group(3)}, {int(m.group(4)) // 1024} KB, token {m.group(6)}")
            return
        if cat == "card" and "SD card mounted" in line:
            self._step("card", True, line.split("SD_SHARE: ", 1)[-1])
        if cat == "card" and ("failed" in line.lower()) and s["started_at"]:
            s["errors"].append(line.split(": ", 1)[-1])
        if cat == "wifi" and "Wi-Fi connect failed" in line:
            self._step("network", False, line.split(": ", 1)[-1])

    def since(self, seq):
        with self.lock:
            lines = [x for x in self.lines if x["seq"] > seq]
            return {"seq": self.seq, "lines": lines[-1500:], "session": self.session, "ble": dict(self.ble)}

    def clear(self):
        with self.lock:
            self.lines.clear()
            self.reset_session()
        return "cleared"

    def text(self):
        with self.lock:
            return "\n".join(time.strftime("%H:%M:%S", time.localtime(x["t"])) + f" [{x['cat']}] " + x["line"] for x in self.lines)
