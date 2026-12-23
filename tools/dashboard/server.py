#!/usr/bin/env python3
"""Live FROST Aura firmware dashboard, served on this PC.

    python tools/dashboard/server.py            # then open http://127.0.0.1:8765
    python tools/dashboard/server.py --port 9000 --board-port COM8

Shows git versioning, features/bugs mapped to versions and code, prompt history
and checkpoints, the latest JSON files, and the board's live status. Buttons
commit, push to GitHub with your own git login, revert commits and restore
checkpoints. It listens on every address by default (--host), so other PCs on
the same Wi-Fi can open http://<this PC's IP>:8765; --host 127.0.0.1 keeps it
on this PC only. There is no login: anyone who can open the page can use it.
Every action needs the token that only the page it serves knows.

Board status needs pyserial (already in the ESP-IDF Python environment, or
`pip install pyserial`). Without it the rest of the dashboard still works.
"""

import argparse
import collections
import glob
import ipaddress
import json
import os
import re
import secrets
import socket
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import anim  # noqa: E402
import app_data  # noqa: E402
import applink  # noqa: E402
import checkpoint  # noqa: E402
import config_sync  # noqa: E402
import lockcheck  # noqa: E402
import eol  # noqa: E402
import generate  # noqa: E402
import mirror  # noqa: E402
import portal  # noqa: E402
import ota  # noqa: E402
import voices  # noqa: E402
import audio_bridge  # noqa: E402
import audiodiag  # noqa: E402
import sysmon  # noqa: E402
import tune  # noqa: E402
import flasher  # noqa: E402
import aqua  # noqa: E402
import locations  # noqa: E402

try:
    import serial
    from serial.tools import list_ports
except ImportError:  # board panel shows how to enable it
    serial = None
    list_ports = None

ROOT = checkpoint.firmware_root(HERE)   # the Aura firmware checkout (see checkpoint.firmware_root)


# ---- Factory default configuration (Reminders > Default configuration) ----
# The firmware embeds main/assets/default_config.json and applies it when no saved
# configuration exists (first power-on). Saving here rewrites that file; the next build carries it.
DEFAULT_CFG = os.path.join(ROOT, "main", "assets", "default_config.json")


def default_config_read():
    try:
        with open(DEFAULT_CFG, encoding="utf-8") as fh:
            return {"config": json.load(fh), "path": os.path.relpath(DEFAULT_CFG, ROOT).replace(os.sep, "/"),
                    "saved_at": os.path.getmtime(DEFAULT_CFG)}
    except (OSError, ValueError) as e:
        return {"config": None, "path": DEFAULT_CFG, "error": str(e)}


def default_config_save(config):
    if not isinstance(config, dict) or "reminders" not in config:
        raise ValueError("Not a frost-config: no reminders section")
    text = json.dumps(config, indent=2, ensure_ascii=False) + "\n"
    if os.path.exists(DEFAULT_CFG):   # keep the previous default
        bdir = os.path.join(HERE, "out", "default_config_backups")
        os.makedirs(bdir, exist_ok=True)
        stamp = time.strftime("%Y%m%d_%H%M%S")
        with open(DEFAULT_CFG, encoding="utf-8") as src, open(os.path.join(bdir, f"default_config_{stamp}.json"), "w", encoding="utf-8") as dst:
            dst.write(src.read())
    with open(DEFAULT_CFG, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)
    return len(text)
def _load_token():
    # Keep the page token across server restarts, so a Console tab that was
    # already open keeps working after a restart (otherwise every button
    # fails with 403 until the page is reloaded). Stored in out/ (gitignored).
    path = os.path.join(HERE, "out", "console_token.txt")
    try:
        with open(path, encoding="utf-8") as fh:
            tok = fh.read().strip()
        if len(tok) >= 24:
            return tok
    except OSError:
        pass
    tok = secrets.token_urlsafe(24)
    try:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(tok)
    except OSError:
        pass
    return tok


TOKEN = _load_token()
AQUA = None  # aqua.Aqua: the FROST Aqua board on its own COM port (set in main)
# USB bridges seen on FROST boards: CH343/CH340 (WCH), CP210x, FTDI, native ESP32-S3 USB.
ESP_VIDS = {0x1A86: "WCH CH34x", 0x10C4: "Silicon Labs CP210x", 0x0403: "FTDI", 0x303A: "Espressif USB"}
JSON_GLOBS = ["tools/dashboard/out/*.json", "tools/dashboard/features.json", "main/**/*.json", "*.json",
              "build/*.json", "build/config/*.json"]


def git(*args, check=False, timeout=60, strip=True):
    p = subprocess.run(["git", "-C", ROOT, *args], capture_output=True, text=True,
                       encoding="utf-8", errors="replace", timeout=timeout)
    if check and p.returncode:
        raise RuntimeError((p.stderr or p.stdout).strip() or f"git {' '.join(args)} failed")
    return (p.stdout.strip() if strip else p.stdout), p.stderr.strip(), p.returncode


