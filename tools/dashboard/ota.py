"""Firmware update over Wi-Fi, started from the FROST Console.

Flow (the board is on USB serial and on Wi-Fi at the same time):

1. The console sends ``FROST OTA RECV`` over serial.
2. The board joins its saved Wi-Fi, opens a one-shot HTTP endpoint and logs
   ``OTA:RECV_READY ip=<ip> port=<port> token=<one-time token>``.
3. The console POSTs build/<project>.bin to http://<ip>:<port>/ota?token=...
   (an outbound connection from this PC, so Windows Firewall does not block it).
4. The board verifies the image, switches to the other app slot and restarts;
   the console waits for the boot log's "App version" line.

Nothing here touches flash over USB: if the update fails, the board keeps
running the firmware it already has.
"""

import http.client
import json
import os
import re
import threading
import time

READY_RX = re.compile(r"OTA:RECV_READY ip=([\d.]+) port=(\d+) token=([0-9a-f]{32})")
STATUS_RX = re.compile(r"OTA_MANAGER: (OTA:\S+)")
WIFI_RX = re.compile(r"WIFI:credentials=(\w+),connected=(\w+),ssid=(.*)$")
CONSOLE_RX = re.compile(r"FROST_OTA: (.*)$")
COMPILED_RX = re.compile(r"Compile time:\s+(.+?)\s*$")
SHA_RX = re.compile(r"ELF file SHA256:\s+([0-9a-f]+)")

ERRORS = {
    "OTA:ERROR:NO_WIFI_CREDENTIALS": "The board has no Wi-Fi saved. Save a 2.4 GHz network below first.",
    "OTA:ERROR:WIFI": "The board tried 3 times and could not join its saved Wi-Fi. Check the router is on, the password, "
                      "and that the network is 2.4 GHz, then press Update again.",
    "OTA:ERROR:NO_IP": "The board joined Wi-Fi but got no IP address.",
    "OTA:ERROR:SERVER": "The board could not open its update endpoint.",
    "OTA:ERROR:TIMEOUT": "The board waited 3 minutes and no upload arrived.",
    "OTA:ERROR:RECEIVE": "The board rejected the upload; it keeps its current firmware.",
    "OTA:CANCELLED": "Update cancelled; the board keeps its current firmware.",
}


def find_image(root):
    """The application image idf.py build made, plus what we know about it."""
    build = os.path.join(root, "build")
    name, version = None, None
    try:
        with open(os.path.join(build, "project_description.json"), encoding="utf-8") as fh:
            desc = json.load(fh)
        name, version = desc.get("app_bin"), desc.get("project_version")
    except (OSError, ValueError):
        pass
    path = os.path.join(build, name) if name else None
    if not path or not os.path.isfile(path):
        return {"path": None, "error": "No firmware image yet. Run idf.py build first."}
    st = os.stat(path)
    built = sha = None
    with open(path, "rb") as fh:
        head = fh.read(256)
    # esp_app_desc_t follows the 24-byte image header and 8-byte segment header.
    if len(head) >= 144 and head[32:36] == bytes.fromhex("3254cdab"):
        field = lambda a, b: head[a:b].split(b"\0")[0].decode("ascii", "replace")
        version = field(48, 80) or version
        built = f"{field(128, 144)} {field(112, 128)}"
        sha = head[176:208].hex()
    return {"path": path, "name": name, "version": version, "compiled": built, "elf_sha": sha, "size": st.st_size,
            "built_at": st.st_mtime}


