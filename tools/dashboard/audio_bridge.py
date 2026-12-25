"""Voices tab, "On the board": the SD card bridge (mux) and wireless audio upload.

The board's audio upload mode (main/audio_upload.cpp) is started over USB serial as
`FROST BLE AUDIO:UPLOAD_START`, the same command the app sends over BLE. The board
answers with `AUDIO_UPLOAD_READY mode=home ip=... token=...` in its log; this module
reads that line and then sends files to http://<ip>/upload from this PC (it must be on
the same Wi-Fi, or joined to FROST_Audio for mode=ap).

What the page can do with it:
* start / stop upload mode (the SD card goes to the ESP32 and back to the DF Mini);
* list the tracks on the card, play one, stop, delete a user track;
* "Speak on board": Google TTS -> user track 1000..9999 -> play it on the board;
* send a voice pack zip (NN/NNN.mp3) to the card, then play a prompt with VOICE:PLAY.

The token only lives in memory here and on the board, for one upload session.
"""

import os
import re
import threading
import time
import urllib.error
import urllib.request
import uuid
import zipfile

READY_RX = re.compile(r"AUDIO_UPLOAD_READY mode=(\w+)(?: ssid=(\S+))? ip=([\d.]+) port=(\d+) token=([0-9a-f]{32})")
# BLE status replies, and the upload module's own log lines (READY is logged there, not as a BLE reply).
STATUS_RX = re.compile(r"(?:FROST_BLE: Status: |AUDIO_UPLOAD: (?=AUDIO_))(.*)$")
USER_MIN, USER_MAX = 1000, 9999


