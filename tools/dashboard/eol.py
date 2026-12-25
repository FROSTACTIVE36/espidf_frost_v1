"""End-of-line (EOL) production test station for FROST Aura.

The console's "EOL test" page drives one board at a time over the USB serial
console with the firmware's `FROST EOL ...` commands (main/factory_eol.cpp)
and the existing `FROST BLE DEVICE:*` commands for the device name.

Records (kept out of git, under tools/dashboard/out/eol/):
  devices.csv        one row per finished test: name, MACs, firmware, result ...
  reports/*.json     the full per-device report of every run
  station.json       name prefix and the next serial number
"""

import csv
import datetime
import json
import os
import re
import threading
import time

NAME_RX = re.compile(r"[A-Za-z0-9][A-Za-z0-9 _\-]{0,22}[A-Za-z0-9]")
MAC_RX = re.compile(r"(?:[0-9A-F]{2}:){5}[0-9A-F]{2}")
CSV_FIELDS = ["time", "name", "bt_mac", "wifi_mac", "result", "failed", "firmware", "elf",
              "scale_gpu", "operator", "station", "report"]

# Commands the page may send through eol_cmd, and the reply each one waits for.
COMMANDS = {
    "HEALTH": ("HEALTH", 1),
    "AUDIO": ("AUDIO", 1),
    "IR": ("IR", 1),
    "RTC": ("RTC", 1),
    "SCALE RAW": ("SCALE RAW", 1),
    "SCALE TARE": ("SCALE TARE", 1),
    "SCALE READ": ("SCALE READ", 1),
    "DISPLAY OFF": ("DISPLAY OFF", 1),
    "RESULT CLEAR": ("RESULT", 1),
}


def _kv(text):
    """'a=1 b=x y' -> {'a': '1', 'b': 'x y'} (a value runs until the next key=)."""
    out = {}
    parts = re.split(r"\s(?=[a-z_]+=)", " " + text)
    for p in parts:
        if "=" in p:
            k, v = p.strip().split("=", 1)
            out[k] = v.strip()
    return out


