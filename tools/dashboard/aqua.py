"""FROST Aqua board link for the Console: a second serial monitor that runs next to the Aura one.

The Aqua (ESP32-C3) talks newline-terminated JSON at 115200 on its USB serial port, the same
documents it exchanges with the FROST Active app over BLE (frost-aqua-reminders/1, frost-aqua-status/1).
This module owns one COM port, keeps the last lines for the Aqua page (web/aqua.html) and writes
the lines the page sends. The Aura Board in server.py never opens the port this module holds, and
this module never opens the Aura port, so both boards run side by side.

Port choice, in order: --aqua-port, the port saved from the page (out/aqua_port.txt), else
"Find Aqua" probes the ESP32 USB ports that Aura does not hold for a frost-aqua-status reply.
"""
import collections
import json
import os
import re
import subprocess
import threading
import time

try:
    import serial
    from serial.tools import list_ports
except ImportError:  # the page says so
    serial = None
    list_ports = None

ESP_VIDS = {0x1A86: "WCH CH34x", 0x10C4: "Silicon Labs CP210x", 0x0403: "FTDI", 0x303A: "Espressif USB"}
STATUS_SCHEMA = "frost-aqua-status/"
ANSI = re.compile(r"\x1b\[[0-9;]*m")


class Aqua:
    def __init__(self, out_dir, fw_root, forced_port=None, aura_port=lambda: None):
        self.out_dir = out_dir
        self.fw_root = fw_root              # folder that holds the Aqua firmware projects
        self.aura_port = aura_port          # callable: the port the Aura monitor holds or wants
        self.lock = threading.Lock()
        self.lines = collections.deque(maxlen=3000)
        self.seq = 0
        self.ser = None
        self.want = False                   # the page asked to be connected
        self.port = forced_port or self._read("aqua_port.txt")
        self.forced = bool(forced_port)
        self.info = {"error": None, "opened_at": None, "last_line_at": None, "last_status": None,
                     "last_status_at": None, "fw": None}
        self.flash = {"phase": "idle", "message": "", "log": [], "started_at": None, "rc": None}
        if forced_port:
            self.want = True
        threading.Thread(target=self._loop, daemon=True).start()

    # ------------------------------------------------------------------ small files in out/
    def _read(self, name):
        try:
            with open(os.path.join(self.out_dir, name), encoding="utf-8") as fh:
                return fh.read().strip() or None
        except OSError:
            return None

    def _write(self, name, text):
        try:
            os.makedirs(self.out_dir, exist_ok=True)
            with open(os.path.join(self.out_dir, name), "w", encoding="utf-8") as fh:
                fh.write(text or "")
        except OSError:
            pass

    # ------------------------------------------------------------------ ports
    def ports(self):
        if not list_ports:
            return []
        aura = self.aura_port()
        out = []
        for p in list_ports.comports():
            if p.vid in ESP_VIDS or p.device == self.port:
                out.append({"device": p.device, "chip": ESP_VIDS.get(p.vid, "USB serial"),
                            "description": p.description, "aura": p.device == aura})
        return out

    def held_port(self):
        """The port this module holds or is about to open (the Aura monitor must skip it)."""
        return self.port if (self.want or self.ser) else None

    def connect(self, port=None):
        port = (port or "").strip() or self.port
        if not port:
            found = self.find()
            if not found:
                raise RuntimeError("No Aqua found. Plug it in, or pick its COM port from the list")
            port = found
        if port == self.aura_port():
            raise RuntimeError(f"{port} is the Aura board's port. Pick the Aqua's port")
        with self.lock:
            if self.ser and self.port != port:
                self._close()
            self.port, self.want = port, True
            self.info["error"] = None
        self._write("aqua_port.txt", port)
        self._add("sys", f"connecting to {port}")
        return f"Connecting to the Aqua on {port}"

    def disconnect(self):
        with self.lock:
            self.want = False
            self._close()
        self._add("sys", "released the port")
        return "Aqua port released"

    def find(self):
        """Probe ESP32 USB ports that Aura does not use: the one that answers get_status is the Aqua."""
        if not serial:
            raise RuntimeError("Install pyserial (pip install pyserial)")
        aura = self.aura_port()
        for p in self.ports():
            dev = p["device"]
            if dev == aura or (self.ser and dev == self.port):
                continue
            try:
                s = serial.Serial()
                s.port, s.baudrate, s.timeout = dev, 115200, 0.2
                s.dtr = False
                s.rts = False
                s.open()
            except Exception:
                continue
            try:
                buf, end = b"", time.time() + 2.5
                s.write(b'{"cmd":"get_status"}\n')
                while time.time() < end:
                    buf += s.read(2048)
                    if STATUS_SCHEMA.encode() in buf or b"FROST Aqua" in buf:
                        self._add("sys", f"found the Aqua on {dev}")
                        return dev
            finally:
                s.close()
        return None

    def _close(self):
        if self.ser:
            try:
                self.ser.close()
            except Exception:
                pass
        self.ser = None
        self.info["opened_at"] = None

    # ------------------------------------------------------------------ lines
    def _add(self, kind, text):
        with self.lock:
            self.seq += 1
            self.lines.append({"n": self.seq, "t": time.time(), "k": kind, "line": text})

    def send_line(self, text):
        text = (text or "").replace("\r", " ").replace("\n", " ").strip()
        if not text:
            raise RuntimeError("Nothing to send")
        with self.lock:
            if not self.ser:
                raise RuntimeError("The Aqua is not connected. Connect it on the Aqua Board tab")
            self.ser.write((text + "\n").encode("utf-8"))
            self.ser.flush()
        self._add("tx", text)
        return "sent"

    def reset(self):
        with self.lock:
            if not self.ser:
                raise RuntimeError("The Aqua is not connected")
            self.ser.dtr = False
            self.ser.rts = True
            time.sleep(0.1)
            self.ser.rts = False
        self._add("sys", "reset pulse sent (EN through RTS)")
        return "Reset sent. Boards on native USB without an auto-reset circuit ignore it: press RESET"

    def _parse(self, line):
        j = line.find("{")
        if j < 0:
            return
        try:
            d = json.loads(line[j:])
        except ValueError:
            return
        if isinstance(d, dict) and str(d.get("schema", "")).startswith(STATUS_SCHEMA):
            self.info["last_status"] = d
            self.info["last_status_at"] = time.time()
            self.info["fw"] = d.get("fw")

    def _loop(self):
        buf = b""
        while True:
            if not serial or not self.want or not self.port:
                time.sleep(0.4)
                continue
            if not self.ser:
                if self.port == self.aura_port():
                    self.info["error"] = f"{self.port} is held by the Aura monitor"
                    time.sleep(1)
                    continue
                try:
                    s = serial.Serial()
                    s.port, s.baudrate, s.timeout = self.port, 115200, 0.2
                    try:
                        s.dtr = False
                        s.rts = False
                    except (OSError, ValueError):
                        pass
                    s.open()
                    with self.lock:
                        self.ser = s
                        self.info.update(opened_at=time.time(), error=None)
                    self._add("sys", f"port {self.port} open")
                    buf = b""
                except Exception as exc:
                    self.info["error"] = str(exc)
                    time.sleep(2)
                    continue
            try:
                chunk = self.ser.read(4096)
            except Exception as exc:
                with self.lock:
                    self.info["error"] = str(exc)
                    self._close()
                self._add("err", f"port lost: {exc}")
                time.sleep(1)
                continue
            if not chunk:
                continue
            buf += chunk
            *done, buf = buf.split(b"\n")
            for raw in done:
                line = ANSI.sub("", raw.decode("utf-8", "replace")).rstrip("\r")
                if not line.strip():
                    continue
                self.info["last_line_at"] = time.time()
                self._add("rx", line)
                self._parse(line)
            if len(buf) > 65536:
                buf = b""

    # ------------------------------------------------------------------ status for /api/live and the page
    def status(self, brief=True):
        now = time.time()
        attached = self.ser is not None
        info = dict(self.info)
        if not serial:
            st, detail = "unknown", "Install pyserial"
        elif not self.want:
            st, detail = "idle", (f"Not connected (last port {self.port})" if self.port else "Not connected")
        elif not attached:
            err = info.get("error") or "opening the port"
            busy = any(w in err.lower() for w in ("denied", "busy", "permission"))
            st, detail = ("busy" if busy else "error"), ("Port in use by another program" if busy else err)
        elif info.get("last_status_at") and now - info["last_status_at"] < 12:
            st, detail = "running", f"fw {info.get('fw') or '?'} on {self.port}"
        elif info.get("last_line_at") and now - info["last_line_at"] < 15:
            st, detail = "connected", f"{self.port}: log only, no status reply yet"
        else:
            st, detail = "silent", f"{self.port} open, no output in the last 15 s"
        out = {"status": st, "detail": detail, "port": self.port, "want": self.want, "attached": attached,
               "fw": info.get("fw"), "flash": {k: v for k, v in self.flash.items() if k != "log"}}
        if not brief:
            out.update(ports=self.ports(), aura_port=self.aura_port(), error=info.get("error"),
                       last_status=info.get("last_status"), fw_dirs=self.fw_dirs(),
                       fw_dir=self._read("aqua_fw_dir.txt") or (self.fw_dirs()[0]["path"] if self.fw_dirs() else None),
                       flash_log=list(self.flash["log"])[-200:])
        return out

    def since(self, n):
        with self.lock:
            lines = [x for x in self.lines if x["n"] > n]
            return {"seq": self.seq, "lines": lines[-800:]}

    # ------------------------------------------------------------------ firmware build and flash
    def fw_dirs(self):
        """Aqua firmware projects next to the Aura checkout: PlatformIO or ESP-IDF."""
        out = []
        try:
            names = sorted(os.listdir(self.fw_root))
        except OSError:
            names = []
        for name in names:
            path = os.path.join(self.fw_root, name)
            if "aqua" not in name.lower() or not os.path.isdir(path):
                continue
            if os.path.exists(os.path.join(path, "platformio.ini")):
                out.append({"path": path, "name": name, "kind": "platformio"})
            elif os.path.exists(os.path.join(path, "CMakeLists.txt")):
                out.append({"path": path, "name": name, "kind": "esp-idf"})
        saved = self._read("aqua_fw_dir.txt")
        if saved and not any(x["path"] == saved for x in out) and os.path.isdir(saved):
            kind = "platformio" if os.path.exists(os.path.join(saved, "platformio.ini")) else "esp-idf"
            out.insert(0, {"path": saved, "name": os.path.basename(saved), "kind": kind})
        return out

    def flash_start(self, fw_dir, do_flash=True):
        if self.flash["phase"] in ("building", "flashing"):
            raise RuntimeError("A build is already running")
        fw_dir = (fw_dir or "").strip()
        if not fw_dir or not os.path.isdir(fw_dir):
            raise RuntimeError("Pick the Aqua firmware folder")
        if do_flash and not self.port:
            raise RuntimeError("Pick the Aqua's COM port first")
        if do_flash and self.port == self.aura_port():
            raise RuntimeError(f"{self.port} is the Aura board's port")
        self._write("aqua_fw_dir.txt", fw_dir)
        kind = "platformio" if os.path.exists(os.path.join(fw_dir, "platformio.ini")) else "esp-idf"
        self.flash.update(phase="building", message=f"Building {os.path.basename(fw_dir)} ({kind})…",
                          log=collections.deque(maxlen=600), started_at=time.time(), rc=None)
        threading.Thread(target=self._flash_run, args=(fw_dir, kind, do_flash), daemon=True).start()
        return self.flash["message"]

    def _flash_cmd(self, fw_dir, kind, port):
        if kind == "platformio":
            cmd = ["python", "-m", "platformio", "run", "-d", fw_dir]
            if port:
                cmd += ["-t", "upload", "--upload-port", port]
            return cmd
        # ESP-IDF: same environment as tools/dashboard/build_flash.ps1 (idf.py refuses Git Bash's MSYSTEM)
        idf = f"idf.py -C '{fw_dir}'" + (f" -p {port} flash" if port else " build")
        ps = ("Remove-Item Env:MSYSTEM -ErrorAction SilentlyContinue; "
              ". C:\\Espressif\\tools\\Microsoft.v6.0.2.PowerShell_profile.ps1 *> $null; " + idf)
        return ["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", ps]

    def _run(self, cmd):
        env = dict(os.environ)
        env.pop("MSYSTEM", None)
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env,
                             text=True, encoding="utf-8", errors="replace",
                             creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        for line in p.stdout:
            self.flash["log"].append(line.rstrip())
        return p.wait()

    def _flash_run(self, fw_dir, kind, do_flash):
        reattach = False
        try:
            rc = self._run(self._flash_cmd(fw_dir, kind, None))
            if rc != 0:
                self.flash.update(phase="failed", rc=rc, message="Build failed. See the log")
                return
            if not do_flash:
                self.flash.update(phase="done", rc=0, message="Built")
                return
            reattach = self.want
            with self.lock:  # release the port while writing
                self.want = False
                self._close()
            self.flash.update(phase="flashing", message=f"Writing to the Aqua on {self.port}…")
            rc = 1
            for attempt in range(3):
                rc = self._run(self._flash_cmd(fw_dir, kind, self.port))
                if rc == 0:
                    break
                self.flash["log"].append(f"flash attempt {attempt + 1} failed, retrying in 4 s")
                time.sleep(4)
            self.flash.update(phase="done" if rc == 0 else "failed", rc=rc,
                              message="Flashed" if rc == 0 else f"Flashing {self.port} failed. See the log")
        except Exception as exc:
            self.flash.update(phase="failed", message=str(exc))
        finally:
            if reattach:
                time.sleep(1.5)
                with self.lock:
                    self.want = True