# ---------------------------------------------------------------------------
# Board monitor
# ---------------------------------------------------------------------------
class Board:
    RX = {
        "version": re.compile(r"App version:\s+(\S+)"),
        "state": re.compile(r"STATE: (?:initial=(\w+)|\w+ -> (\w+))"),
        "service": re.compile(r"Service error: E\d+ -> E(\d+)|service error.*E(\d\d)", re.I),
        "reset": re.compile(r"rst:0x[0-9a-f]+ \(([^)]+)\)"),
        "crash": re.compile(r"Guru Meditation|abort\(\) was called|Backtrace:|panic'ed|Stack canary", re.I),
        "gallery": re.compile(r"FROST_DEMO: ((?:Gallery|Journey) (\d+)/(\d+): .*|Gallery finished|Journey finished|Demo mode stopped|Demo request ignored.*|Console listener ready.*)"),
    }

    def __init__(self, forced_port=None):
        self.forced = forced_port
        self.lock = threading.Lock()
        self.lines = collections.deque(maxlen=400)
        self.monitor = False
        self.port = None
        self.ser = None
        self.info = {"demo": None, "demo_supported": None, "state": None, "version": None, "service_error": None, "last_reset": None,
                     "last_crash": None, "last_line_at": None, "opened_at": None, "error": None}
        self.uploader = anim.Uploader(self)
        self.mirror = mirror.Mirror(self)
        self.ota = ota.OtaPush(self, ROOT)
        self.config = config_sync.ConfigPush(self, os.path.join(HERE, "out"))
        self.lockcheck = lockcheck.LockCheck(self, lambda: self.config.saved().get("config"))
        self.applink = applink.AppLink(self)
        self.voices = voices.Voices(self, HERE)
        self.bridge = audio_bridge.AudioBridge(self, self.voices)
        self.audiodiag = audiodiag.AudioDiag(self)
        self.eol = eol.Eol(self, os.path.join(HERE, "out"))
        self.sysmon = sysmon.SysMon(self)
        self.tune = tune.Tune(self)
        self.flasher = flasher.Flasher(self, ROOT, HERE)
        self.locations = locations.Locations(os.path.dirname(ROOT), HERE)
        threading.Thread(target=self._loop, daemon=True).start()

    def ports(self):
        if not list_ports:
            return []
        out = []
        for p in list_ports.comports():
            if p.vid in ESP_VIDS or (self.forced and p.device == self.forced):
                out.append({"device": p.device, "chip": ESP_VIDS.get(p.vid, "USB serial"),
                            "description": p.description, "serial": p.serial_number or ""})
        return out

    def set_monitor(self, on):
        with self.lock:
            self.monitor = bool(on)
            if not on:
                self._close()

    def _close(self):
        if self.ser:
            try:
                self.ser.close()
            except Exception:
                pass
        self.ser = None
        self.info["opened_at"] = None

    def reset(self):
        """Pulse EN through RTS like idf.py does. Needs the monitor attached."""
        with self.lock:
            if not self.ser:
                raise RuntimeError("Attach the serial monitor first")
            self.ser.dtr = False
            self.ser.rts = True
            time.sleep(0.1)
            self.ser.rts = False

    def send_line(self, text):
        """Write one command line to the firmware's serial console."""
        with self.lock:
            if not self.ser:
                raise RuntimeError("Attach the serial monitor first")
            self.ser.write((text + "\n").encode("ascii"))
            self.ser.flush()

    def _parse(self, line):
        if "FROST_BLE: Status:" in line or "Chakra session requested" in line or "Sadhana session requested" in line:
            self.last_ble_reply = (time.time(), line.split(": ", 1)[-1].replace("Status: ", "").strip())   # for the Chakra card
        self.audiodiag.on_line(line)
        self.lockcheck.on_line(line)
        self.applink.on_line(line)
        if "FROST_ANIM:" in line:
            self.uploader.on_line(line)
        if "FROST_BLE:" in line or "JSON configuration" in line or "SCHEDULE " in line:
            self.config.on_line(line)
        if "OTA" in line or "WIFI:" in line or "app_init:" in line:
            self.ota.on_line(line)
        if "FROST_VOICE:" in line:
            self.voices.on_line(line)
        if "FROST_BLE: Status:" in line or "AUDIO_UPLOAD: AUDIO_" in line:
            self.bridge.on_line(line)
        if "FROST_EOL:" in line or "FROST_BLE:" in line or "Demo request ignored" in line:
            self.eol.on_line(line)
        if "FROST_TUNE:" in line or "FROST_EOL:" in line or "FROST_ERR:" in line:
            self.tune.on_line(line)
        for key, rx in self.RX.items():
            m = rx.search(line)
            if not m:
                continue
            val = next((g for g in m.groups() if g), None) if m.groups() else line
            stamp = time.time()
            if key == "state":
                self.info["state"] = val
                self.info["state_at"] = stamp
            elif key == "version":
                self.info["version"] = val
            elif key == "service":
                self.info["service_error"] = None if val in ("00", "0") else f"E{int(val):02d}"
            elif key == "reset":
                self.info["last_reset"] = {"reason": val, "at": stamp}
                self.mirror.board_restarted()
                self.info["state"] = "BOOTING"
            elif key == "gallery":
                text = m.group(1)
                if m.group(2):
                    self.info["demo"] = {"running": True, "step": int(m.group(2)), "of": int(m.group(3)),
                                         "screen": text.split(": ", 1)[1], "at": stamp}
                elif text.startswith("Console listener"):
                    self.info["demo_supported"] = True
                elif text.startswith("Demo request ignored"):
                    self.info["demo"] = {"running": False, "note": text, "at": stamp}
                else:
                    self.info["demo"] = {"running": False, "note": text, "at": stamp}
            elif key == "crash":
                self.info["last_crash"] = {"line": line[:200], "at": stamp}

    def _loop(self):
        buf = b""
        while True:
            if not self.monitor or not serial:
                time.sleep(0.5)
                continue
            if not self.ser:
                ports = self.ports()
                aqua_port = AQUA.held_port() if AQUA else None  # never take the Aqua's port
                dev = self.forced or next((p["device"] for p in ports if p["device"] != aqua_port), None)
                if not dev:
                    time.sleep(1)
                    continue
                try:
                    s = serial.Serial()
                    s.port, s.baudrate, s.timeout = dev, 115200, 0.2
                    try:  # set before opening so attaching does not reset the board
                        s.dtr = False
                        s.rts = False
                    except (OSError, ValueError):
                        pass
                    s.open()
                    with self.lock:
                        self.ser, self.port = s, dev
                        self.info.update(opened_at=time.time(), error=None)
                except Exception as exc:
                    self.info["error"] = str(exc)
                    self.port = dev
                    time.sleep(2)
                    continue
            try:
                chunk = self.ser.read(4096)
            except Exception as exc:
                with self.lock:
                    self.info["error"] = str(exc)
                    self._close()
                time.sleep(1)
                continue
            if not chunk:
                continue
            buf += chunk
            *done, buf = buf.split(b"\n")
            for raw in done:
                line = re.sub(r"\x1b\[[0-9;]*m", "", raw.decode("utf-8", "replace")).rstrip("\r")
                if not line:
                    continue
                if line.startswith("FMIR "):  # display mirror frames stay out of the log
                    self.mirror.on_line(line)
                    continue
                if "FROST_SYS: " in line:  # memory/CPU reports go to the Memory & CPU page, not the log
                    self.info["last_line_at"] = time.time()
                    self.sysmon.on_line(line)
                    if " ERR " not in line and " ON " not in line and not line.rstrip().endswith("OFF"):
                        continue
                with self.lock:
                    self.lines.append({"t": time.time(), "line": line})
                    self.info["last_line_at"] = time.time()
                    self._parse(line)

    def status(self):
        ports = self.ports()
        with self.lock:
            info = dict(self.info)
            lines = list(self.lines)[-120:]
            attached = self.ser is not None
        now = time.time()
        if not serial:
            status, detail = "unknown", "Install pyserial to see the board (pip install pyserial)"
        elif not ports and not attached and not self.forced:
            status, detail = "disconnected", "No ESP32 USB serial port found"
        elif not self.monitor:
            status, detail = "connected", f"Board on {(ports[0]['device'] if ports else self.forced)}. Attach the monitor to see it run"
        elif info.get("error") and not attached:
            busy = "denied" in info["error"].lower() or "busy" in info["error"].lower() or "PermissionError" in info["error"]
            status = "busy" if busy else "error"
            detail = ("Port is in use by another program (idf.py flash or monitor?)" if busy else info["error"])
        elif info.get("last_crash") and now - info["last_crash"]["at"] < 30:
            status, detail = "crashed", info["last_crash"]["line"]
        elif info.get("last_reset") and now - info["last_reset"]["at"] < 8:
            status, detail = "booting", f"Reset: {info['last_reset']['reason']}"
        elif info.get("state") == "SERVICE_ERROR" or info.get("service_error"):
            status, detail = "service_error", f"Firmware reports {info.get('service_error') or 'a service error'}"
        elif info.get("last_line_at") and now - info["last_line_at"] < 15:
            status, detail = "running", f"State {info.get('state') or 'unknown'}"
        else:
            status, detail = "silent", "Attached, but no log output in the last 15 s"
        return {"status": status, "detail": detail, "ports": ports, "port": self.port, "monitor": self.monitor,
                "attached": attached, "pyserial": bool(serial), **info, "anim": dict(self.uploader.state), "ota": self.ota.status(), "flash": self.flasher.status(),
                "lines": lines, "now": now}