class AudioBridge:
    def __init__(self, board, voices):
        self.board = board
        self.voices = voices
        self.lock = threading.Lock()
        self.session = None          # {"mode","ssid","ip","port","token","at"}
        self.state = "unknown"       # last AUDIO_UPLOAD_* status
        self.tracks = None           # list of ints from TRACKS:
        self.tracks_at = None
        self.log = []                # what this page did, newest last
        self.job = {"phase": "idle", "done": 0, "total": 0, "current": ""}

    # ---- serial lines -----------------------------------------------------
    def on_line(self, line):
        m = STATUS_RX.search(line)
        if not m:
            return
        status = m.group(1).strip()
        with self.lock:
            if status.startswith("AUDIO_UPLOAD_") or status.startswith("AUDIO_TRACKS") or status.startswith("TRACKS_READY"):
                self.state = status
            r = READY_RX.search(status)
            if r:
                self.session = {"mode": r.group(1), "ssid": r.group(2), "ip": r.group(3), "port": int(r.group(4)),
                                "token": r.group(5), "at": time.time()}
            elif status.startswith("AUDIO_UPLOAD_STOPPED") or status.startswith("AUDIO_UPLOAD_ERROR:HOME") \
                    or status.startswith("AUDIO_UPLOAD_ERROR:SD_MOUNT") or status.startswith("AUDIO_UPLOAD_ERROR:WIFI"):
                self.session = None
            if status.startswith("TRACKS:"):
                body = status[7:]
                more = body.endswith(",+")
                nums = [int(x) for x in body.rstrip("+").split(",") if x.strip().isdigit()]
                if self._listing_from and self._listing_from > 1 and self.tracks:
                    nums = sorted(set(self.tracks) | set(nums))
                self.tracks = nums
                self.tracks_at = time.time()
                if more and nums:
                    self._listing_from = nums[-1] + 1
                    threading.Timer(0.3, lambda: self._send(f"FROST BLE AUDIO:LIST_TRACKS_ALL:{self._listing_from}")).start()
                else:
                    self._listing_from = None
            if status.startswith("TRACKS_READY"):
                threading.Timer(0.3, lambda: self._send("FROST BLE AUDIO:LIST_TRACKS_ALL")).start()

    _listing_from = None

    def _note(self, text):
        with self.lock:
            self.log.append({"t": time.time(), "line": text})
            del self.log[:-40]

    def _send(self, line):
        if not self.board.ser:
            raise ValueError("Connect the board first (Board tab)")
        self.board.send_line(line)

    def status(self):
        with self.lock:
            s = dict(self.session) if self.session else None
            if s:
                s.pop("token", None)   # never sent to the page
            return {"session": s, "state": self.state, "tracks": self.tracks, "tracks_at": self.tracks_at,
                    "log": list(self.log), "job": dict(self.job), "attached": self.board.ser is not None}

    # ---- actions ----------------------------------------------------------
    def start(self, mode):
        mode = ""   # firmware 2026-12-11: access point only, one start command (mode ignored)
        with self.lock:
            self.session = None
        self._send("FROST BLE AUDIO:UPLOAD_START" + mode)
        self._note("Upload mode starting" + (f" ({mode[1:].lower()})" if mode else ""))
        return "Starting upload mode: the SD card moves to the ESP32 (about 10-25 s)"

    def stop(self):
        self._send("FROST BLE AUDIO:UPLOAD_STOP")
        self._note("Upload mode stopping")
        return "Stopping upload mode: the SD card goes back to the DF Mini"

    def refresh(self):
        self._send("FROST BLE AUDIO:UPLOAD_STATUS")
        return "Asked the board for its upload status"

    def list_tracks(self):
        self._listing_from = 1
        self._send("FROST BLE AUDIO:LIST_TRACKS_ALL")
        return "Reading the track list from the SD card"

    def play(self, track):
        n = _int(track, 1, 9999, "Track")
        self._send(f"FROST BLE AUDIO:PLAY:{n}")
        self._note(f"Play /mp3/{n:04d}.mp3")
        return f"Playing track {n} on the board"

    def stop_audio(self):
        self._send("FROST BLE AUDIO:STOP")
        return "Stopped the sound"

    def delete(self, track):
        n = _int(track, USER_MIN, USER_MAX, "User track")
        self._need_session()
        self._send(f"FROST BLE AUDIO:DELETE:{n}")
        self._note(f"Delete /mp3/{n:04d}.mp3")
        threading.Timer(1.0, lambda: self._send("FROST BLE AUDIO:LIST_TRACKS_ALL")).start()
        return f"Deleting track {n}"

    # ---- uploads ----------------------------------------------------------
    def _need_session(self):
        with self.lock:
            s = dict(self.session) if self.session else None
        if not s:
            raise ValueError("Start upload mode first")
        return s

    def _upload(self, data, query, filename):
        s = self._need_session()
        boundary = "----frost" + uuid.uuid4().hex
        head = (f"--{boundary}\r\nContent-Disposition: form-data; name=\"audio\"; filename=\"{filename}\"\r\n"
                "Content-Type: audio/mpeg\r\n\r\n").encode()
        body = head + data + f"\r\n--{boundary}--\r\n".encode()
        req = urllib.request.Request(f"http://{s['ip']}:{s['port']}/upload?{query}", data=body, method="POST",
                                     headers={"Content-Type": f"multipart/form-data; boundary={boundary}",
                                              "X-Frost-Token": s["token"]})
        timeout = 30 + len(data) / 40000   # the board writes about 80 KB/s
        try:
            with urllib.request.urlopen(req, timeout=timeout) as r:
                text = r.read().decode("utf-8", "replace")
        except urllib.error.HTTPError as e:
            raise RuntimeError(f"Board refused it: HTTP {e.code} {e.read().decode('utf-8', 'replace')[:120]}") from None
        except (urllib.error.URLError, OSError) as e:
            raise RuntimeError(f"Could not reach the board at {s['ip']} ({e}). Is this PC on the same Wi-Fi?") from None
        m = re.search(r"\((\d+) bytes\)", text)
        if m and int(m.group(1)) != len(data):
            raise RuntimeError(f"Board stored {m.group(1)} bytes, sent {len(data)}")
        return text

    def speak(self, voice, text, track, play=True):
        """TTS on this PC -> user track on the card -> (stop upload mode) -> play it."""
        n = _int(track, USER_MIN, USER_MAX, "Track")
        self._need_session()
        audio, cached = self.voices.synth(voice, text)
        out = self._upload(audio, f"track={n}", f"{n:04d}.mp3")
        self._note(f"{out}  ({'cached' if cached else 'new from Google'}) \"{text[:60]}\"")
        if play:
            def finish():
                self._send("FROST BLE AUDIO:UPLOAD_STOP")
                for _ in range(40):
                    time.sleep(0.5)
                    if self.state.startswith("AUDIO_UPLOAD_STOPPED"):
                        break
                time.sleep(1.0)
                self._send(f"FROST BLE AUDIO:PLAY:{n}")
                self._note(f"Play /mp3/{n:04d}.mp3")
            threading.Thread(target=finish, daemon=True).start()
            return f"{out}. Giving the card back to the DF Mini, then playing it"
        return out

    def send_file(self, data, track, name):
        n = _int(track, USER_MIN, USER_MAX, "Track")
        out = self._upload(data, f"track={n}", f"{n:04d}.mp3")
        self._note(f"{out}  from {name}")
        return out

    def send_pack(self, zip_path):
        """Every NN/NNN.mp3 of a built voice pack, in a background job."""
        with self.lock:
            if self.job["phase"] == "running":
                raise ValueError("A pack is already being sent")
        self._need_session()
        with zipfile.ZipFile(zip_path) as z:
            items = [(n, z.read(n)) for n in z.namelist() if re.fullmatch(r"\d\d/\d{3}\.mp3", n)]
        if not items:
            raise ValueError("No NN/NNN.mp3 files in that pack")
        with self.lock:
            self.job = {"phase": "running", "done": 0, "total": len(items), "current": "", "error": None,
                        "pack": os.path.basename(zip_path)}

        def run():
            try:
                for i, (name, data) in enumerate(items):
                    folder, track = int(name[:2]), int(name[3:6])
                    with self.lock:
                        self.job["current"] = name
                    self._upload(data, f"folder={folder}&track={track}", name[3:])
                    with self.lock:
                        self.job["done"] = i + 1
                self._note(f"Voice pack {os.path.basename(zip_path)}: {len(items)} files on the card in /{items[0][0][:2]}/")
                with self.lock:
                    self.job.update(phase="done", current="")
            except Exception as exc:  # report what landed
                with self.lock:
                    self.job.update(phase="error", error=f"{exc} (after {self.job['done']} of {len(items)} files)")
                self._note(f"Voice pack stopped: {exc}")

        threading.Thread(target=run, daemon=True).start()
        return f"Sending {len(items)} prompts to the board"


def _int(value, lo, hi, what):
    try:
        n = int(value)
    except (TypeError, ValueError):
        raise ValueError(f"{what} must be a number") from None
    if not lo <= n <= hi:
        raise ValueError(f"{what} must be {lo}..{hi}")
    return n
