"""Firmware lock checks (Reminders tab): NFR-CON-01 on a real board over USB serial.

The firmware feeds ``FROST BLE <command>`` lines from the serial console into the
same handler the app reaches over Bluetooth, and logs every reply as
``FROST_BLE: Status: <reply>``. The new engine lock sits on that path, so these
checks exercise it without the web app:

  config  send a schedule (JSON_BEGIN / JSON_CHUNK / JSON_END) and wait for "applied"
  stats   read today's statistics (STATS:GET, STATS:NEXT ... STATS_END)
  load    show a reminder (CHAKRA:START), then send a schedule while reading STATS
          over and over; nothing may freeze, reboot or answer ERROR:BUSY
  clock   set the clock (SET ...), read it back (GET_TIME) and read BOTTLE:STATUS

Each check records pass/fail, what was seen, and the slowest reply.

Two ways to reach the handler (transport):
  usb  "FROST BLE <command>" lines on the USB serial console; replies from the log.
  ble  real Bluetooth from this PC, like the web app: write the command characteristic,
       read it back for the reply (blelink.py). The USB log stays attached to catch
       reboots / Guru Meditation and the "JSON configuration applied" line.
"""

import re
import threading
import time

import blelink
import config_sync

APPLIED_RX = re.compile(r"JSON configuration (applied|failed)")
SCHEDULE_RX = re.compile(r"SCHEDULE (.+)$")
BLE_CHUNK = 100   # "JSON_CHUNK:" + 100 = 111 bytes; a BLE write takes at most 127
STATUS_RX = re.compile(r"FROST_BLE: Status: (.+?)\s*$")
TROUBLE_RX = re.compile(r"Guru Meditation|abort\(\) was called|panic'ed|Stack canary|rst:0x[0-9a-f]+|Starting FROST firmware|"
                        r"Task watchdog got triggered", re.I)
CHECKS = ("config", "stats", "load", "clock")
SLOW_S = 2.0   # a reply slower than this counts as a stall


