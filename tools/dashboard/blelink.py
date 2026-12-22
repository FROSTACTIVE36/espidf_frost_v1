"""Bluetooth (BLE) link from this PC to the board, the same way the web app talks to it.

The firmware has one GATT service with one characteristic (read + write):
  service  DEBC9A78-5634-12EF-CDAB-89674523F14A
  command  4AF12345-6789-ABCD-EF12-3456789ABCDE
The app writes a command (at most 127 bytes) and reads the characteristic to get the
reply (last_ble_status). There are no notifications.

Pairing (NFR-SEC-01, Frost_Spiritual): the board bonds with Just Works (no code).
Commands that change settings need an encrypted link; on a plain link the board
replies ERROR:NOT_ENCRYPTED. This link pairs right after connecting and, if a
command still gets ERROR:NOT_ENCRYPTED, pairs and sends it once more.

Uses bleak (pip install bleak into the console's Python). bleak is asyncio based, so
the link runs its own event loop in a background thread and offers plain blocking
calls: connect(), ask(), disconnect(). ask() holds a lock for write + read, so two
threads can never read each other's reply.
"""

import asyncio
import threading
import time

SERVICE_UUID = "debc9a78-5634-12ef-cdab-89674523f14a"
COMMAND_UUID = "4af12345-6789-abcd-ef12-3456789abcde"
MAX_COMMAND = 127


class BleLink:
    def __init__(self):
        self.loop = None
        self.thread = None
        self.client = None
        self.lock = threading.Lock()
        self.state = {"connected": False, "name": None, "address": None, "error": None, "rssi": None}

    # ---- event loop in its own thread
    def _ensure_loop(self):
        if self.loop and self.thread and self.thread.is_alive():
            return
        self.loop = asyncio.new_event_loop()
        self.thread = threading.Thread(target=self.loop.run_forever, daemon=True, name="ble-loop")
        self.thread.start()

    def _run(self, coro, timeout):
        self._ensure_loop()
        return asyncio.run_coroutine_threadsafe(coro, self.loop).result(timeout)

    @staticmethod
    def available():
        try:
            import bleak  # noqa: F401
            return True
        except ImportError:
            return False

    def connected(self):
        return bool(self.client and self.client.is_connected)

    # ---- connect
    def connect(self, name=None, address=None, scan_s=8.0):
        """Find the board (by address, by name, or the first one advertising the FROST service) and connect."""
        if not self.available():
            raise RuntimeError("Bluetooth needs the bleak package: pip install bleak (in the console's Python)")
        if self.connected():
            return self.state
        self.state.update(error=None)
        try:
            return self._run(self._connect(name, address, scan_s), scan_s + 25)
        except Exception as exc:  # noqa: BLE001
            self.state.update(connected=False, error=str(exc) or type(exc).__name__)
            raise RuntimeError("Bluetooth connect failed: " + (str(exc) or type(exc).__name__)) from exc

    async def _connect(self, name, address, scan_s):
        from bleak import BleakClient, BleakScanner
        found = {}

        def seen(dev, adv):
            uuids = [u.lower() for u in (adv.service_uuids or [])]
            nm = adv.local_name or dev.name or ""
            if address and dev.address.lower() == address.lower():
                found.setdefault("d", (dev, adv))
            elif name and nm == name:
                found.setdefault("d", (dev, adv))
            elif not name and not address and SERVICE_UUID in uuids:
                found.setdefault("d", (dev, adv))

        scanner = BleakScanner(detection_callback=seen)
        await scanner.start()
        end = time.time() + scan_s
        while "d" not in found and time.time() < end:
            await asyncio.sleep(0.2)
        await scanner.stop()
        if "d" not in found:
            what = address or name or "a FROST board"
            raise RuntimeError(f"{what} is not advertising. Is it on, in range, and not connected to a phone?")
        dev, adv = found["d"]
        client = BleakClient(dev, disconnected_callback=lambda _c: self.state.update(connected=False))
        await client.connect(timeout=20)
        self.client = client
        await self._pair()
        self.state.update(connected=True, name=adv.local_name or dev.name, address=dev.address, rssi=adv.rssi)
        return dict(self.state)

    async def _pair(self):
        """Bond with the board (Just Works). Older firmware without pairing ignores it."""
        try:
            await self.client.pair()
            self.state.update(paired=True)
        except Exception as exc:  # noqa: BLE001
            self.state.update(paired=False, pair_error=str(exc) or type(exc).__name__)

    def disconnect(self):
        if self.client:
            try:
                self._run(self.client.disconnect(), 10)
            except Exception:  # noqa: BLE001
                pass
        self.client = None
        self.state.update(connected=False)

    # ---- commands
    def write(self, command):
        data = command.encode("ascii")
        if len(data) > MAX_COMMAND:
            raise ValueError(f"Command is {len(data)} bytes; the board takes at most {MAX_COMMAND}")
        self._run(self.client.write_gatt_char(COMMAND_UUID, data, response=True), 10)

    def read(self):
        return bytes(self._run(self.client.read_gatt_char(COMMAND_UUID), 10)).decode("utf-8", "replace").strip("\x00 \r\n")

    def ask(self, command, accept=None, timeout=4.0):
        """Write one command and read the reply. With accept, read again until accept(reply) or timeout.
        Returns (reply or None, seconds from write to the accepted reply)."""
        if not self.connected():
            raise RuntimeError("Bluetooth is not connected")
        with self.lock:
            sent = time.time()
            self.write(command)
            retried = False
            while True:
                r = self.read()
                if r.startswith("ERROR:NOT_ENCRYPTED") and not retried:
                    retried = True
                    self._run(self._pair(), 30)
                    time.sleep(0.5)
                    sent = time.time()
                    self.write(command)
                    continue
                if accept is None or r.startswith("ERROR:BUSY") or accept(r):
                    return r, time.time() - sent
                if time.time() - sent > timeout:
                    return None, timeout
                time.sleep(0.05)