# ---------------------------------------------------------------------------
# Repository views
# ---------------------------------------------------------------------------
_cache = {"key": None, "data": None}


def repo_state():
    """Branch, sync and changes in 3 git calls (git can be slow on Windows with antivirus)."""
    branch = head = upstream = ""
    ahead = behind = None
    changes = []
    for line in git("status", "--porcelain=v2", "--branch", "--untracked-files=all", strip=False)[0].splitlines():
        if line.startswith("# branch.oid "):
            head = line.split()[2][:7]
        elif line.startswith("# branch.head "):
            branch = line.split(" ", 2)[2]
        elif line.startswith("# branch.upstream "):
            upstream = line.split(" ", 2)[2]
        elif line.startswith("# branch.ab "):
            _, _, a, b = line.split()
            ahead, behind = int(a), -int(b)
        elif line.startswith("1 ") or line.startswith("2 "):
            parts = line.split(" ", 8)
            path = parts[8].split("\t")[0] if line.startswith("2 ") else parts[8]
            changes.append({"code": parts[1].replace(".", "").strip() or "?", "path": path})
        elif line.startswith("u "):
            changes.append({"code": "U", "path": line.split(" ", 10)[10]})
        elif line.startswith("? "):
            changes.append({"code": "??", "path": line[2:]})
    subject, date = (git("log", "-1", "--format=%s%x00%cI")[0].split("\x00") + [""])[:2]
    now = time.time()
    if now - _slow.get("at", 0) > 60:
        _slow.update(at=now, remote=re.sub(r"//[^@/]+@", "//", git("remote", "get-url", "origin")[0]),
                     branches=git("for-each-ref", "--format=%(refname:short)", "refs/heads")[0].splitlines())
    fh = os.path.join(ROOT, ".git", "FETCH_HEAD")
    return {"branch": branch, "head": head, "upstream": upstream, "ahead": ahead, "behind": behind,
            "changes": changes, "branches": _slow["branches"], "remote": _slow["remote"],
            "last_fetch": os.path.getmtime(fh) if os.path.exists(fh) else None,
            "head_subject": subject, "head_date": date}


_slow = {}
_live = {"repo": None, "checkpoints": [], "at": 0}


def refresh_repo_forever():
    """Keep the git view fresh in the background so page polls never wait on git."""
    while True:
        try:
            _live.update(repo=repo_state(), checkpoints=checkpoint.list_checkpoints(ROOT, 50), at=time.time())
        except Exception as exc:
            _live["error"] = str(exc)
        time.sleep(2)


def datasets():
    key = (git("rev-parse", "HEAD")[0], os.path.getmtime(os.path.join(HERE, "features.json")))
    if _cache["key"] != key:
        data, _meta = generate.build("HEAD")
        _cache.update(key=key, data=data)
    return _cache["data"]


def prompts(limit=300):
    rows = []
    if os.path.exists(checkpoint.HISTORY):
        with open(checkpoint.HISTORY, encoding="utf-8") as fh:
            for line in fh.readlines()[-limit:]:
                try:
                    rows.append(json.loads(line))
                except ValueError:
                    pass
    rows.reverse()
    return rows


def json_files():
    seen, rows = set(), []
    for pattern in JSON_GLOBS:
        for path in glob.glob(os.path.join(ROOT, pattern), recursive=True):
            rel = os.path.relpath(path, ROOT).replace(os.sep, "/")
            if rel in seen or "/components/" in "/" + rel or rel.startswith(".vscode"):
                continue
            seen.add(rel)
            st = os.stat(path)
            rows.append({"path": rel, "size": st.st_size, "modified": st.st_mtime})
    rows.sort(key=lambda r: -r["modified"])
    return rows


