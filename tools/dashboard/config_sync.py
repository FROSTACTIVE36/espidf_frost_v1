"""Send a frost-config.json (schema_ver 6) to the board over USB serial.

The habit.frostactive.com web app sends the same JSON over BLE as
JSON_BEGIN / JSON_CHUNK:<text> / JSON_END. The firmware's serial console
feeds ``FROST BLE <command>`` into that same BLE command handler and logs
the result as ``FROST_BLE: <status>``, so this module replays the web app's
sync over the serial link and waits for each answer.

After JSON_END the board parses the JSON on a worker task, logs
"JSON configuration applied" (or "failed"), then one ``SCHEDULE <type>``
line per reminder type, which we keep so the page can show what the board
actually scheduled.
"""

import json
import os
import re
import threading
import time

CHUNK = 160            # console lines are at most 255 chars; "FROST BLE JSON_CHUNK:" takes 21
MAX_JSON = 8191        # JSON_CONFIG_MAX_LEN 8192 in bluetooth.cpp, minus the terminator
STATUS_RX = re.compile(r"FROST_BLE: ((?:OK|ERROR)\S*)\s*$")  # the bridge's echo; not "Status: ..." or other FROST_BLE logs
APPLIED_RX = re.compile(r"JSON configuration (applied|failed)")
SCHEDULE_RX = re.compile(r"SCHEDULE (.+)$")


def compact(config):
    """The exact bytes we send: minified, ASCII only (the serial link is ASCII; cJSON decodes \\u escapes)."""
    if not isinstance(config, dict) or not isinstance(config.get("reminders"), dict):
        raise ValueError("This is not a FROST config: it has no reminders section")
    meta = config.get("_meta") or {}
    if meta.get("schema_ver") != 6:
        raise ValueError(f"Expected _meta.schema_ver 6, got {meta.get('schema_ver')!r}")
    text = json.dumps(config, separators=(",", ":"), ensure_ascii=True)
    if len(text) > MAX_JSON:
        raise ValueError(f"The config is {len(text)} bytes; the board accepts at most {MAX_JSON}. Remove some times or habits.")
    return text


class ConfigPush:
    def __init__(self, board, store_dir):
        self.board = board
        self.store = os.path.join(store_dir, "frost-config.json")
        self.cv = threading.Condition()
        self.replies = []
        self.thread = None
        self.state = {"phase": "idle", "sent": 0, "total": 0, "error": None, "started": None, "done_at": None,
                      "schedule": [], "board_status": None}

    # Serial log lines arrive here from Board._parse
    def on_line(self, line):
        m = STATUS_RX.search(line)
        if m:
            self.state["board_status"] = m.group(1)
            self._push(("status", m.group(1)))
        m = APPLIED_RX.search(line)
        if m:
            self._push(("applied", m.group(1)))
        m = SCHEDULE_RX.search(line)
        if m and self.busy():
            self.state["schedule"].append(m.group(1))

    def _push(self, item):
        with self.cv:
            self.replies.append(item)
            self.cv.notify_all()

    def _wait(self, kind, timeout):
        end = time.time() + timeout
        with self.cv:
            while True:
                for i, (k, v) in enumerate(self.replies):
                    if k == kind:
                        del self.replies[: i + 1]
                        return v
                left = end - time.time()
                if left <= 0:
                    return None
                self.cv.wait(left)

    def busy(self):
        return self.thread is not None and self.thread.is_alive()

    def saved(self):
        try:
            with open(self.store, encoding="utf-8") as fh:
                return {"config": json.load(fh), "saved_at": os.path.getmtime(self.store)}
        except (OSError, ValueError):
            return {"config": None, "saved_at": None}

    def save(self, config):
        text = compact(config)
        os.makedirs(os.path.dirname(self.store), exist_ok=True)
        with open(self.store, "w", encoding="utf-8") as fh:
            json.dump(config, fh, indent=2)
        return len(text)

    def start(self, config, clock=None):
        if self.busy():
            raise RuntimeError("A config is already being sent")
        if not self.board.ser:
            raise RuntimeError("Attach the serial monitor first (Board tab)")
        text = compact(config)
        if clock is not None and not re.fullmatch(r"\d{4}-\d\d-\d\d \d\d:\d\d:\d\d", str(clock)):
            raise ValueError("Bad clock value")
        self.save(config)
        with self.cv:
            self.replies.clear()
        self.state.update(phase="sending", sent=0, total=len(text), error=None, started=time.time(), done_at=None,
                          schedule=[], clock=None)
        self.thread = threading.Thread(target=self._run, args=(text, clock), daemon=True)
        self.thread.start()
        return f"Sending {len(text)} bytes to the board…"

    def _fail(self, msg):
        self.state.update(phase="failed", error=msg, done_at=time.time())

    def _cmd(self, command, expect, timeout=3):
        self.board.send_line("FROST BLE " + command)
        r = self._wait("status", timeout)
        if r is None:
            raise TimeoutError(f"The board did not answer {command.split(':')[0].split(' ')[0]}. Is the monitor attached and the "
                               "firmware new enough to have the FROST BLE serial bridge?")
        if r != expect:
            raise RuntimeError(f"The board answered {r} to {command.split(':')[0].split(' ')[0]}")
        return r

    def _run(self, text, clock):
        try:
            if clock:
                self._cmd(f"SET {clock}", "OK:TIME_SET")
                self.state["clock"] = clock
            self._cmd("JSON_BEGIN", "OK:JSON_BEGIN")
            for off in range(0, len(text), CHUNK):
                self._cmd("JSON_CHUNK:" + text[off:off + CHUNK], "OK:JSON_CHUNK")
                self.state["sent"] = min(len(text), off + CHUNK)
            self.board.send_line("FROST BLE JSON_END")
            r = self._wait("status", 3)
            if r and r.startswith("ERROR"):
                return self._fail(f"The board rejected the config: {r}")
            applied = self._wait("applied", 10)
            if applied is None:
                return self._fail("The board took the data but did not report applying it.")
            if applied != "applied":
                return self._fail("The board could not parse this config (ERROR:JSON_PARSE_FAILED). See the Board log.")
            time.sleep(1.0)  # let the SCHEDULE lines arrive
            self.state.update(phase="done", done_at=time.time())
        except Exception as exc:  # timeouts, wrong answers, serial errors
            try:
                if not isinstance(exc, OSError):
                    self.board.send_line("FROST BLE JSON_CANCEL")
            except Exception:
                pass
            self._fail(str(exc))
