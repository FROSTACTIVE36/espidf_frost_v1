"""App simulator: carries the web app's own writes and reads to the real board.

The page runs the app's Bluetooth code. Each write and read of the command characteristic arrives here and goes out

  ble  over Bluetooth from this PC (blelink.py), as a phone would do it
  usb  as "FROST BLE <command>" on the serial console; replies come from the log

The log shows a reply as soon as the board makes it, so over USB the replies are handed out one read at a time, in
order. USB is a trusted cable: the board never asks it to pair.
"""

import collections
import re
import threading

import blelink

STATUS_RX = re.compile(r"FROST_BLE: Status: (.+?)\s*$")
REPLY_S = 3.0


class AppLink:
    def __init__(self, board):
        self.board = board
        self.cv = threading.Condition()
        self.replies = collections.deque(maxlen=20)
        self.ble = blelink.BleLink()
        self.mode = None

    # Every serial line arrives here from Board._parse
    def on_line(self, line):
        m = STATUS_RX.search(line)
        if m and self.mode == "usb":
            with self.cv:
                self.replies.append(m.group(1))
                self.cv.notify_all()

    def open(self, mode):
        self.close()
        if self.board.config.busy() or self.board.lockcheck.busy():
            raise RuntimeError("The Reminders tab is using the board. Wait until it has finished.")
        if mode == "usb":
            if not self.board.ser:
                raise RuntimeError("Attach the serial monitor first (Board tab)")
            name = f"Board on {self.board.port or 'USB'}"
        elif mode == "ble":
            name = self.ble.connect()["name"]
        else:
            raise ValueError("mode is usb or ble")
        self.mode = mode
        return name

    def close(self):
        if self.mode == "ble":
            self.ble.disconnect()   # frees the board for the phone
        self.mode = None

    def write(self, text):
        if not isinstance(text, str) or not text or "\n" in text or "\r" in text:
            raise ValueError("Not a command")
        if self.mode == "ble":
            self.ble.write(text)
        elif self.mode == "usb":
            if not text.isascii():
                raise ValueError("USB carries plain English letters only. Use Bluetooth for this configuration.")
            with self.cv:
                self.replies.clear()
            self.board.send_line("FROST BLE " + text)
            with self.cv:
                if not self.cv.wait_for(lambda: self.replies, REPLY_S):
                    raise RuntimeError("The board did not answer")
        else:
            raise RuntimeError("Not connected")

    def read(self):
        if self.mode == "ble":
            return self.ble.read()
        if self.mode != "usb":
            raise RuntimeError("Not connected")
        with self.cv:
            if not self.replies:
                raise RuntimeError("The board did not answer")
            return self.replies.popleft() if len(self.replies) > 1 else self.replies[0]