class Eol:
    def __init__(self, board, out_dir):
        self.board = board
        self.dir = os.path.join(out_dir, "eol")
        self.reports = os.path.join(self.dir, "reports")
        os.makedirs(self.reports, exist_ok=True)
        self.csv_path = os.path.join(self.dir, "devices.csv")
        self.station_path = os.path.join(self.dir, "station.json")
        self.cond = threading.Condition()
        self.inbox = []          # replies since the last command
        self.busy = threading.Lock()

    # -- serial ---------------------------------------------------------------
    def on_line(self, line):
        """Called by the board reader for every FROST_EOL / FROST_BLE / demo line."""
        if "FROST_EOL: " in line:
            msg = line.rsplit("FROST_EOL: ", 1)[1].strip()
        elif "FROST_BLE: " in line and "Status:" not in line:
            msg = "BLE " + line.split("FROST_BLE: ", 1)[1].strip()
        elif "Demo request ignored" in line:
            msg = "ERR DISPLAY blocked: " + line.split("Demo request ignored", 1)[1].strip(" :")
        else:
            return
        with self.cond:
            self.inbox.append(msg)
            self.cond.notify_all()

    def _ask(self, line, want, count=1, timeout=8.0):
        """Send one console line, return the `count` replies starting with `want` (or an ERR)."""
        if not self.board.ser:
            raise ValueError("Attach the serial monitor first (Board tab)")
        with self.busy:
            with self.cond:
                self.inbox.clear()
            self.board.send_line(line)
            got = []
            end = time.time() + timeout
            with self.cond:
                while len(got) < count:
                    for msg in self.inbox:
                        if msg.startswith(want) or msg.startswith("ERR"):
                            got.append(msg)
                            if msg.startswith("ERR"):
                                return got
                    self.inbox.clear()
                    if len(got) >= count:
                        break
                    left = end - time.time()
                    if left <= 0:
                        raise TimeoutError(f"No reply to '{line}' in {timeout:.0f} s. Is the EOL firmware on the board?")
                    self.cond.wait(left)
            return got

    # -- station settings & records -------------------------------------------
    def station(self):
        try:
            with open(self.station_path, encoding="utf-8") as fh:
                st = json.load(fh)
        except (OSError, ValueError):
            st = {}
        st.setdefault("prefix", "FROST-AURA")
        st.setdefault("digits", 4)
        st.setdefault("station", os.environ.get("COMPUTERNAME", "station"))
        st.setdefault("known_weight_g", 500)
        st.setdefault("check_weight_g", 1000)   # second weight for the linearity check, 0 = skip
        st.setdefault("tolerance_pct", 2.0)
        st.setdefault("max_noise_g", 5.0)
        return st

    def save_station(self, body):
        st = self.station()
        prefix = (body.get("prefix") or st["prefix"]).strip()
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_\-]{0,15}", prefix):
            raise ValueError("Name prefix: 1-16 letters, digits, - or _")
        st["prefix"] = prefix
        for key, lo, hi in (("known_weight_g", 10, 5000), ("check_weight_g", 0, 5000), ("tolerance_pct", 0.2, 20),
                            ("max_noise_g", 0.5, 50)):
            if body.get(key) not in (None, ""):
                v = float(body[key])
                if key == "check_weight_g" and v == 0:
                    st[key] = 0
                    continue
                if not lo <= v <= hi or (key == "check_weight_g" and v < 10):
                    raise ValueError(f"{key} must be {lo}-{hi}")
                st[key] = v
        if body.get("operator") is not None:
            st["operator"] = str(body["operator"])[:40]
        with open(self.station_path, "w", encoding="utf-8") as fh:
            json.dump(st, fh, indent=2)
        return st

    def records(self):
        if not os.path.exists(self.csv_path):
            return []
        with open(self.csv_path, newline="", encoding="utf-8") as fh:
            return list(csv.DictReader(fh))

    def _latest_by_mac(self):
        latest = {}
        for r in self.records():
            latest[r["bt_mac"]] = r
        return latest

    def next_name(self, bt_mac=None):
        """Same MAC keeps its name on a re-test; otherwise prefix + next free number."""
        latest = self._latest_by_mac()
        if bt_mac and bt_mac in latest and latest[bt_mac].get("name"):
            return latest[bt_mac]["name"], True
        st = self.station()
        rx = re.compile(re.escape(st["prefix"]) + r"-(\d+)$")
        used = [int(m.group(1)) for r in self.records() if (m := rx.match(r.get("name", "")))]
        n = max(used, default=0) + 1
        return f"{st['prefix']}-{n:0{int(st['digits'])}d}", False

    # -- steps ----------------------------------------------------------------
    def info(self):
        lines = self._ask("FROST EOL INFO", "INFO", count=3)
        if lines and lines[-1].startswith("ERR"):
            raise ValueError(lines[-1])
        data = {}
        for ln in lines:
            data.update(_kv(ln[len("INFO"):]))
        name, known = self.next_name(data.get("bt_mac"))
        latest = self._latest_by_mac().get(data.get("bt_mac"))
        return {"ok": True, "device": data, "suggested_name": name, "seen_before": known,
                "last_record": latest, "output": f"Board {data.get('bt_mac')} named {data.get('name')}"}

    def set_name(self, name, bt_mac):
        name = (name or "").strip()
        if not NAME_RX.fullmatch(name):
            raise ValueError("Name: 2-24 letters, digits, space, - or _")
        for r in self.records():
            if r.get("name") == name and r.get("bt_mac") != bt_mac:
                raise ValueError(f"{name} already belongs to {r['bt_mac']} (tested {r['time']})")
        got = self._ask(f"FROST BLE DEVICE:NAME:SET:{name}", "BLE ", timeout=5)
        if not got or "OK:DEVICE_NAME_SET" not in got[-1]:
            raise ValueError(f"Board refused the name: {got[-1] if got else 'no reply'}")
        check = self._ask("FROST BLE DEVICE:GET", "BLE DEVICE:", timeout=5)
        dev = _kv(check[-1].split("DEVICE:", 1)[1].replace(",", " ")) if check else {}
        if dev.get("name") != name:
            raise ValueError(f"Read back '{dev.get('name')}', expected '{name}'")
        return {"ok": True, "name": name, "bt_mac": dev.get("mac"),
                "output": f"Saved {name} in the board's NVS and read it back"}

    def cmd(self, command):
        command = (command or "").strip().upper()
        if command.startswith("DISPLAY ") and command != "DISPLAY OFF":
            n = command.split()[1]
            if not n.isdigit() or int(n) > 5:
                raise ValueError("DISPLAY 0-5")
            got = self._ask(f"FROST EOL DISPLAY {n}", f"DISPLAY {n} shown", timeout=4)
        elif command.startswith("SCALE CAL ") or command.startswith("SCALE CHECK "):
            verb, grams = command.split()[1], float(command.split()[2])
            got = self._ask(f"FROST EOL SCALE {verb} {grams:.1f}", f"SCALE {verb}", timeout=10)
        elif command in COMMANDS:
            want, count = COMMANDS[command]
            got = self._ask(f"FROST EOL {command}", want, count=count,
                            timeout=10 if command.startswith("SCALE") else 5)
        else:
            raise ValueError(f"Unknown EOL command {command}")
        reply = got[-1] if got else ""
        ok = not reply.startswith("ERR")
        return {"ok": ok, "reply": reply, "data": _kv(reply), "output": reply}

    def finish(self, body):
        dev = body.get("device") or {}
        bt_mac = dev.get("bt_mac", "")
        if not MAC_RX.fullmatch(bt_mac):
            raise ValueError("Read the board first (step 1)")
        name = body.get("name") or dev.get("name") or ""
        steps = body.get("steps") or {}
        failed = [k for k, v in steps.items() if (v or {}).get("status") != "pass"]
        result = "PASS" if steps and not failed else "FAIL"
        st = self.station()
        now = datetime.datetime.now()
        stamp = now.strftime("%Y%m%d-%H%M%S")
        safe = re.sub(r"[^A-Za-z0-9_\-]", "_", name) or "unnamed"
        report_name = f"{safe}_{bt_mac.replace(':', '')}_{stamp}.json"
        report = {"result": result, "failed": failed, "time": now.isoformat(timespec="seconds"), "name": name,
                  "device": dev, "steps": steps, "operator": body.get("operator") or st.get("operator", ""),
                  "station": st["station"], "limits": {k: st.get(k) for k in ("known_weight_g", "check_weight_g", "tolerance_pct", "max_noise_g")},
                  "notes": body.get("notes", "")}
        # Stamp the board first, so a board that drops off mid-way is not recorded as finished.
        note = f"{result} {now.strftime('%Y-%m-%d %H:%M')} {name}" + (f" failed:{','.join(failed)}" if failed else "")
        board_ack = None
        try:
            board_ack = self._ask(f"FROST EOL RESULT {note[:110]}", "RESULT", timeout=5)[-1]
        except Exception as exc:  # still keep the PC record
            board_ack = f"ERR {exc}"
        report["board_ack"] = board_ack
        with open(os.path.join(self.reports, report_name), "w", encoding="utf-8") as fh:
            json.dump(report, fh, indent=2)
        new = not os.path.exists(self.csv_path)
        with open(self.csv_path, "a", newline="", encoding="utf-8") as fh:
            w = csv.DictWriter(fh, fieldnames=CSV_FIELDS)
            if new:
                w.writeheader()
            w.writerow({"time": report["time"], "name": name, "bt_mac": bt_mac, "wifi_mac": dev.get("wifi_mac", ""),
                        "result": result, "failed": " ".join(failed), "firmware": dev.get("fw", ""), "elf": dev.get("elf", ""),
                        "scale_gpu": (steps.get("scale") or {}).get("gpu", dev.get("scale_gpu", "")),
                        "operator": report["operator"], "station": st["station"], "report": report_name})
        return {"ok": True, "result": result, "failed": failed, "report": report_name, "board_ack": board_ack,
                "output": f"{name}: {result}" + (f" ({', '.join(failed)})" if failed else "") + f". Saved {report_name}"}

    def status(self):
        rows = self.records()
        name, _ = self.next_name()
        return {"station": self.station(), "next_name": name, "records": rows[-200:], "count": len(rows),
                "passed": sum(r.get("result") == "PASS" for r in rows),
                "attached": self.board.ser is not None, "port": self.board.port,
                "folder": self.dir}

    def report(self, name):
        if not re.fullmatch(r"[A-Za-z0-9_\-]+\.json", name or ""):
            raise ValueError("bad report name")
        with open(os.path.join(self.reports, name), encoding="utf-8") as fh:
            return json.load(fh)
