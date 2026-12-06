"""Voice prompts for FROST Aura: Google Cloud Text-to-Speech -> DFPlayer SD voice pack.

The board plays tones from /mp3/NNNN.mp3. With a voice N set (VOICE:SET:N over
serial, or "audio": {"voice": N} in the config) it plays its announcements from
/NN/NNN.mp3 instead, with the same track numbers. This module makes those files:

* the voice list and the audio come straight from the Text-to-Speech REST API
  (urllib only, no extra packages);
* the API key comes only from the GOOGLE_TTS_API_KEY environment variable
  (on Windows also the saved user variable, so a console restart is not
  needed after `setx`). It is never sent to the page, written to disk or logged;
* every synthesis is cached by hash(voice + text + settings) in voice_cache/,
  so building again only pays for phrases that changed;
* with ffmpeg on PATH each prompt gets 300 ms of leading silence (the DFPlayer
  clips the first moment) and the same loudness; without it they are copied
  as they are and the page warns;
* a pack is staged and zipped under out/voice_packs/ first, then copied to the
  folder you picked (e.g. the SD card). Nothing reaches that folder unless
  every phrase built.
"""

import base64
import ctypes
import datetime
import hashlib
import json
import os
import re
import shutil
import subprocess
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile

API = "https://texttospeech.googleapis.com/v1"
LANGUAGE = "en-IN"
SETTINGS = {"audioEncoding": "MP3", "sampleRateHertz": 44100, "speakingRate": 0.95}
LEAD_SILENCE_MS = 300
FAMILY_ORDER = ("Chirp3-HD", "Neural2", "Wavenet")
# Wellness wording only: the product never claims to treat, cure or prevent anything.
BANNED_RX = re.compile(r"\b(treat|cure|cures|cured|curing|prevent|prevents|prevented|prevention|preventing)\b", re.I)
MAX_TEXT = 300

SETUP_STEPS = [
    "Open console.cloud.google.com and create (or pick) a project with billing enabled.",
    "APIs & Services > Library: enable \"Cloud Text-to-Speech API\".",
    "APIs & Services > Credentials > Create credentials > API key.",
    "Edit the key: API restrictions > Restrict key > tick only \"Cloud Text-to-Speech API\". Save.",
    "On this PC run in PowerShell: setx GOOGLE_TTS_API_KEY \"<your key>\"  (never paste the key into chat or the repo).",
    "Press Check again on this page (or restart the FROST Console).",
]

TRACKS = {  # firmware track numbers (audio_manager.cpp) and the reminder each one is for
    1: "Welcome", 11: "Hydration", 13: "Eye break", 14: "Stretch", 15: "Medication",
    16: "Bottle clean (quick rinse)", 17: "Bottle clean (deep)", 19: "Walk",
    20: "Pomodoro focus", 21: "Pomodoro break", 22: "Meditation", 23: "Custom reminder",
    24: "Place bottle", 25: "Calibration: remove bottle", 26: "Calibration: place empty bottle",
    27: "Calibration: place full bottle", 28: "Calibration complete", 29: "Calibration failed",
    30: "Low water",
}


def api_key():
    key = os.environ.get("GOOGLE_TTS_API_KEY", "").strip()
    if not key and os.name == "nt":
        try:  # picked up after `setx` without restarting the console
            import winreg
            with winreg.OpenKey(winreg.HKEY_CURRENT_USER, "Environment") as k:
                key = str(winreg.QueryValueEx(k, "GOOGLE_TTS_API_KEY")[0]).strip()
        except OSError:
            key = ""
    return key


def _scrub(text, key):
    return text.replace(key, "***") if key else text


def _need_key():
    key = api_key()
    if not key:
        raise ValueError("GOOGLE_TTS_API_KEY is not set on this PC. Follow the setup steps on the Voices tab.")
    return key