class OtaPush:
    def __init__(self, board, root):
        self.board = board
        self.root = root
        self.lock = threading.Lock()
        self.state = {"phase": "idle", "percent": 0, "message": "", "board_ip": None, "image": None,
                      "started_at": None, "finished_at": None, "board_status": None, "version_before": None,
                      "version_after": None}
        self.wifi = {"credentials": None, "connected": None, "ssid": None, "at": None}
        self._deadline = None
        self.compiled_on_board = None
        self.sha_on_board = None

    # ------------------------------------------------------------------ status
    def status(self):
        with self.lock:
            st = dict(self.state)
        st["wifi"] = dict(self.wifi)
        st["compiled_on_board"] = self.compiled_on_board
        st["sha_on_board"] = self.sha_on_board
        st["build"] = find_image(self.root)
        return st

    def _set(self, **kw):
        with self.lock:
            self.state.update(kw)

    # ----------------------------------------------------------------- actions
    def start(self):
        if not self.board.ser:
            raise ValueError("Attach the serial monitor first")
        if self.state["phase"] in ("asking", "uploading", "verifying", "restarting"):
            raise ValueError("An update is already running")
        img = find_image(self.root)
        if not img.get("path"):
            raise ValueError(img["error"])
        with open(img["path"], "rb") as fh:
            if fh.read(1) != b"\xe9":
                raise ValueError(f"{img['name']} is not an ESP32 app image")
        self._set(phase="asking", percent=0, message="Asking the board to join Wi-Fi…", board_ip=None,
                  image=img, started_at=time.time(), finished_at=None, board_status=None,
                  version_before=self.board.info.get("version"), version_after=None)
        self._deadline = time.time() + 75  # Wi-Fi join is up to 45 s on the board
        self.board.send_line("FROST OTA RECV")
        threading.Thread(target=self._watch_ready, daemon=True).start()
        return f"Sending {img['name']} ({img['size'] // 1024} KB) once the board is on Wi-Fi…"

    def cancel(self):
        if not self.board.ser:
            raise ValueError("Attach the serial monitor first")
        self.board.send_line("FROST OTA CANCEL")
        if self.state["phase"] == "asking":
            self._set(phase="error", message=ERRORS["OTA:CANCELLED"], finished_at=time.time())
        return "Asked the board to cancel"

    def set_wifi(self, ssid, password):
        ssid, password = (ssid or "").strip(), password or ""
        if not ssid or len(ssid) > 32:
            raise ValueError("Network name must be 1 to 32 characters")
        if len(password) > 63 or (password and len(password) < 8):
            raise ValueError("Wi-Fi password must be 8 to 63 characters (or empty for an open network)")
        for text in (ssid, password):
            if "|" in text or any(ord(c) < 32 or ord(c) > 126 for c in text):
                raise ValueError("Use plain letters, digits and symbols only (no | character)")
        if not self.board.ser:
            raise ValueError("Attach the serial monitor first")
        self.board.send_line(f"FROST BLE WIFI:SET:{ssid}|{password}")
        time.sleep(0.4)
        self.board.send_line("FROST BLE WIFI:STATUS")
        return f"Saved Wi-Fi '{ssid}' on the board"

    def query_wifi(self):
        if not self.board.ser:
            raise ValueError("Attach the serial monitor first")
        self.board.send_line("FROST BLE WIFI:STATUS")
        return "Asked the board for its Wi-Fi"

    # ------------------------------------------------------------ serial hooks
    def on_line(self, line):
        m = COMPILED_RX.search(line)
        if m:
            self.compiled_on_board = " ".join(m.group(1).split())
            return
        m = SHA_RX.search(line)
        if m:
            self.sha_on_board = m.group(1)
            if self.state["phase"] == "restarting":
                want = (self.state["image"] or {}).get("elf_sha") or ""
                version = self.board.info.get("version") or "the new firmware"
                if want and not want.startswith(self.sha_on_board):
                    self._set(phase="error", finished_at=time.time(),
                              message=f"The board restarted but still runs the old image (ELF {self.sha_on_board}…). "
                                      "It may have rolled back.")
                else:
                    self._set(phase="done", version_after=version, finished_at=time.time(),
                              message=f"Updated over Wi-Fi. The board restarted into the new image (ELF {self.sha_on_board}…).")
            return
        m = WIFI_RX.search(line)
        if m:
            self.wifi.update(credentials=m.group(1) == "yes", connected=m.group(2) == "yes",
                             ssid=m.group(3) or None, at=time.time())
            return
        m = READY_RX.search(line)
        if m and self.state["phase"] == "asking":
            ip, port, token = m.group(1), int(m.group(2)), m.group(3)
            self._set(phase="uploading", board_ip=ip, message=f"Board is on Wi-Fi at {ip}; uploading…")
            threading.Thread(target=self._upload, args=(ip, port, token), daemon=True).start()
            return
        m = STATUS_RX.search(line)
        if m:
            code = m.group(1)
            self._set(board_status=code)
            if code == "OTA:VERIFYING" and self.state["phase"] == "uploading":
                self._set(phase="verifying", percent=100, message="Board is verifying the new firmware…")
            elif code in ERRORS and self.state["phase"] in ("asking", "uploading", "verifying"):
                self._set(phase="error", message=ERRORS[code], finished_at=time.time())
            elif code == "OTA:WIFI_CONNECTING" and self.state["phase"] == "asking":
                self._set(message="Board is joining Wi-Fi…")
            return
        m = CONSOLE_RX.search(line)
        if m and "ERROR busy" in m.group(1) and self.state["phase"] == "asking":
            self._set(phase="error", message="The board is busy with another update.", finished_at=time.time())

    # ----------------------------------------------------------------- workers
    def _watch_ready(self):
        while self.state["phase"] == "asking":
            if time.time() > self._deadline:
                self._set(phase="error", finished_at=time.time(),
                          message="The board did not get on Wi-Fi in time. Is it running firmware with Wi-Fi update support, "
                                  "and is its saved network in range?")
                return
            time.sleep(0.5)

    def _upload(self, ip, port, token):
        img = self.state["image"]
        size = img["size"]
        try:
            conn = http.client.HTTPConnection(ip, port, timeout=60)
            conn.putrequest("POST", f"/ota?token={token}")
            conn.putheader("Content-Type", "application/octet-stream")
            conn.putheader("Content-Length", str(size))
            conn.endheaders()
            sent = 0
            with open(img["path"], "rb") as fh:
                while True:
                    chunk = fh.read(16384)
                    if not chunk:
                        break
                    conn.send(chunk)
                    sent += len(chunk)
                    self._set(percent=int(sent * 100 / size))
            self._set(phase="verifying", message="Board is verifying the new firmware…")
            resp = conn.getresponse()
            body = resp.read().decode("utf-8", "replace").strip()
            conn.close()
        except OSError as exc:
            if self.state["phase"] != "error":
                self._set(phase="error", finished_at=time.time(),
                          message=f"Could not reach the board at {ip}:{port} ({exc}). This PC and the board must be on "
                                  "the same network.")
            return
        if resp.status == 200:
            self._set(phase="restarting", percent=100, message="Installed. Board is restarting into the new firmware…")
            threading.Thread(target=self._watch_restart, daemon=True).start()
        elif self.state["phase"] != "error":
            self._set(phase="error", finished_at=time.time(),
                      message=f"Board refused the image: {body or resp.status}. It keeps its current firmware.")

    def _watch_restart(self):
        end = time.time() + 60
        while self.state["phase"] == "restarting" and time.time() < end:
            time.sleep(0.5)
        if self.state["phase"] == "restarting":
            self._set(phase="done", finished_at=time.time(),
                      message="Installed. The board restarted, but no boot log was seen (is the monitor attached?).")
