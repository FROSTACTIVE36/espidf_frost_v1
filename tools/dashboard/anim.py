"""Animations from the Animation building portal, for the FROST console.

The portal (a claude.ai artifact) cannot reach this PC, so it saves
frost-anim.json ("Download for console"). The console loads that file,
checks it against the firmware's limits (main/aura_live.cpp), saves it into
the repo, and streams it to the board over the serial console:

    FROST ANIM BEGIN <bytes>  ->  FROST_ANIM: READY <bytes>
    FROST ANIM DATA <n> <b64> ->  FROST_ANIM: ACK <n>       (one at a time)
    FROST ANIM END <crc32>    ->  FROST_ANIM: LOADED <count> | ERROR <why>
    FROST ANIM PLAY <id> / FROST ANIM STOP
"""

import base64
import glob
import json
import math
import os
import re
import threading
import time
import zlib

SCHEMA = "frost.aura.anim"
MAX_BYTES = 32768
MAX_EXPRESSIONS = 32
MAX_KEYS = 64
CHUNK = 120                      # bytes per DATA line -> 160 base64 chars, well under the 256-byte line buffer
PARAMS = ["open", "tilt", "low", "pupil", "gx", "gy", "rot", "dx", "dy", "sparkle", "drip", "sx", "sy", "blink"]
EASES = ["lin", "in", "out", "io", "back"]
SHAPES = ["eye", "closed", "arc", "wink"]
POSE_NUM = ["open", "w", "h", "tilt", "low", "pupil", "gx", "gy", "rot", "drip", "sparkle", "zz", "dim"]
ID_RX = re.compile(r"[a-z0-9_-]{1,23}")
BOARD_PATH = "main/assets/aura_live.json"
SCHEMA_PATH = "main/assets/display_schema.json"


def _num(v):
    return isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v)


def check(bundle):
    """Same rules as aura_live_load_json. Returns (errors, warnings)."""
    errors, warnings = [], []
    if not isinstance(bundle, dict) or bundle.get("schema") != SCHEMA:
        return ["This is not a frost-anim.json from the portal (schema is not frost.aura.anim)."], []
    if bundle.get("version") != 1:
        errors.append(f"Unsupported bundle version {bundle.get('version')!r} (the firmware reads version 1).")
    exprs = bundle.get("expressions")
    if not isinstance(exprs, list):
        return errors + ["expressions must be a list."], warnings
    if len(exprs) > MAX_EXPRESSIONS:
        errors.append(f"{len(exprs)} expressions; the board holds at most {MAX_EXPRESSIONS}.")
    seen = set()
    for i, e in enumerate(exprs):
        if not isinstance(e, dict):
            errors.append(f"Expression {i + 1} is not an object.")
            continue
        eid = e.get("id")
        name = eid or f"#{i + 1}"
        if not isinstance(eid, str) or not ID_RX.fullmatch(eid):
            errors.append(f"{name}: id must be 1-23 characters of a-z, 0-9, _ or -.")
        elif eid in seen:
            errors.append(f"{eid}: id is used twice.")
        seen.add(eid)
        if not _num(e.get("dur")) or not 100 <= e["dur"] <= 60000:
            errors.append(f"{name}: dur must be 100-60000 ms.")
        if "seconds" in e and (not _num(e["seconds"]) or not 0.2 <= e["seconds"] <= 120):
            warnings.append(f"{name}: seconds is clamped to 0.2-120 on the board.")
        label = e.get("label", "")
        if isinstance(label, str) and len(label.encode()) > 23:
            warnings.append(f"{name}: label is cut to 23 bytes on the board.")
        if isinstance(label, str) and any(ord(c) > 126 for c in label):
            warnings.append(f"{name}: the board font only has plain ASCII letters.")
        pose = e.get("pose", {})
        if not isinstance(pose, dict):
            errors.append(f"{name}: pose must be an object.")
            pose = {}
        for k in POSE_NUM:
            if k in pose and not _num(pose[k]):
                warnings.append(f"{name}: pose.{k} is not a number, the board uses its default.")
        for k in ("w", "h"):
            if _num(pose.get(k)) and not 8 <= pose[k] <= 110:
                errors.append(f"{name}: eye size {k} must be 8-110 px.")
        if "col" in pose and not (isinstance(pose["col"], str) and re.fullmatch(r"#[0-9A-Fa-f]{6}", pose["col"])):
            errors.append(f"{name}: col must look like #RRGGBB.")
        if "shape" in pose and pose["shape"] not in SHAPES:
            errors.append(f"{name}: shape must be one of {', '.join(SHAPES)}.")
        tracks = e.get("tracks", {})
        if not isinstance(tracks, dict):
            errors.append(f"{name}: tracks must be an object.")
            continue
        for p, keys in tracks.items():
            if p not in PARAMS:
                errors.append(f"{name}: unknown track {p}.")
                continue
            if not isinstance(keys, list) or not 1 <= len(keys) <= MAX_KEYS:
                errors.append(f"{name}: track {p} needs 1-{MAX_KEYS} keys.")
                continue
            last = -1
            for k in keys:
                if not (isinstance(k, list) and len(k) >= 2 and _num(k[0]) and _num(k[1])):
                    errors.append(f"{name}: track {p} has a key that is not [t, value, ease].")
                    break
                if not 0 <= k[0] <= 65535:
                    errors.append(f"{name}: track {p} key time out of range.")
                    break
                if len(k) > 2 and k[2] is not None and k[2] not in EASES:
                    errors.append(f"{name}: track {p} has unknown ease {k[2]!r}.")
                    break
                if round(k[0]) < last:
                    errors.append(f"{name}: track {p} key times go backwards.")
                    break
                last = round(k[0])
            if _num(e.get("dur")) and keys and isinstance(keys[-1], list) and _num(keys[-1][0]) and keys[-1][0] > e["dur"]:
                warnings.append(f"{name}: track {p} has keys after dur; they are never reached.")
    size = len(board_bytes(bundle))
    if size > MAX_BYTES:
        errors.append(f"The board part is {size} bytes; the firmware takes at most {MAX_BYTES}.")
    return errors, warnings


