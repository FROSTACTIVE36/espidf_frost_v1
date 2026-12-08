"""Memory & CPU monitor: parses the firmware's FROST_SYS report blocks.

Firmware side: main/sys_monitor.cpp. The Console page (web/sysmon.html) asks for
reports with `FROST SYS ON <s>` and renews that every ~10 s; the board stops by
itself 30 s after the last ON, so closing the page stops the traffic.

A report is BEGIN / MEM* / CPU / TASK* / APP / END. Only complete reports are
published; the last ~10 minutes are kept for the charts.
"""

import collections
import re
import threading
import time

KV = re.compile(r"(\w+)=(\S+)")
TAG = re.compile(r"FROST_SYS: (\w+)\s*(.*)$")

# Warning thresholds (the page shows them too, so keep them in one place).
LIMITS = {
    "internal_free_warn": 40 * 1024,     # internal RAM free below this: warning
    "internal_free_crit": 16 * 1024,     # ...below this: critical (Wi-Fi/BLE/malloc start failing)
    "dma_free_warn": 24 * 1024,
    "dma_free_crit": 8 * 1024,
    "psram_free_warn": 512 * 1024,
    "psram_free_crit": 128 * 1024,
    "frag_warn": 0.50,                   # largest free block / free below this: fragmented
    "frag_crit": 0.25,
    "stack_warn": 768,                   # bytes of stack never used
    "stack_crit": 256,
    "cpu_warn": 85.0,                    # per core, %
    "cpu_crit": 97.0,
    "task_cpu_warn": 60.0,               # one task, % of a core
    "sys_stack_crit": 200,               # ESP-IDF system tasks run on small stacks by design: only flag real danger
}
# ESP-IDF's own tasks (fixed small stacks, sized by Espressif): warn only below sys_stack_crit.
SYSTEM_TASKS = ("IDLE", "ipc", "Tmr", "esp_timer", "sys_evt")


def is_system_task(name):
    return str(name).startswith(SYSTEM_TASKS)


def _num(v):
    try:
        return float(v) if "." in v else int(v)
    except ValueError:
        return v