def read_json_file(rel):
    allowed = {r["path"] for r in json_files()}
    if rel not in allowed:
        raise ValueError("Not a listed JSON file")
    with open(os.path.join(ROOT, rel), encoding="utf-8", errors="replace") as fh:
        text = fh.read(2_000_000)
    try:
        return {"path": rel, "json": json.loads(text)}
    except ValueError as exc:
        return {"path": rel, "text": text, "error": f"Not valid JSON: {exc}"}


# ---------------------------------------------------------------------------
# Actions (POST)
# ---------------------------------------------------------------------------
_anim = {"bundle": None, "summary": None}


def _load_anim(bundle, source):
    summ = anim.summary(bundle, source)
    _anim.update(bundle=bundle, summary=summ)
    bad = len(summ["errors"])
    msg = (f"Loaded {summ['count']} expressions from {source}"
           + (f", {bad} problem(s) to fix before it can go to the board" if bad else ", ready for the board"))
    return {"ok": True, "output": msg, "summary": summ, "bundle": bundle}


def _need_anim():
    if not _anim["bundle"]:
        raise ValueError("Load a frost-anim.json first")
    if _anim["summary"]["errors"]:
        raise ValueError("Fix the problems listed under Check first: " + _anim["summary"]["errors"][0])
    return _anim["bundle"]