def _call(method, path, query=None, body=None, timeout=30):
    key = _need_key()
    q = dict(query or {}, key=key)
    url = f"{API}/{path}?{urllib.parse.urlencode(q)}"
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(url, data=data, method=method, headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return json.loads(r.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        try:
            msg = json.loads(exc.read().decode("utf-8", "replace")).get("error", {}).get("message", "")
        except ValueError:
            msg = ""
        hint = {400: "", 401: " Check the API key.", 403: " Check that the key is allowed to use the Text-to-Speech API and billing is on.",
                429: " Quota reached; wait a minute."}.get(exc.code, "")
        raise RuntimeError(_scrub(f"Google Text-to-Speech said HTTP {exc.code}: {msg or exc.reason}.{hint}", key)) from None
    except urllib.error.URLError as exc:
        raise RuntimeError(_scrub(f"Could not reach Google Text-to-Speech: {exc.reason}", key)) from None


def _family(name):
    for fam in FAMILY_ORDER:
        if f"-{fam}-" in name:
            return fam
    return name.split("-")[2] if name.count("-") >= 3 else "Other"


def sound_name(name):
    """en-IN-Chirp3-HD-Achernar -> Achernar."""
    return name.rsplit("-", 1)[-1]


class Voices:
    def __init__(self, board, here):
        self.board = board
        self.here = here
        self.phrases_path = os.path.join(here, "voice_phrases.json")
        self.cache_dir = os.path.join(here, "voice_cache")
        self.pack_dir = os.path.join(here, "out", "voice_packs")
        self.lock = threading.Lock()
        self.voice_list = {"at": 0, "voices": []}
        self.job = {"phase": "idle", "done": 0, "total": 0, "current": "", "log": [], "error": None,
                    "warnings": [], "zip": None, "dest": None, "started": None, "finished": None}
        self.board_reply = {"line": None, "at": None, "voice": None}

    # ---- status ---------------------------------------------------------
    def status(self):
        with self.lock:
            job = json.loads(json.dumps(self.job))
        return {"key_set": bool(api_key()), "setup": SETUP_STEPS, "ffmpeg": bool(shutil.which("ffmpeg")),
                "phrases": self.load_phrases(), "job": job, "board": dict(self.board_reply),
                "attached": self.board.ser is not None, "port": self.board.port, "drives": drives(),
                "voices": self.voice_list["voices"], "settings": SETTINGS, "lead_ms": LEAD_SILENCE_MS}

    # Serial log lines (FROST_VOICE: ...) from Board._parse
    def on_line(self, line):
        m = re.search(r".*FROST_VOICE: (\S.*)$", line)  # the last one: the log tag is FROST_VOICE too
        if not m:
            return
        reply = m.group(1).strip()
        self.board_reply.update(line=reply, at=time.time())
        v = re.match(r"OK:(?:VOICE|SET):(\d+)", reply)
        if v:
            self.board_reply["voice"] = int(v.group(1))

    # ---- phrases --------------------------------------------------------
    def load_phrases(self):
        try:
            with open(self.phrases_path, encoding="utf-8") as fh:
                return json.load(fh)
        except (OSError, ValueError):
            return {"voice": "", "folder": 1, "phrases": []}

    def save_phrases(self, body):
        data = {"voice": str(body.get("voice") or ""), "folder": _folder(body.get("folder")),
                "phrases": _clean_phrases(body.get("phrases"), strict=False)}
        tmp = self.phrases_path + ".tmp"
        with open(tmp, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(data, fh, indent=2, ensure_ascii=False)
            fh.write("\n")
        os.replace(tmp, self.phrases_path)
        return len(data["phrases"])

    # ---- Google ---------------------------------------------------------
    def list_voices(self, force=False):
        if not force and self.voice_list["voices"] and time.time() - self.voice_list["at"] < 600:
            return self.voice_list["voices"]
        rows = []
        for v in _call("GET", "voices", {"languageCode": LANGUAGE}).get("voices", []):
            if v.get("ssmlGender") != "FEMALE" or LANGUAGE not in v.get("languageCodes", []):
                continue
            fam = _family(v["name"])
            rows.append({"name": v["name"], "family": fam, "label": f"{sound_name(v['name'])} · {fam}",
                         "rate": v.get("naturalSampleRateHertz")})
        rank = {f: i for i, f in enumerate(FAMILY_ORDER)}
        rows.sort(key=lambda r: (rank.get(r["family"], len(rank)), r["name"]))
        self.voice_list = {"at": time.time(), "voices": rows}
        return rows

    def _cache_path(self, voice, text):
        h = hashlib.sha256(json.dumps({"voice": voice, "text": text, "settings": SETTINGS, "lang": LANGUAGE},
                                      sort_keys=True).encode("utf-8")).hexdigest()[:32]
        return os.path.join(self.cache_dir, h + ".mp3")

    def synth(self, voice, text):
        """MP3 bytes for one phrase and whether it came from the cache (no charge)."""
        if not re.fullmatch(r"[a-z]{2,3}-[A-Z]{2}-[A-Za-z0-9-]+", voice or ""):
            raise ValueError("Pick a voice first")
        text = (text or "").strip()
        if not text:
            raise ValueError("The phrase is empty")
        path = self._cache_path(voice, text)
        if os.path.exists(path):
            with open(path, "rb") as fh:
                return fh.read(), True
        body = {"input": {"text": text}, "voice": {"languageCode": LANGUAGE, "name": voice}, "audioConfig": dict(SETTINGS)}
        try:
            res = _call("POST", "text:synthesize", body=body)
        except RuntimeError as exc:
            if "HTTP 400" in str(exc) and "rate" in str(exc).lower():  # a voice that refuses speakingRate
                body["audioConfig"].pop("speakingRate")
                res = _call("POST", "text:synthesize", body=body)
            else:
                raise
        audio = base64.b64decode(res.get("audioContent") or b"")
        if not audio:
            raise RuntimeError("Google returned no audio")
        os.makedirs(self.cache_dir, exist_ok=True)
        tmp = path + ".tmp"
        with open(tmp, "wb") as fh:
            fh.write(audio)
        os.replace(tmp, path)
        return audio, False

    def preview(self, voice, text):
        audio, cached = self.synth(voice, text)
        return {"ok": True, "audio": "data:audio/mpeg;base64," + base64.b64encode(audio).decode("ascii"),
                "cached": cached, "output": "Playing (cached, no charge)" if cached else "Playing"}

    # ---- board ----------------------------------------------------------
    def board_line(self, text):
        if not self.board.ser:
            raise ValueError("Attach the serial monitor first (Board tab)")
        self.board_reply.update(line=None, at=None)
        self.board.send_line(text)

    # ---- build ----------------------------------------------------------
    def start_build(self, body):
        with self.lock:
            if self.job["phase"] == "running":
                raise ValueError("A voice pack is already building")
        voice = str(body.get("voice") or "")
        if not voice:
            raise ValueError("Pick a voice first")
        folder = _folder(body.get("folder"))
        phrases = _clean_phrases(body.get("phrases"), strict=True)
        dest = (body.get("dest") or "").strip()
        if dest:
            dest = os.path.abspath(dest)
            if not os.path.isdir(dest):
                raise ValueError(f"Folder {dest} does not exist (is the SD card in?)")
        _need_key()
        with self.lock:
            self.job = {"phase": "running", "done": 0, "total": len(phrases), "current": "Starting", "log": [],
                        "error": None, "warnings": [], "zip": None, "dest": dest or None, "started": time.time(),
                        "finished": None, "folder": folder, "voice": voice}
        threading.Thread(target=self._build, args=(voice, folder, phrases, dest), daemon=True).start()
        return f"Building {len(phrases)} prompts for folder {folder:02d}…"

    def _log(self, text, warn=False):
        with self.lock:
            self.job["log"].append(text)
            if warn:
                self.job["warnings"].append(text)

    def _build(self, voice, folder, phrases, dest):
        stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        nn = f"{folder:02d}"
        stage = os.path.join(self.pack_dir, f"voice_{nn}_{stamp}")
        zip_path = stage + ".zip"
        ffmpeg = shutil.which("ffmpeg")
        try:
            os.makedirs(os.path.join(stage, nn))
            if not ffmpeg:
                self._log("ffmpeg is not on PATH: prompts are copied as Google made them, without the 300 ms lead-in "
                          "or loudness levelling. The DFPlayer may clip the first syllable.", warn=True)
            billed = 0
            for i, p in enumerate(phrases):
                name = f"{p['track']:03d}.mp3"
                with self.lock:
                    self.job["current"] = f"{nn}/{name} {p['name']}"
                audio, cached = self.synth(voice, p["text"])
                billed += 0 if cached else len(p["text"])
                out = os.path.join(stage, nn, name)
                if ffmpeg:
                    _ffmpeg_process(ffmpeg, audio, out)
                else:
                    with open(out, "wb") as fh:
                        fh.write(audio)
                self._log(f"{nn}/{name}  {'cached' if cached else 'new'}  {p['text']}")
                with self.lock:
                    self.job["done"] = i + 1
            readme = _readme(voice, folder, phrases, bool(ffmpeg))
            with open(os.path.join(stage, "README.txt"), "w", encoding="utf-8", newline="\r\n") as fh:
                fh.write(readme)
            with zipfile.ZipFile(zip_path + ".tmp", "w", zipfile.ZIP_DEFLATED) as z:
                for p in phrases:
                    z.write(os.path.join(stage, nn, f"{p['track']:03d}.mp3"), f"{nn}/{p['track']:03d}.mp3")
                z.write(os.path.join(stage, "README.txt"), "README.txt")
            os.replace(zip_path + ".tmp", zip_path)
            with self.lock:
                self.job["zip"] = os.path.basename(zip_path)
            self._log(f"Zip: tools/dashboard/out/voice_packs/{os.path.basename(zip_path)}  ({billed} new characters sent to Google)")
            if dest:
                self._copy_to(dest, stage, nn, phrases, readme)
            with self.lock:
                self.job.update(phase="done", current="", finished=time.time())
        except Exception as exc:  # report, and never leave a half-built pack behind
            shutil.rmtree(stage, ignore_errors=True)
            for leftover in (zip_path + ".tmp", zip_path):
                if os.path.exists(leftover) and not self.job.get("zip"):
                    os.remove(leftover)
            with self.lock:
                self.job.update(phase="error", error=str(exc), finished=time.time())
            return
        shutil.rmtree(stage, ignore_errors=True)  # the zip keeps the pack

    def _copy_to(self, dest, stage, nn, phrases, readme):
        """Copy into <dest>/NN/ file by file (temp name, then rename). Report exactly what landed if it stops."""
        target = os.path.join(dest, nn)
        os.makedirs(target, exist_ok=True)
        written = []
        try:
            for p in phrases:
                name = f"{p['track']:03d}.mp3"
                tmp = os.path.join(target, f"{p['track']:03d}.tmp")
                shutil.copyfile(os.path.join(stage, nn, name), tmp)
                os.replace(tmp, os.path.join(target, name))
                written.append(name)
            with open(os.path.join(dest, f"README_voice_{nn}.txt"), "w", encoding="utf-8", newline="\r\n") as fh:
                fh.write(readme)
        except OSError as exc:
            raise RuntimeError(f"Copy to {target} stopped after {len(written)} of {len(phrases)} files ({exc}). "
                               f"That folder now has a partial pack: build again, or copy the zip by hand.") from None
        self._log(f"Copied {len(written)} files to {target} and README_voice_{nn}.txt to {dest}")
        extra = sorted(f for f in os.listdir(target) if f.lower().endswith(".mp3") and f not in written)
        if extra:
            self._log(f"{target} also has older files not in this pack: {', '.join(extra)} (left as they are)", warn=True)

    def zip_path(self, name):
        if not re.fullmatch(r"voice_\d\d_\d{8}_\d{6}\.zip", name or ""):
            raise ValueError("bad name")
        path = os.path.join(self.pack_dir, name)
        if not os.path.exists(path):
            raise ValueError("not found")
        return path


def _folder(value):
    try:
        n = int(value)
    except (TypeError, ValueError):
        raise ValueError("Folder must be a number 1-99") from None
    if not 1 <= n <= 99:
        raise ValueError("Folder must be 1-99 (01-99 on the SD card)")
    return n


def _clean_phrases(rows, strict):
    if not isinstance(rows, list):
        raise ValueError("No phrases")
    out, seen = [], set()
    for r in rows:
        try:
            track = int(r.get("track"))
        except (TypeError, ValueError, AttributeError):
            raise ValueError("Every row needs a track number") from None
        text = " ".join(str(r.get("text") or "").split())
        name = str(r.get("name") or TRACKS.get(track, f"Track {track}")).strip()[:60]
        if not 1 <= track <= 255:
            raise ValueError(f"Track {track}: must be 1-255 (file 001-255.mp3)")
        if track in seen:
            raise ValueError(f"Track {track:03d} is in the table twice")
        seen.add(track)
        if len(text) > MAX_TEXT:
            raise ValueError(f"Track {track:03d}: keep the phrase under {MAX_TEXT} characters")
        if strict:
            if not text:
                raise ValueError(f"Track {track:03d} ({name}) has no phrase")
            bad = BANNED_RX.search(text)
            if bad:
                raise ValueError(f"Track {track:03d}: \"{bad.group(0)}\" is medical-claim wording. Use wellness wording.")
        out.append({"track": track, "name": name, "text": text})
    if strict and not out:
        raise ValueError("No phrases to build")
    return sorted(out, key=lambda r: r["track"])


def _ffmpeg_process(ffmpeg, audio, out):
    """300 ms of silence first (DFPlayer clips the start) and one loudness for every prompt."""
    tmp_in, tmp_out = out + ".in.mp3", out + ".tmp.mp3"
    with open(tmp_in, "wb") as fh:
        fh.write(audio)
    try:
        p = subprocess.run(
            [ffmpeg, "-y", "-hide_banner", "-loglevel", "error", "-i", tmp_in,
             "-af", f"loudnorm=I=-16:TP=-1.5:LRA=11,adelay={LEAD_SILENCE_MS}:all=1",
             "-ar", "44100", "-ac", "1", "-codec:a", "libmp3lame", "-b:a", "128k", tmp_out],
            capture_output=True, text=True, timeout=60,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        if p.returncode or not os.path.exists(tmp_out):
            raise RuntimeError(f"ffmpeg failed on {os.path.basename(out)}: {(p.stderr or '').strip()[-300:]}")
        os.replace(tmp_out, out)
    finally:
        for f in (tmp_in, tmp_out):
            if os.path.exists(f):
                os.remove(f)


def _readme(voice, folder, phrases, processed):
    nn = f"{folder:02d}"
    lines = [
        "FROST Aura voice pack",
        "=====================",
        f"Voice:   {voice} (Google Cloud Text-to-Speech, {LANGUAGE})",
        f"Folder:  /{nn}/  -> set it on the board with VOICE:SET:{folder} or \"audio\": {{\"voice\": {folder}}}",
        f"Audio:   MP3 {SETTINGS['sampleRateHertz']} Hz, speaking rate {SETTINGS['speakingRate']}"
        + (f", {LEAD_SILENCE_MS} ms lead-in, loudness levelled (ffmpeg)" if processed else ", not processed (no ffmpeg)"),
        f"Built:   {datetime.datetime.now().strftime('%Y-%m-%d %H:%M')}",
        "",
        "Copy the /" + nn + "/ folder to the root of the DFPlayer microSD card, next to /mp3/.",
        "Tones and music stay in /mp3/NNNN.mp3; voice = 0 plays only those.",
        "",
        "Track  File            Reminder                         Phrase",
    ]
    for p in phrases:
        lines.append(f"{p['track']:>5}  {nn}/{p['track']:03d}.mp3      {p['name'][:32]:<32} {p['text']}")
    return "\n".join(lines) + "\n"


def drives():
    """Removable drives (SD card readers) on Windows, for the folder picker."""
    if os.name != "nt":
        return []
    out = []
    try:
        k32 = ctypes.windll.kernel32
        mask = k32.GetLogicalDrives()
        for i in range(26):
            if not mask & (1 << i):
                continue
            root = f"{chr(65 + i)}:\\"
            kind = k32.GetDriveTypeW(root)
            if kind != 2:  # DRIVE_REMOVABLE
                continue
            label = ctypes.create_unicode_buffer(261)
            fs = ctypes.create_unicode_buffer(261)
            ok = k32.GetVolumeInformationW(root, label, 261, None, None, None, fs, 261)
            if not ok:
                continue  # empty card reader
            free = ctypes.c_ulonglong(0)
            k32.GetDiskFreeSpaceExW(root, None, None, ctypes.byref(free))
            out.append({"path": root, "label": label.value, "fs": fs.value, "free_gb": round(free.value / 1e9, 1),
                        "has_mp3": os.path.isdir(os.path.join(root, "mp3"))})
    except Exception:
        return out
    return out