class SysMon:
    def __init__(self, board):
        self.board = board
        self.lock = threading.Lock()
        self.cur = None
        self.last = None
        self.history = collections.deque(maxlen=300)   # ~10 min at 2 s
        self.task_hist = {}                             # name -> deque of (t, cpu, stack_free)
        self.min_stack = {}                             # name -> lowest stack_free seen by the console
        self.on_at = 0.0
        self.period = 2
        self.board_msg = None

    # --- serial side -----------------------------------------------------
    def on_line(self, line):
        m = TAG.search(line)
        if not m:
            return
        kind, rest = m.group(1), m.group(2)
        kv = {k: _num(v) for k, v in KV.findall(rest)}
        now = time.time()
        with self.lock:
            if kind == "BEGIN":
                self.cur = {"seq": kv.get("seq"), "up_ms": kv.get("up_ms"), "period_ms": kv.get("period_ms"),
                            "mem": {}, "cpu": None, "tasks": [], "app": None, "t": now}
            elif kind in ("ON", "OFF", "ERR"):
                self.board_msg = {"text": f"{kind} {rest}".strip(), "at": now}
            elif self.cur is None:
                return
            elif kind == "MEM":
                self.cur["mem"][kv.get("name", "?")] = kv
            elif kind == "CPU":
                self.cur["cpu"] = kv
            elif kind == "TASK":
                self.cur["tasks"].append(kv)
            elif kind == "APP":
                self.cur["app"] = kv
            elif kind == "END":
                rep = self.cur
                self.cur = None
                if rep.get("seq") != kv.get("seq"):
                    return
                self._publish(rep, now)

    def _publish(self, rep, now):
        self.last = rep
        mem = rep["mem"]
        cpu = rep.get("cpu") or {}
        self.history.append({
            "t": now,
            "internal": mem.get("internal", {}).get("free"),
            "psram": mem.get("psram", {}).get("free"),
            "dma": mem.get("dma", {}).get("free"),
            "core0": cpu.get("core0"), "core1": cpu.get("core1"),
        })
        for t in rep["tasks"]:
            name = str(t.get("name"))
            d = self.task_hist.setdefault(name, collections.deque(maxlen=150))
            d.append((now, t.get("cpu"), t.get("stack_free")))
            sf = t.get("stack_free")
            if isinstance(sf, int):
                self.min_stack[name] = min(sf, self.min_stack.get(name, sf))

    # --- console side ----------------------------------------------------
    def start(self, period=2):
        self.period = max(1, min(10, int(period or 2)))
        self.board.send_line(f"FROST SYS ON {self.period}")
        self.on_at = time.time()
        return f"Asked the board for a report every {self.period} s"

    def stop(self):
        self.board.send_line("FROST SYS OFF")
        self.on_at = 0.0
        return "Stopped memory reports"

    def warnings(self, rep):
        out = []
        if not rep:
            return out
        L = LIMITS

        def add(level, what, text):
            out.append({"level": level, "what": what, "text": text})

        for name, wl, cl in (("internal", "internal_free_warn", "internal_free_crit"),
                             ("dma", "dma_free_warn", "dma_free_crit"),
                             ("psram", "psram_free_warn", "psram_free_crit")):
            m = rep["mem"].get(name)
            if not m or not m.get("total"):
                continue
            free, mn, big = m.get("free", 0), m.get("min", 0), m.get("big", 0)
            if free < L[cl]:
                add("crit", name, f"{name} RAM nearly gone: {free/1024:.1f} KB free")
            elif free < L[wl]:
                add("warn", name, f"{name} RAM low: {free/1024:.1f} KB free")
            if mn < L[cl]:
                add("crit", name, f"{name} RAM dropped to {mn/1024:.1f} KB free at some point since boot")
            elif mn < L[wl]:
                add("warn", name, f"{name} RAM dipped to {mn/1024:.1f} KB free since boot")
            if free > 0:
                ratio = big / free
                if ratio < L["frag_crit"]:
                    add("crit", name, f"{name} heap badly fragmented: biggest block {big/1024:.1f} KB of {free/1024:.1f} KB free")
                elif ratio < L["frag_warn"]:
                    add("warn", name, f"{name} heap fragmented: biggest block {big/1024:.1f} KB of {free/1024:.1f} KB free")
        for t in rep["tasks"]:
            sf = t.get("stack_free")
            if not isinstance(sf, int):
                continue
            if is_system_task(t.get("name")):
                if sf < L["sys_stack_crit"]:
                    add("crit", "stack", f"System task {t.get('name')} is close to stack overflow: {sf} B never used")
            elif sf < L["stack_crit"]:
                add("crit", "stack", f"Task {t.get('name')} is close to stack overflow: {sf} B never used")
            elif sf < L["stack_warn"]:
                add("warn", "stack", f"Task {t.get('name')} stack is tight: {sf} B never used")
            c = t.get("cpu")
            if isinstance(c, (int, float)) and c >= L["task_cpu_warn"] and not str(t.get("name", "")).startswith("IDLE"):
                add("warn", "cpu", f"Task {t.get('name')} uses {c:.0f}% of a core")
        cpu = rep.get("cpu") or {}
        for core in ("core0", "core1"):
            v = cpu.get(core)
            if not isinstance(v, (int, float)) or v < 0:
                continue
            if v >= L["cpu_crit"]:
                add("crit", "cpu", f"CPU {core[-1]} saturated: {v:.0f}% busy")
            elif v >= L["cpu_warn"]:
                add("warn", "cpu", f"CPU {core[-1]} busy: {v:.0f}% busy")
        return out

    def status(self):
        with self.lock:
            rep = self.last
            hist = list(self.history)
            th = {k: list(v)[-60:] for k, v in self.task_hist.items()}
            mins = dict(self.min_stack)
            msg = self.board_msg
        now = time.time()
        return {
            "requested": bool(self.on_at) and now - self.on_at < 30,
            "period": self.period,
            "report": rep,
            "age": (now - rep["t"]) if rep else None,
            "history": hist,
            "task_history": th,
            "min_stack_seen": mins,
            "warnings": self.warnings(rep),
            "limits": LIMITS,
            "board_msg": msg,
            "build_bin": (self.board.ota.status().get("build") or {}) if hasattr(self.board, "ota") else {},
            "now": now,
        }