def act(name, body, board):
    if name == "anim_load":
        return _load_anim(body.get("bundle"), body.get("name") or "the file you picked")
    if name == "anim_find":
        path = anim.find_download()
        return _load_anim(anim.read_bundle(path), os.path.basename(path))
    if name == "portal_card_save":
        return {"ok": True, "output": portal.save_card(ROOT, body.get("root"), body.get("name"), body.get("png"),
                                                     os.path.join(HERE, "out", "portal_backups"))}
    if name == "anim_save":
        written = anim.save_to_repo(ROOT, _need_anim())
        _live.update(repo=repo_state(), at=time.time())
        return {"ok": True, "output": "Saved " + " and ".join(written)
                + ". main/assets/aura_live.json is built into the firmware at the next build and flash; commit it from Changes & GitHub."}
    if name == "anim_send":
        if not board.ser:
            raise ValueError("Attach the serial monitor first (Board tab)")
        data = anim.board_bytes(_need_anim())
        board.uploader.start(data)
        return {"ok": True, "output": f"Sending {len(data)} bytes to the board…"}
    if name == "anim_play":
        eid = body.get("id", "")
        if not anim.ID_RX.fullmatch(eid):
            raise ValueError("Pick an expression")
        board.send_line(f"FROST ANIM PLAY {eid}")
        return {"ok": True, "output": f"Asked the board to play {eid}"}
    if name == "anim_stop":
        board.send_line("FROST ANIM STOP")
        return {"ok": True, "output": "Stopped"}
    if name == "anim_list":
        board.send_line("FROST ANIM LIST")
        return {"ok": True, "output": "Asked the board what it has loaded"}
    if name == "config_app_item":
        return app_data.item_save(body.get("list"), body.get("id"), body.get("fields"))
    if name == "config_app_item_reset":
        return app_data.item_reset(body.get("list"), body.get("id"))
    if name == "config_app_json_save":
        return app_data.json_save(body.get("name"), body.get("config"))
    if name == "config_app_json_delete":
        return app_data.json_delete(body.get("name"))
    if name == "board_app_open":
        return {"ok": True, "name": board.applink.open(body.get("mode"))}
    if name == "board_app_close":
        board.applink.close()
        return {"ok": True}
    if name == "board_app_write":
        board.applink.write(body.get("text"))
        return {"ok": True}
    if name == "board_app_read":
        return {"ok": True, "text": board.applink.read()}
    if name == "fetch":
        out, err, rc = git("fetch", "--prune", "origin", timeout=120)
    elif name == "commit":
        msg = (body.get("message") or "").strip()
        if not msg:
            raise ValueError("Write a commit message")
        paths = body.get("paths") or ["-A"]
        checkpoint.snapshot(ROOT, f"before commit: {msg[:80]}", kind="pre-commit")
        git("add", *(["-A"] if paths == ["-A"] else ["--", *paths]), check=True)
        out, err, rc = git("commit", "-m", msg)
    elif name == "push":
        branch = git("rev-parse", "--abbrev-ref", "HEAD")[0]
        if branch in ("HEAD",):
            raise ValueError("Check out a branch before pushing")
        out, err, rc = git("push", "-u", "origin", branch, timeout=180)
    elif name == "revert":
        sha = body.get("sha", "")
        if not re.fullmatch(r"[0-9a-f]{7,40}", sha):
            raise ValueError("Pick a commit to revert")
        checkpoint.snapshot(ROOT, f"before reverting {sha}", kind="pre-revert")
        out, err, rc = git("revert", "--no-edit", sha)
        if rc:
            git("revert", "--abort")
    elif name == "snapshot":
        snap = checkpoint.snapshot(ROOT, body.get("label") or "snapshot from dashboard")
        checkpoint.log_event({"event": "Manual", **snap})
        return {"ok": True, "output": f"Saved checkpoint {snap['checkpoint']}"}
    elif name == "restore":
        res = checkpoint.restore(ROOT, body.get("checkpoint", ""))
        return {"ok": True, "output": f"Restored {res['restored']}. Your previous state is saved as {res['safety_checkpoint']}."}
    elif name == "regenerate":
        _cache["key"] = None
        p = subprocess.run([sys.executable, os.path.join(HERE, "generate.py")], capture_output=True, text=True, cwd=ROOT)
        out, err, rc = p.stdout, p.stderr, p.returncode
    elif name == "monitor":
        board.set_monitor(body.get("on"))
        return {"ok": True, "output": "Monitor attached" if body.get("on") else "Port released"}
    elif name == "demo":
        cmd = {"gallery": "FROST DEMO GALLERY", "journey": "FROST DEMO JOURNEY", "reminders": "FROST DEMO START", "stop": "FROST DEMO STOP"}.get(body.get("mode"))
        if not cmd:
            raise ValueError("Unknown demo mode")
        board.send_line(cmd)
        return {"ok": True, "output": f"Sent '{cmd}' to the board"}
    elif name == "chakra":
        # Temporary Chakra habit (Frost_Spiritual build): start a session, or end it like an app answer.
        cmd = {"start": "FROST BLE CHAKRA:START", "stop": "FROST BLE REMINDER:ACK"}.get(body.get("mode"))
        if not cmd:
            raise ValueError("Unknown chakra mode")
        sent_at = time.time()
        board.send_line(cmd)
        reply = None
        while time.time() - sent_at < 3:
            at, text = getattr(board, "last_ble_reply", (0, ""))
            if at >= sent_at:
                reply = text
                break
            time.sleep(0.1)
        if reply is None:
            return {"ok": False, "output": f"Sent '{cmd}', no reply in 3 s (is the Frost_Spiritual build on the board?)"}
        return {"ok": not reply.startswith("ERROR"), "output": f"Sent '{cmd}': {reply}"}
    elif name == "sadhana":
        # Sadhana (Frost_Spiritual build): start one now (index from 0, or the first one on), end it, or clear streaks.
        mode, index = body.get("mode"), body.get("index")
        if mode == "start":
            cmd = "FROST BLE SADHANA:START" + (f":{int(index)}" if index is not None else "")
        elif mode == "stop":
            cmd = "FROST BLE REMINDER:ACK"
        elif mode == "reset":
            cmd = "FROST BLE SADHANA:RESET"
        elif mode == "status":
            # Days done / missed and today's state: one item (with its label) or all of them.
            cmd = "FROST BLE SADHANA:STATUS" + (f":{int(index)}" if index is not None else "")
        else:
            raise ValueError("Unknown sadhana mode")
        sent_at = time.time()
        board.send_line(cmd)
        reply = None
        while time.time() - sent_at < 3:
            at, text = getattr(board, "last_ble_reply", (0, ""))
            if at >= sent_at:
                reply = text
                break
            time.sleep(0.1)
        if reply is None:
            return {"ok": False, "output": f"Sent '{cmd}', no reply in 3 s (is the Frost_Spiritual build with Sadhana on the board?)"}
        return {"ok": not reply.startswith("ERROR") and "UNKNOWN" not in reply, "output": f"Sent '{cmd}': {reply}"}
    elif name == "aqua_connect":
        return {"ok": True, "output": AQUA.connect(body.get("port"))}
    elif name == "aqua_disconnect":
        return {"ok": True, "output": AQUA.disconnect()}
    elif name == "aqua_find":
        dev = AQUA.find()
        if not dev:
            raise RuntimeError("No Aqua answered on the free ESP32 USB ports")
        return {"ok": True, "output": AQUA.connect(dev)}
    elif name == "aqua_send":
        return {"ok": True, "output": AQUA.send_line(body.get("line"))}
    elif name == "aqua_reset":
        return {"ok": True, "output": AQUA.reset()}
    elif name == "aqua_flash":
        return {"ok": True, "output": AQUA.flash_start(body.get("dir"), bool(body.get("flash", True)))}
    elif name == "locations_refresh":
        board.locations.refresh()
        return {"ok": True, "output": "Reading every folder's git state (takes a minute on this PC)"}
    elif name == "flash_start":
        return {"ok": True, "output": board.flasher.start(flash=body.get("flash", True), head=body.get("head"))}
    elif name == "tune_list":
        return {"ok": True, "output": board.tune.list()}
    elif name == "tune_set":
        return {"ok": True, "output": board.tune.set(body.get("key"), body.get("value"))}
    elif name == "tune_save":
        return {"ok": True, "output": board.tune.save()}
    elif name == "tune_reset":
        return {"ok": True, "output": board.tune.reset(body.get("which"))}
    elif name == "modules_list":
        return {"ok": True, "output": board.tune.modules_list()}
    elif name == "module_set":
        return {"ok": True, "output": board.tune.module_set(body.get("name"), bool(body.get("on")))}
    elif name == "tune_test":
        return {"ok": True, "output": board.tune.test(body.get("cmd"))}
    elif name == "sysmon_on":
        return {"ok": True, "output": board.sysmon.start(body.get("period"))}
    elif name == "sysmon_off":
        return {"ok": True, "output": board.sysmon.stop()}
    elif name == "lockcheck":
        if body.get("config"):
            board.config.save(body["config"])   # check with the schedule on screen
        return {"ok": True, "output": board.lockcheck.start(body.get("check", "all"), body.get("transport", "usb"), body.get("ble_name"))}
    elif name == "config_send":
        return {"ok": True, "output": board.config.start(body.get("config"), body.get("clock"))}
    elif name == "default_config_save":
        n = default_config_save(body.get("config"))
        return {"ok": True, "output": f"Saved as the factory default ({n} bytes) in the firmware: main/assets/default_config.json. It goes into the next build."}
    elif name == "config_save":
        n = board.config.save(body.get("config"))
        return {"ok": True, "output": f"Saved ({n} bytes as sent) to tools/dashboard/out/frost-config.json"}
    elif name == "ota_start":
        return {"ok": True, "output": board.ota.start()}
    elif name == "ota_cancel":
        return {"ok": True, "output": board.ota.cancel()}
    elif name == "ota_wifi":
        return {"ok": True, "output": board.ota.set_wifi(body.get("ssid"), body.get("password"))}
    elif name == "ota_wifi_status":
        return {"ok": True, "output": board.ota.query_wifi()}
    elif name == "mirror_snap":
        board.mirror.snap()
        return {"ok": True, "output": "Asked the board for a fresh frame"}
    elif name == "voice_list":
        rows = board.voices.list_voices(force=bool(body.get("force")))
        return {"ok": True, "voices": rows, "output": f"{len(rows)} en-IN female voices"}
    elif name == "voice_preview":
        return board.voices.preview(body.get("voice"), body.get("text"))
    elif name == "voice_save":
        n = board.voices.save_phrases(body)
        return {"ok": True, "output": f"Saved {n} phrases to tools/dashboard/voice_phrases.json"}
    elif name == "voice_build":
        return {"ok": True, "output": board.voices.start_build(body)}
    elif name == "voice_board_play":
        folder, track = int(body.get("folder") or 0), int(body.get("track") or 0)
        if not (1 <= folder <= 99 and 1 <= track <= 255):
            raise ValueError("Folder 1-99 and track 1-255")
        board.voices.board_line(f"VOICE:PLAY:{folder}:{track}")
        return {"ok": True, "output": f"Asked the board to play /{folder:02d}/{track:03d}.mp3"}
    elif name == "voice_board_set":
        folder = int(body.get("folder") if body.get("folder") is not None else -1)
        if not 0 <= folder <= 99:
            raise ValueError("Voice must be 0-99 (0 = original tones)")
        board.voices.board_line(f"VOICE:SET:{folder}")
        return {"ok": True, "output": f"Sent VOICE:SET:{folder}"}
    elif name == "audiolog_clear":
        return {"ok": True, "output": board.audiodiag.clear()}
    elif name == "bridge_start":
        return {"ok": True, "output": board.bridge.start(body.get("mode"))}
    elif name == "bridge_stop":
        return {"ok": True, "output": board.bridge.stop()}
    elif name == "bridge_status":
        return {"ok": True, "output": board.bridge.refresh()}
    elif name == "bridge_list":
        return {"ok": True, "output": board.bridge.list_tracks()}
    elif name == "bridge_play":
        return {"ok": True, "output": board.bridge.play(body.get("track"))}
    elif name == "bridge_stop_audio":
        return {"ok": True, "output": board.bridge.stop_audio()}
    elif name == "bridge_delete":
        return {"ok": True, "output": board.bridge.delete(body.get("track"))}
    elif name == "bridge_speak":
        return {"ok": True, "output": board.bridge.speak(body.get("voice"), body.get("text"), body.get("track"),
                                                         play=body.get("play", True))}
    elif name == "bridge_send_file":
        import base64
        data = base64.b64decode(str(body.get("data") or "").split(",")[-1])
        return {"ok": True, "output": board.bridge.send_file(data, body.get("track"), str(body.get("name") or "file"))}
    elif name == "bridge_send_pack":
        return {"ok": True, "output": board.bridge.send_pack(board.voices.zip_path(body.get("zip")))}
    elif name == "voice_board_get":
        board.voices.board_line("VOICE:GET")
        return {"ok": True, "output": "Asked the board which voice it uses"}
    elif name == "eol_info":
        return board.eol.info()
    elif name == "eol_name":
        return board.eol.set_name(body.get("name"), body.get("bt_mac"))
    elif name == "eol_cmd":
        return board.eol.cmd(body.get("cmd"))
    elif name == "eol_finish":
        return board.eol.finish(body)
    elif name == "eol_station":
        return {"ok": True, "station": board.eol.save_station(body), "output": "Station settings saved"}
    elif name == "board_reset":
        board.reset()
        return {"ok": True, "output": "Reset pulse sent"}
    else:
        raise ValueError(f"Unknown action {name}")
    return {"ok": rc == 0, "output": "\n".join(x for x in (out, err) if x) or "Done"}