class LockCheck:
    def __init__(self, board, config_source):
        self.board = board
        self.config_source = config_source   # () -> frost-config dict to send
        self.cv = threading.Condition()
        self.replies = []
        self.trouble = []
        self.thread = None
        self.state = {"running": None, "results": {}, "transport": "usb", "ble": None}
        self.transport = "usb"
        self.ble = blelink.BleLink()
        self.applied = []      # BLE config: "applied"/"failed" from the USB log
        self.schedule = []     # BLE config: SCHEDULE lines from the USB log
        self.ble_config_busy = False

    # Every serial line arrives here from Board._parse
    def on_line(self, line):
        m = STATUS_RX.search(line)
        if m:
            with self.cv:
                self.replies.append((time.time(), m.group(1)))
                self.cv.notify_all()
        if self.busy() and TROUBLE_RX.search(line):
            self.trouble.append(line.strip()[:160])
        if self.ble_config_busy:
            m = APPLIED_RX.search(line)
            if m:
                with self.cv:
                    self.applied.append(m.group(1))
                    self.cv.notify_all()
            m = SCHEDULE_RX.search(line)
            if m:
                self.schedule.append(m.group(1))

    def busy(self):
        return self.thread is not None and self.thread.is_alive()

    def start(self, which, transport="usb", ble_name=None):
        if transport not in ("usb", "ble"):
            raise ValueError("transport is usb or ble")
        if transport == "ble" and not blelink.BleLink.available():
            raise RuntimeError("Bluetooth needs the bleak package: pip install bleak (in the console's Python)")
        if self.busy():
            raise RuntimeError("A check is already running")
        if self.board.config.busy():
            raise RuntimeError("A schedule is being sent; wait for it to finish")
        if not self.board.ser:
            raise RuntimeError("Attach the serial monitor first (it watches the board log for reboots)")
        self.transport = transport
        self.ble_name = ble_name or None
        self.state["transport"] = transport
        names = CHECKS if which == "all" else (which,)
        if any(n not in CHECKS for n in names):
            raise ValueError("Unknown check " + str(which))
        for n in names:
            self.state["results"][n] = {"status": "waiting", "detail": "", "lines": [], "slowest_s": None}
        self.thread = threading.Thread(target=self._run, args=(names,), daemon=True)
        self.thread.start()
        return "Running " + ", ".join(names) + "…"

    # ---- helpers
    def _ask(self, command, accept, timeout=SLOW_S * 2):
        """Send one command; return (reply, seconds). accept(reply) picks our reply among others."""
        if self.transport == "ble":
            return self.ble.ask(command, accept, timeout)
        with self.cv:
            mark = len(self.replies)
        sent = time.time()
        self.board.send_line("FROST BLE " + command)
        end = sent + timeout
        with self.cv:
            while True:
                for t, r in self.replies[mark:]:
                    if r.startswith("ERROR:BUSY") or accept(r):
                        return r, t - sent
                left = end - time.time()
                if left <= 0:
                    return None, timeout
                self.cv.wait(left)

    def _read_stats(self, res):
        r, s = self._ask("STATS:GET", lambda x: x.startswith("STATS_BEGIN") or x.startswith("ERROR:STATS"))
        slowest, lines = s, []
        if r is None:
            raise RuntimeError("No answer to STATS:GET")
        if not r.startswith("STATS_BEGIN"):
            raise RuntimeError("STATS:GET answered " + r)
        lines.append(r)
        for _ in range(40):
            r, s = self._ask("STATS:NEXT", lambda x: not x.startswith("OK:") and not x.startswith("STATS_BEGIN"))
            slowest = max(slowest, s)
            if r is None:
                raise RuntimeError("No answer to STATS:NEXT after " + lines[-1])
            if r.startswith("ERROR"):
                raise RuntimeError("STATS:NEXT answered " + r)
            lines.append(r)
            if r == "STATS_END":
                break
        else:
            raise RuntimeError("STATS never reached STATS_END")
        res["slowest_s"] = round(max(res["slowest_s"] or 0, slowest), 2)
        return lines

    def _send_config(self, timeout=40):
        if self.transport == "ble":
            return self._send_config_ble(timeout)
        cfg = self.config_source()
        if not cfg:
            raise RuntimeError("No schedule to send: build one on this page first")
        self.board.config.start(cfg)
        end = time.time() + timeout
        while self.board.config.busy() and time.time() < end:
            time.sleep(0.2)
        st = self.board.config.state
        if st.get("phase") != "done":
            raise RuntimeError(st.get("error") or "The schedule was not applied in time")
        return round(st["done_at"] - st["started"], 2)

    def _send_config_ble(self, timeout=40):
        """JSON_BEGIN / JSON_CHUNK: / JSON_END over Bluetooth, like the web app."""
        cfg = self.config_source()
        if not cfg:
            raise RuntimeError("No schedule to send: build one on this page first")
        text = config_sync.compact(cfg)
        with self.cv:
            self.applied = []
        self.schedule = []
        self.ble_config_busy = True
        started = time.time()
        try:
            r, _ = self._ask("JSON_BEGIN", lambda x: x.startswith("OK:JSON_BEGIN") or x.startswith("ERROR"))
            if r != "OK:JSON_BEGIN":
                raise RuntimeError("JSON_BEGIN answered " + str(r))
            for off in range(0, len(text), BLE_CHUNK):
                r, _ = self._ask("JSON_CHUNK:" + text[off:off + BLE_CHUNK],
                                 lambda x: x.startswith("OK:JSON_CHUNK") or x.startswith("ERROR"))
                if r != "OK:JSON_CHUNK":
                    self._ask("JSON_CANCEL", lambda x: True)
                    raise RuntimeError(f"JSON_CHUNK at byte {off} answered {r}")
            r, _ = self._ask("JSON_END", lambda x: True)
            if r and r.startswith("ERROR"):
                raise RuntimeError("JSON_END answered " + r)
            end = started + timeout
            with self.cv:
                while not self.applied and time.time() < end:
                    self.cv.wait(0.5)
                got = self.applied[0] if self.applied else None
            if got is None:
                raise RuntimeError("The board took the data but the log never said it was applied")
            if got != "applied":
                raise RuntimeError("The board could not apply this config (JSON configuration failed)")
            took = round(time.time() - started, 2)
            time.sleep(1.0)   # let the SCHEDULE lines arrive
            return took
        finally:
            self.ble_config_busy = False

    def _schedule_lines(self):
        if self.transport == "ble":
            return list(self.schedule)
        return list(self.board.config.state.get("schedule") or [])

    # ---- the checks
    def _check_config(self, res):
        took = self._send_config()
        sched = self._schedule_lines()
        res["detail"] = f"Schedule applied in {took} s; {len(sched)} SCHEDULE lines."
        res["lines"] = sched[:12]

    def _check_stats(self, res):
        lines = self._read_stats(res)
        res["detail"] = f"{len(lines)} statistics lines, STATS_BEGIN to STATS_END."
        res["lines"] = lines[:16]

    def _check_load(self, res):
        r, _ = self._ask("CHAKRA:START", lambda x: x.startswith("OK:CHAKRA") or x.startswith("ERROR"))
        if r != "OK:CHAKRA_START":
            raise RuntimeError("CHAKRA:START answered " + str(r))
        time.sleep(2.5)   # the reminder is on screen and the main loop is drawing it
        err = []
        rounds = [0]

        def hammer():
            while not done.is_set():
                try:
                    self._read_stats(res)
                    rounds[0] += 1
                except Exception as exc:   # noqa: BLE001
                    err.append(str(exc))
                    return
                time.sleep(0.1)

        done = threading.Event()
        t = threading.Thread(target=hammer, daemon=True)
        t.start()
        try:
            took = self._send_config()
            time.sleep(3)   # keep reading while the worker applies and the main loop picks it up
        finally:
            done.set()
            t.join(15)
            self._ask("REMINDER:ACK", lambda x: x.startswith("OK:REMINDER") or x.startswith("ERROR"))
        if err:
            raise RuntimeError("While the schedule was applied: " + err[0])
        if rounds[0] == 0:
            raise RuntimeError("No complete STATS read finished during the upload")
        res["detail"] = (f"Reminder on screen; schedule applied in {took} s while {rounds[0]} full STATS reads ran. "
                         f"Slowest reply {res['slowest_s']} s.")

    def _check_clock(self, res):
        now = time.strftime("%Y-%m-%d %H:%M:%S")
        r, s1 = self._ask("SET " + now, lambda x: "TIME_SET" in x)
        if r != "OK:TIME_SET":
            raise RuntimeError("SET answered " + str(r))
        r2, s2 = self._ask("GET_TIME", lambda x: x.startswith("TIME:") or x.startswith("ERROR"))
        if r2 is None or r2.startswith("ERROR"):
            raise RuntimeError("GET_TIME answered " + str(r2))
        r3, s3 = self._ask("BOTTLE:STATUS", lambda x: x.startswith("BOTTLE:") or x.startswith("ERROR"))
        if r3 is None or not r3.startswith("BOTTLE:"):
            raise RuntimeError("BOTTLE:STATUS answered " + str(r3))
        res["slowest_s"] = round(max(s1, s2, s3), 2)
        res["detail"] = f"Clock set to {now}; board reads {r2}."
        res["lines"] = [r, r2, r3]

    def _run(self, names):
        if self.transport == "ble":
            self.state["running"] = "bluetooth"
            for n in names:
                self.state["results"][n]["detail"] = "Connecting over Bluetooth…"
            try:
                name, address = self.ble_name, None
                if not name:
                    # Connect to the board on this USB cable, not just any FROST device in range.
                    self.transport = "usb"
                    try:
                        r, _ = self._ask("DEVICE:GET", lambda x: x.startswith("DEVICE:") or x.startswith("ERROR"))
                    finally:
                        self.transport = "ble"
                    m = re.match(r"DEVICE:name=(.*),mac=([0-9A-Fa-f:]{17})$", r or "")
                    if not m:
                        raise RuntimeError("Could not read the board's Bluetooth name over USB (DEVICE:GET answered "
                                           + str(r) + "); type its BLE name")
                    name, address = m.group(1), m.group(2)
                if self.ble.connected() and self.ble.state.get("name") != name and \
                        (self.ble.state.get("address") or "").lower() != (address or "").lower():
                    self.ble.disconnect()
                if not self.ble.connected():
                    self.ble.connect(name=name, address=address)
                self.state["ble"] = dict(self.ble.state)
            except Exception as exc:  # noqa: BLE001
                self.state["ble"] = dict(self.ble.state)
                for n in names:
                    self.state["results"][n].update(status="fail", detail=str(exc), at=time.time())
                self.state["running"] = None
                return
        for n in names:
            res = self.state["results"][n]
            res["status"] = "running"
            self.state["running"] = n
            self.trouble = []
            try:
                getattr(self, "_check_" + n)(res)
                problems = []
                if self.trouble:
                    problems.append("board log shows: " + self.trouble[0])
                if res["slowest_s"] is not None and res["slowest_s"] > SLOW_S:
                    problems.append(f"a reply took {res['slowest_s']} s (limit {SLOW_S} s)")
                if problems:
                    res["status"] = "fail"
                    res["detail"] = (res["detail"] + " FAIL: " + "; ".join(problems)).strip()
                else:
                    res["status"] = "pass"
            except Exception as exc:   # noqa: BLE001
                res["status"] = "fail"
                res["detail"] = str(exc) + (("; board log shows: " + self.trouble[0]) if self.trouble else "")
            res["at"] = time.time()
            res["transport"] = self.transport
        if self.transport == "ble":
            self.ble.disconnect()   # free the board for the phone app again
            self.state["ble"] = dict(self.ble.state)
        self.state["running"] = None