def board_bytes(bundle):
    """The part the firmware reads: no display schema, compact."""
    slim = {k: bundle[k] for k in ("schema", "version", "created", "fps", "background") if k in bundle}
    slim["expressions"] = [{k: v for k, v in e.items() if k != "builtin"} if isinstance(e, dict) else e
                           for e in bundle.get("expressions", [])]
    return json.dumps(slim, separators=(",", ":"), ensure_ascii=True).encode("ascii")


def summary(bundle, source):
    errors, warnings = check(bundle)
    exprs = [e for e in bundle.get("expressions", []) if isinstance(e, dict)] if isinstance(bundle, dict) else []
    return {
        "source": source,
        "created": bundle.get("created") if isinstance(bundle, dict) else None,
        "count": len(exprs),
        "board_bytes": len(board_bytes(bundle)) if isinstance(bundle, dict) else 0,
        "has_display_schema": isinstance(bundle, dict) and isinstance(bundle.get("display_schema"), dict),
        "custom": [e.get("id") for e in exprs if not e.get("builtin")],
        "errors": errors,
        "warnings": warnings,
    }


def find_download():
    """Newest frost-anim*.json in the user's Downloads folder."""
    home = os.path.expanduser("~")
    dirs = [os.path.join(home, "Downloads")]
    prof = os.environ.get("USERPROFILE")
    if prof:
        dirs.append(os.path.join(prof, "Downloads"))
    files = []
    for d in dict.fromkeys(dirs):
        files += glob.glob(os.path.join(d, "frost-anim*.json"))
    if not files:
        raise FileNotFoundError("No frost-anim*.json in your Downloads folder. In the portal press Download for console first.")
    return max(files, key=os.path.getmtime)


def read_bundle(path):
    with open(path, encoding="utf-8") as fh:
        return json.load(fh)