# ---- App section: its pages and their scripts (data in app_data.py) ----
APP_PAGE = re.compile(r"/app(home|sim|req|parity|road|bugs|json|ver|compat|log)\Z")
APP_ASSET = re.compile(r"/(app[a-z_]*\.(js|css)|aura_sim\.js)\Z")


def make_handler(board):
    page_path = os.path.join(HERE, "web", "index.html")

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

        def do_GET(self):
            u = urlparse(self.path)
            try:
                if u.path in ("/", "/index.html"):
                    with open(page_path, encoding="utf-8") as fh:
                        html = fh.read().replace("__FROST_TOKEN__", TOKEN)
                    return self.send(200, html.encode(), "text/html; charset=utf-8")
                if u.path == "/api/live":
                    # Never wait on git here: the page polls this every 2 s, and git can take 30 s on this PC.
                    # Stuck polls used up the browser's connections, so tabs like EOL test loaded blank.
                    # refresh_repo_forever fills the repo view in the background; until then it is null.
                    return self.send(200, {"repo": _live["repo"], "board": board.status(), "aqua": AQUA.status() if AQUA else None,
                                           "checkpoints": _live["checkpoints"],
                                           "repo_checked": _live["at"], "time": time.time()})
                if u.path == "/api/portal/info":
                    return self.send(200, portal.info(ROOT, os.path.join(HERE, "features.json")))
                if u.path == "/api/portal/card":
                    q = parse_qs(u.query)
                    return self.send(200, portal.card_png(ROOT, q.get("root", ["aura"])[0], q.get("name", [""])[0]), "image/png")
                if u.path == "/api/portal/rgb565":
                    q = parse_qs(u.query)
                    return self.send(200, portal.rgb565(ROOT, q.get("root", ["aura"])[0], q.get("name", [""])[0]), "application/octet-stream")
                if u.path == "/portal":
                    # The Animation building portal (a copy of the claude.ai artifact), wired to this console.
                    with open(os.path.join(HERE, "web", "portal.html"), encoding="utf-8") as fh:
                        html = fh.read()
                    inject = '<script>window.FROST_CONSOLE = {token: "%s"};</script>' % TOKEN
                    html = html.replace("<head>", "<head>" + inject, 1)
                    return self.send(200, html.encode(), "text/html; charset=utf-8")
                if u.path == "/reminders":
                    # Reminder & habit configurator (same frost-config.json the web app makes), wired to this console.
                    with open(os.path.join(HERE, "web", "reminders.html"), encoding="utf-8") as fh:
                        html = fh.read().replace("__FROST_TOKEN__", TOKEN)
                    return self.send(200, html.encode(), "text/html; charset=utf-8")
                if APP_PAGE.match(u.path):   # App section: simulator, requirements, JSON files, versions
                    with open(os.path.join(HERE, "web", u.path[1:] + ".html"), encoding="utf-8") as fh:
                        html = fh.read().replace("__FROST_TOKEN__", TOKEN)
                    return self.send(200, html.encode(), "text/html; charset=utf-8")
                if APP_ASSET.match(u.path):
                    with open(os.path.join(HERE, "web", u.path[1:]), "rb") as fh:
                        return self.send(200, fh.read(), ("text/css" if u.path.endswith(".css") else "text/javascript") + "; charset=utf-8")
                if u.path.startswith("/api/app/") and u.path[9:] in app_data.LISTS:
                    return self.send(200, app_data.items(u.path[9:]))
                if u.path == "/api/app/firmware_commits":
                    return self.send(200, app_data.firmware_commits(ROOT))
                if u.path == "/api/app/android":
                    return self.send(200, app_data.android(again="again" in parse_qs(u.query)))
                if u.path == "/api/app/compatibility":
                    return self.send(200, app_data.compatibility())
                if u.path == "/api/app/json":
                    return self.send(200, app_data.json_files())
                if u.path == "/voices":
                    # Voice prompts: Google Text-to-Speech -> DFPlayer SD voice pack. The API key stays on the server.
                    with open(os.path.join(HERE, "web", "voices.html"), encoding="utf-8") as fh:
                        html = fh.read().replace("__FROST_TOKEN__", TOKEN)
                    return self.send(200, html.encode(), "text/html; charset=utf-8")
                if u.path == "/sysmon":
                    # Memory & CPU: heap types, fragmentation, task stacks and CPU per core/task (FROST_SYS reports).
                    with open(os.path.join(HERE, "web", "sysmon.html"), encoding="utf-8") as fh:
                        html = fh.read().replace("__FROST_TOKEN__", TOKEN)
                    return self.send(200, html.encode(), "text/html; charset=utf-8")
                if u.path == "/macros":
                    # Macros: live tuning of firmware timing/threshold values per module (main/frost_tune.cpp).
                    with open(os.path.join(HERE, "web", "macros.html"), encoding="utf-8") as fh:
                        html = fh.read().replace("__FROST_TOKEN__", TOKEN)
                    return self.send(200, html.encode(), "text/html; charset=utf-8")
                if u.path in ("/aqua", "/aqua/display"):
                    # FROST Aqua: the second product (web/aqua.html), its own board on its own COM port.
                    name = "aqua.html" if u.path == "/aqua" else "aqua_display.html"
                    with open(os.path.join(HERE, "web", name), encoding="utf-8") as fh:
                        html = fh.read().replace("__FROST_TOKEN__", TOKEN)
                    return self.send(200, html.encode(), "text/html; charset=utf-8")
                if u.path == "/api/aqua":
                    q = parse_qs(u.query)
                    since = int((q.get("since") or ["0"])[0] or 0)
                    return self.send(200, {**AQUA.status(brief=False), **AQUA.since(since)})
                if u.path == "/audiolog":
                    # Audio upload log: the board's log while the mobile app sends audio, with the flow's steps.
                    with open(os.path.join(HERE, "web", "audiolog.html"), encoding="utf-8") as fh:
                        html = fh.read().replace("__FROST_TOKEN__", TOKEN)
                    return self.send(200, html.encode(), "text/html; charset=utf-8")
                if u.path == "/api/audiolog":
                    q = parse_qs(u.query)
                    out = board.audiodiag.since(int((q.get("since") or ["0"])[0] or 0))
                    out["bridge_state"] = board.bridge.state if hasattr(board.bridge, "state") else None
                    out["board"] = {"port": board.port, "monitor": board.monitor, "attached": board.ser is not None}
                    return self.send(200, out)
                if u.path == "/api/audiolog.txt":
                    return self.send(200, board.audiodiag.text().encode("utf-8"), "text/plain; charset=utf-8")
                if u.path == "/api/macros":
                    return self.send(200, board.tune.status())
                if u.path == "/api/sysmon":
                    return self.send(200, board.sysmon.status())
                if u.path == "/journey":
                    # User journey: the Aura user's stages from unboxing to every day (static).
                    with open(os.path.join(HERE, "web", "journey.html"), encoding="utf-8") as fh:
                        html = fh.read()
                    return self.send(200, html.encode(), "text/html; charset=utf-8")
                if u.path == "/requirements":
                    # Requirements: PRD, firmware and hardware requirement documents (static, diagram-first).
                    with open(os.path.join(HERE, "web", "requirements.html"), encoding="utf-8") as fh:
                        html = fh.read()
                    return self.send(200, html.encode(), "text/html; charset=utf-8")
                if u.path == "/eol":
                    # End-of-line production test station (one board at a time over USB serial).
                    with open(os.path.join(HERE, "web", "eol.html"), encoding="utf-8") as fh:
                        html = fh.read().replace("__FROST_TOKEN__", TOKEN)
                    return self.send(200, html.encode(), "text/html; charset=utf-8")
                if u.path == "/api/eol":
                    return self.send(200, board.eol.status())
                if u.path == "/api/eol/report":
                    return self.send(200, board.eol.report(parse_qs(u.query).get("name", [""])[0]))
                if u.path == "/api/eol/devices.csv":
                    data = open(board.eol.csv_path, "rb").read() if os.path.exists(board.eol.csv_path) else b""
                    self.send_response(200)
                    self.send_header("Content-Type", "text/csv; charset=utf-8")
                    self.send_header("Content-Disposition", 'attachment; filename="frost-eol-devices.csv"')
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                    return
                if u.path == "/api/voices":
                    st = board.voices.status()
                    st["bridge"] = board.bridge.status()
                    try:
                        st["packs"] = sorted((f for f in os.listdir(board.voices.pack_dir)
                                              if re.fullmatch(r"voice_\d\d_\d{8}_\d{6}\.zip", f)), reverse=True)[:20]
                    except OSError:
                        st["packs"] = []
                    return self.send(200, st)
                if u.path == "/api/voices/zip":
                    path = board.voices.zip_path(parse_qs(u.query).get("name", [""])[0])
                    with open(path, "rb") as fh:
                        data = fh.read()
                    self.send_response(200)
                    self.send_header("Content-Type", "application/zip")
                    self.send_header("Content-Disposition", f'attachment; filename="{os.path.basename(path)}"')
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                    return
                if u.path == "/api/locations":
                    return self.send(200, board.locations.status())
                if u.path == "/api/default_config":
                    return self.send(200, default_config_read())
                if u.path == "/api/config":
                    return self.send(200, {**board.config.saved(), "push": dict(board.config.state), "lockcheck": board.lockcheck.state,
                                           "attached": board.ser is not None, "port": board.port})
                if u.path == "/api/mirror":
                    q = parse_qs(u.query)
                    if q.get("watch", ["0"])[0] == "1":
                        board.mirror.watch(q.get("fps", ["4"])[0], q.get("scale", ["2"])[0])
                    return self.send(200, board.mirror.status(int(q.get("since", ["0"])[0] or 0)))
                if u.path == "/api/anim":
                    return self.send(200, _anim)
                if u.path == "/api/data":
                    return self.send(200, datasets())
                if u.path == "/api/prompts":
                    return self.send(200, prompts())
                if u.path == "/api/json":
                    q = parse_qs(u.query)
                    return self.send(200, read_json_file(q["path"][0]) if "path" in q else json_files())
                if u.path == "/api/diff":
                    q = parse_qs(u.query)
                    sha = q.get("sha", [""])[0]
                    if not re.fullmatch(r"[0-9a-f]{7,40}|refs/frost-checkpoints/[0-9TZ]+", sha):
                        return self.send(400, {"error": "bad ref"})
                    out = git("show", "--stat", "--format=%H%n%an %ad%n%n%B", sha)[0]
                    return self.send(200, {"text": out[:20000]})
                return self.send(404, {"error": "not found"})
            except Exception as exc:
                return self.send(500, {"error": str(exc)})

        def do_POST(self):
            u = urlparse(self.path)
            if self.headers.get("X-Frost-Token") != TOKEN or not _host_ok(self.headers.get("Host", "")):
                return self.send(403, {"error": "Reload the dashboard page and try again"})
            try:
                length = int(self.headers.get("Content-Length") or 0)
                body = json.loads(self.rfile.read(length) or b"{}")
                if not u.path.startswith("/api/act/"):
                    return self.send(404, {"error": "not found"})
                name = u.path.rsplit("/", 1)[1]
                result = act(name, body, board)
                if not name.startswith(("anim_", "config_", "demo", "monitor", "board_", "mirror_", "ota_", "voice_", "eol_", "tune_", "sysmon_", "aqua_")):  # board-only actions: skip the slow git refresh
                    _live.update(repo=repo_state(), checkpoints=checkpoint.list_checkpoints(ROOT, 50), at=time.time())
                return self.send(200, result)
            except Exception as exc:
                return self.send(400, {"ok": False, "output": str(exc)})

    return Handler


