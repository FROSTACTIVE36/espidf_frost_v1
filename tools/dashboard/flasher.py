"""Build & flash the latest code over USB from the Console (Board tab).

"Latest code" = this checkout's working copy, bench edits included (nothing is
checked out, pulled or discarded). Runs tools/dashboard/build_flash.ps1, which
sources ESP-IDF 6.0.2 and runs `idf.py -p <port> build flash`.

The serial monitor is released for the flash and attached again afterwards.
"""

import collections
import os
import subprocess
import threading
import time


class Flasher:
    def __init__(self, board, root, here):
        self.board = board
        self.root = root
        self.script = os.path.join(here, "build_flash.ps1")
        self.lock = threading.Lock()
        self.lines = collections.deque(maxlen=400)
        self.state = {"phase": "idle", "message": "", "started_at": None, "finished_at": None,
                      "port": None, "rc": None, "flash": None, "head": None}
        self.proc = None

    def status(self):
        with self.lock:
            return {**self.state, "lines": list(self.lines)[-80:]}

    def start(self, flash=True, port=None, head=None):
        with self.lock:
            if self.state["phase"] in ("building", "flashing"):
                raise RuntimeError("A build is already running")
            if self.board.ota.status().get("phase") not in (None, "idle", "done", "error", "cancelled"):
                raise RuntimeError("A Wi-Fi update is running; wait for it to finish")
            port = port or self.board.port or (self.board.ports() or [{}])[0].get("device")
            if flash and not port:
                raise RuntimeError("No board found on USB")
            self.lines.clear()
            self.state.update(phase="building", message="Building the latest code…", started_at=time.time(),
                              finished_at=None, port=port if flash else None, rc=None, flash=bool(flash), head=head)
        threading.Thread(target=self._run, args=(bool(flash), port), daemon=True).start()
        return f"Building{' and flashing ' + port if flash else ''}. This takes a few minutes."

    def _log(self, line):
        with self.lock:
            self.lines.append({"t": time.time(), "line": line})

    def _script(self, port=None):
        cmd = ["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", self.script, "-Repo", self.root]
        if port:
            cmd += ["-Port", port]
        p = subprocess.Popen(cmd, cwd=self.root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             text=True, encoding="utf-8", errors="replace",
                             creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        self.proc = p
        for raw in p.stdout:
            line = raw.rstrip()
            if line:
                self._log(line)
        return p.wait()

    def _run(self, flash, port):
        # 1) build with the monitor still attached (the board log keeps running),
        # 2) release the port, 3) flash (idf.py flash finds nothing left to build), 4) attach again.
        was_monitoring = self.board.monitor
        released = False
        rc = None
        try:
            rc = self._script()
            if rc != 0:
                with self.lock:
                    self.state["message"] = "Build failed, nothing was flashed. See the log below"
            elif flash:
                with self.lock:
                    self.state.update(phase="flashing", message=f"Writing to the board on {port}…")
                self.board.set_monitor(False)
                released = True
                time.sleep(1.0)
                rc = self._script(port)
                if rc != 0:
                    with self.lock:
                        self.state["message"] = f"Flashing {port} failed. See the log below"
        except Exception as exc:
            self._log(f"ERROR {exc}")
            rc = -1
        finally:
            self.proc = None
            if released and was_monitoring:
                self.board.set_monitor(True)
            ok = rc == 0
            with self.lock:
                msg = self.state["message"]
                self.state.update(phase="done" if ok else "error", rc=rc, finished_at=time.time(),
                                  message=("Flashed. The board restarted with the new firmware" if flash else "Build finished") if ok
                                  else (msg if "failed" in msg else f"Stopped with code {rc}. See the log below"))