def save_to_repo(root, bundle):
    """Write the board bundle (built into the firmware) and the display schema. Returns repo-relative paths."""
    written = []
    path = os.path.join(root, BOARD_PATH)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    slim = json.loads(board_bytes(bundle))
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        json.dump(slim, fh, indent=1, ensure_ascii=True)
        fh.write("\n")
    written.append(BOARD_PATH)
    if isinstance(bundle.get("display_schema"), dict):
        with open(os.path.join(root, SCHEMA_PATH), "w", encoding="utf-8", newline="\n") as fh:
            json.dump(bundle["display_schema"], fh, indent=2, ensure_ascii=False)
            fh.write("\n")
        written.append(SCHEMA_PATH)
    return written


class Uploader:
    """Streams a bundle to the board, one acknowledged line at a time."""

    REPLY = re.compile(r"FROST_ANIM: (.*)$")

    def __init__(self, board):
        self.board = board
        self.cv = threading.Condition()
        self.replies = []
        self.state = {"phase": "idle"}
        self.thread = None

    # Board calls this for every log line.
    def on_line(self, line):
        m = self.REPLY.search(line)
        if not m:
            return
        text = m.group(1).strip()
        with self.cv:
            self.replies.append(text)
            del self.replies[:-50]
            self.cv.notify_all()
        if text.startswith(("LOADED", "BOOT")):
            self.state["board_loaded"] = text
        elif text.startswith("LIST "):
            self.state["board_list"] = text[5:].split(",") if text[5:] else []
        elif text.startswith("PLAY "):
            self.state["playing"] = text[5:]
        elif text == "STOP":
            self.state["playing"] = None

    def _wait(self, want, timeout):
        """Wait for a reply starting with want (or ERROR). Returns the reply or None."""
        end = time.time() + timeout
        with self.cv:
            while True:
                for i, r in enumerate(self.replies):
                    if r.startswith(want) or r.startswith("ERROR"):
                        del self.replies[: i + 1]
                        return r
                left = end - time.time()
                if left <= 0:
                    return None
                self.cv.wait(left)

    def busy(self):
        return self.thread is not None and self.thread.is_alive()

    def start(self, data):
        if self.busy():
            raise RuntimeError("An upload is already running")
        with self.cv:
            self.replies.clear()
        self.state.update(phase="sending", sent=0, total=len(data), error=None, started=time.time(), done_at=None)
        self.thread = threading.Thread(target=self._run, args=(data,), daemon=True)
        self.thread.start()

    def _fail(self, msg):
        self.state.update(phase="failed", error=msg, done_at=time.time())

    def _run(self, data):
        try:
            self.board.send_line(f"FROST ANIM BEGIN {len(data)}")
            r = self._wait("READY", 3)
            if r is None:
                return self._fail("The board did not answer. Flash the firmware with animation upload (FROST ANIM) first, "
                                  "and check the monitor is attached and the board is not busy.")
            if r.startswith("ERROR"):
                return self._fail(r[6:])
            for seq, off in enumerate(range(0, len(data), CHUNK)):
                chunk = base64.b64encode(data[off:off + CHUNK]).decode("ascii")
                self.board.send_line(f"FROST ANIM DATA {seq} {chunk}")
                r = self._wait(f"ACK {seq}", 3)
                if r is None:
                    return self._fail(f"No answer for chunk {seq + 1}. The serial link dropped or the board rebooted.")
                if r.startswith("ERROR"):
                    return self._fail(r[6:])
                self.state["sent"] = min(len(data), off + CHUNK)
            self.board.send_line(f"FROST ANIM END {zlib.crc32(data) & 0xFFFFFFFF:08x}")
            r = self._wait("LOADED", 5)
            if r is None:
                return self._fail("The board took the data but did not confirm loading it.")
            if r.startswith("ERROR"):
                return self._fail(r[6:])
            self.state.update(phase="done", board_loaded=r, done_at=time.time())
        except Exception as exc:  # serial errors
            self._fail(str(exc))