def _host_ok(host):
    """Actions only for a page opened by IP address, localhost or this PC's name (blocks DNS rebinding)."""
    name = host.rsplit(":", 1)[0].strip("[]") if host.count(":") <= 1 or host.startswith("[") else host
    if name.lower() in ("localhost", socket.gethostname().lower()):
        return True
    try:
        ipaddress.ip_address(name)
        return True
    except ValueError:
        return False


def lan_addresses():
    """This PC's IPv4 addresses on the local network, for the 'open from another PC' link."""
    out = []
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            ip = info[4][0]
            if not ip.startswith("127.") and ip not in out:
                out.append(ip)
    except OSError:
        pass
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("10.255.255.255", 1))   # no packet is sent; picks the outgoing interface
        ip = s.getsockname()[0]
        s.close()
        if ip in out:
            out.remove(ip)
        out.insert(0, ip)
    except OSError:
        pass
    return out


def main():
    ap = argparse.ArgumentParser(description="Live FROST Aura firmware dashboard")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--host", default="0.0.0.0",
                    help="address to listen on: 0.0.0.0 = this PC and the local network (default), 127.0.0.1 = this PC only")
    ap.add_argument("--board-port", help="serial port to watch, e.g. COM8 (default: first ESP32 USB port)")
    ap.add_argument("--monitor", action="store_true", help="attach to the board's serial log at start")
    ap.add_argument("--aqua-port", help="FROST Aqua serial port, e.g. COM12 (default: the one picked on the Aqua page)")
    args = ap.parse_args()
    global AQUA
    board = Board(args.board_port)
    AQUA = aqua.Aqua(os.path.join(HERE, "out"), os.path.dirname(ROOT), args.aqua_port,
                     aura_port=lambda: board.forced or (board.port if board.monitor else None))
    if args.monitor:
        board.set_monitor(True)
    threading.Thread(target=refresh_repo_forever, daemon=True).start()
    class Server(ThreadingHTTPServer):
        # On Windows SO_REUSEADDR lets a second copy bind the same port, so two
        # consoles end up running side by side. Refuse that instead.
        allow_reuse_address = os.name != "nt"

        def handle_error(self, request, client_address):
            # The browser drops its poll connection on refresh or tab close;
            # that is normal, so don't print a traceback for it.
            if isinstance(sys.exc_info()[1], (ConnectionAbortedError, ConnectionResetError, BrokenPipeError)):
                return
            super().handle_error(request, client_address)

    try:
        srv = Server((args.host, args.port), make_handler(board))
    except OSError as exc:
        print(f"Port {args.port} is already in use ({exc}). Is the FROST console already running? "
              f"Open http://127.0.0.1:{args.port} or stop the other copy first.")
        board.set_monitor(False)
        sys.exit(1)
    print(f"FROST firmware dashboard: http://127.0.0.1:{args.port}  (repo {ROOT}). Ctrl+C to stop.")
    if args.host not in ("127.0.0.1", "localhost"):
        for ip in lan_addresses():
            print(f"  From another PC on this network: http://{ip}:{args.port}")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
