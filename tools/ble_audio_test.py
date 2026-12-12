#!/usr/bin/env python3
"""
FROST Aura: audio upload tester over real BLE (firmware d79d323 or later).

Plays the part of the phone app: sends the AUDIO:* commands over BLE, reads the
replies, and (optionally) joins the Aura's FROST_Audio_XXXX access point and
uploads an MP3 over HTTP.

Needs:  pip install bleak         (Python 3.9+, Windows / macOS / Linux with Bluetooth)

Examples:
  python ble_audio_test.py scan                       # find Auras nearby
  python ble_audio_test.py id                         # AUDIO:GET_DEVICE_ID
  python ble_audio_test.py status
  python ble_audio_test.py list                       # AUDIO:LIST_TRACKS -> highest user track, count, next free
  python ble_audio_test.py listall                    # AUDIO:LIST_TRACKS_ALL:1000, every number (Console use)
  python ble_audio_test.py start                      # start upload mode, wait for READY, print ssid/pass/token
  python ble_audio_test.py stop
  python ble_audio_test.py play 1042 | stopaudio | delete 1042
  python ble_audio_test.py raw "AUDIO:UPLOAD_STATUS"  # any command
  python ble_audio_test.py shell                      # type commands by hand

  Full flow (start -> READY -> join Wi-Fi -> upload -> stop):
  python ble_audio_test.py flow --file song.mp3 --track 1042 --join
     --join   Windows only: joins FROST_Audio_XXXX with netsh and goes back to the
              previous Wi-Fi afterwards. Without it the script pauses so you can
              join the network by hand.

Options: --name FROST (BLE name prefix), --address <MAC/UUID> (skip the scan).
"""

import argparse
import asyncio
import json
import os
import re
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import uuid

try:
    from bleak import BleakClient, BleakScanner
except ImportError:
    sys.exit("This script needs bleak:  pip install bleak")

SERVICE_UUID = "debc9a78-5634-12ef-cdab-89674523f14a"
CHAR_UUID = "4af12345-6789-abcd-ef12-3456789abcde"
AP_IP = "192.168.4.1"
POLL_S = 0.5
READY_TIMEOUT_S = 30


def ts():
    return time.strftime("%H:%M:%S")


def log(msg):
    print(f"[{ts()}] {msg}", flush=True)


def parse_kv(line):
    """'AUDIO_UPLOAD_READY mode=ap ssid=X pass=Y ...' -> {'mode':'ap','ssid':'X',...}"""
    return dict(p.split("=", 1) for p in line.split() if "=" in p)


# ------------------------------------------------------------------ BLE

async def find_device(name_prefix, address):
    if address:
        return address
    log(f"Scanning for '{name_prefix}*' (5 s)...")
    devices = await BleakScanner.discover(timeout=5.0, service_uuids=None)
    hits = [d for d in devices if (d.name or "").startswith(name_prefix)]
    if not hits:
        sys.exit("No Aura found. Is it powered, advertising and not connected to a phone?")
    for d in hits:
        log(f"  found {d.name}  {d.address}")
    return hits[0].address


class Aura:
    def __init__(self, client):
        self.c = client

    async def send(self, command, wait_s=0.3):
        """Write a command, then read the characteristic for the reply."""
        await self.c.write_gatt_char(CHAR_UUID, command.encode(), response=True)
        await asyncio.sleep(wait_s)
        reply = (await self.c.read_gatt_char(CHAR_UUID)).decode(errors="replace").strip("\x00").strip()
        log(f">> {command}\n           << {reply}")
        return reply

    async def status(self, quiet=False):
        await self.c.write_gatt_char(CHAR_UUID, b"AUDIO:UPLOAD_STATUS", response=True)
        await asyncio.sleep(0.15)
        reply = (await self.c.read_gatt_char(CHAR_UUID)).decode(errors="replace").strip("\x00").strip()
        if not quiet:
            log(f"status: {reply}")
        return reply

    async def wait_status(self, done, timeout_s):
        """Poll AUDIO:UPLOAD_STATUS until done(reply) or an error; prints each change."""
        last, t0 = None, time.time()
        while time.time() - t0 < timeout_s:
            reply = await self.status(quiet=True)
            if reply != last:
                log(f"status: {reply}   (+{time.time() - t0:.1f} s)")
                last = reply
            if done(reply) or "ERROR" in reply:
                return reply
            await asyncio.sleep(POLL_S)
        log(f"No final status within {timeout_s} s")
        return last

    async def start(self):
        reply = await self.send("AUDIO:UPLOAD_START")
        if "ERROR" in reply:
            return None
        ready = await self.wait_status(lambda r: r.startswith("AUDIO_UPLOAD_READY"), READY_TIMEOUT_S)
        if not ready or not ready.startswith("AUDIO_UPLOAD_READY"):
            return None
        info = parse_kv(ready)
        log(f"READY: ssid={info.get('ssid')} pass={info.get('pass')} ip={info.get('ip')} "
            f"port={info.get('port')} token=...{info.get('token', '')[-4:]}")
        return info

    async def stop(self):
        await self.send("AUDIO:UPLOAD_STOP")
        return await self.wait_status(lambda r: r == "AUDIO_UPLOAD_STOPPED", 30)

    async def track_max(self):
        """AUDIO:LIST_TRACKS -> TRACKS_MAX:1042 count=12 next=1043"""
        for _ in range(3):
            reply = await self.send("AUDIO:LIST_TRACKS")
            if reply == "AUDIO_TRACKS_SCANNING":
                await self.wait_status(lambda r: r.startswith("TRACKS_READY"), 40)
                continue
            if reply.startswith("TRACKS_MAX:"):
                info = parse_kv(reply.replace("TRACKS_MAX:", "max=", 1))
                log(f"highest user track {info.get('max')}, {info.get('count')} user track(s), next free {info.get('next')}")
                return info
            break
        return None

    async def list_tracks(self, first=1000):
        out, nxt = [], first
        for _ in range(40):
            reply = await self.send(f"AUDIO:LIST_TRACKS_ALL:{nxt}")
            if reply == "AUDIO_TRACKS_SCANNING":
                await self.wait_status(lambda r: r.startswith("TRACKS_READY"), 40)
                continue
            if not reply.startswith("TRACKS:"):
                break
            body = reply[7:]
            more = body.endswith(",+")
            nums = [int(x) for x in body.rstrip(",+").split(",") if x.strip().isdigit()]
            out += nums
            if not more or not nums:
                break
            nxt = nums[-1] + 1
        log(f"{len(out)} track(s) >= {first}: {out}")
        return out


# ------------------------------------------------------------------ Wi-Fi (Windows, optional)

def win_current_ssid():
    try:
        out = subprocess.run(["netsh", "wlan", "show", "interfaces"], capture_output=True, text=True).stdout
        m = re.search(r"^\s*SSID\s*:\s*(.+)$", out, re.M)
        return m.group(1).strip() if m else None
    except OSError:
        return None


def win_join(ssid, password, timeout_s=25):
    profile = f"""<?xml version="1.0"?>
<WLANProfile xmlns="http://www.microsoft.com/networking/WLAN/profile/v1">
  <name>{ssid}</name>
  <SSIDConfig><SSID><name>{ssid}</name></SSID></SSIDConfig>
  <connectionType>ESS</connectionType><connectionMode>manual</connectionMode>
  <MSM><security>
    <authEncryption><authentication>WPA2PSK</authentication><encryption>AES</encryption><useOneX>false</useOneX></authEncryption>
    <sharedKey><keyType>passPhrase</keyType><protected>false</protected><keyMaterial>{password}</keyMaterial></sharedKey>
  </security></MSM>
</WLANProfile>"""
    path = os.path.join(tempfile.gettempdir(), f"frost_ap_{uuid.uuid4().hex[:6]}.xml")
    with open(path, "w", encoding="utf-8") as f:
        f.write(profile)
    try:
        subprocess.run(["netsh", "wlan", "add", "profile", f"filename={path}", "user=current"], capture_output=True)
    finally:
        os.remove(path)   # the file holds the session password
    subprocess.run(["netsh", "wlan", "connect", f"name={ssid}", f"ssid={ssid}"], capture_output=True)
    log(f"Joining {ssid} ...")
    t0 = time.time()
    while time.time() - t0 < timeout_s:
        if win_current_ssid() == ssid and http_ok(f"http://{AP_IP}/", 2):
            log(f"Joined {ssid}, {AP_IP} answers (+{time.time() - t0:.1f} s)")
            return True
        time.sleep(1)
    log("Could not join or reach the Aura's network")
    return False


def win_leave(ssid, previous):
    subprocess.run(["netsh", "wlan", "delete", "profile", f"name={ssid}"], capture_output=True)
    if previous:
        subprocess.run(["netsh", "wlan", "connect", f"name={previous}"], capture_output=True)
        log(f"Back on {previous}")


# ------------------------------------------------------------------ HTTP

def http_ok(url, timeout):
    try:
        with urllib.request.urlopen(url, timeout=timeout) as r:
            return r.status == 200
    except Exception:
        return False


def upload(path, track, token):
    data = open(path, "rb").read()
    boundary = "----frost" + uuid.uuid4().hex
    head = (f"--{boundary}\r\nContent-Disposition: form-data; name=\"audio\"; filename=\"{track}.mp3\"\r\n"
            f"Content-Type: audio/mpeg\r\n\r\n").encode()
    body = head + data + f"\r\n--{boundary}--\r\n".encode()
    req = urllib.request.Request(f"http://{AP_IP}/upload?track={track}", data=body, method="POST", headers={
        "X-Frost-Token": token, "Content-Type": f"multipart/form-data; boundary={boundary}"})
    log(f"POST /upload track={track} ({len(data)} bytes)...")
    t0 = time.time()
    try:
        with urllib.request.urlopen(req, timeout=180) as r:
            text = r.read().decode(errors="replace")
            dt = time.time() - t0
            log(f"HTTP {r.status}: {text}   ({dt:.1f} s, {len(data) / 1024 / max(dt, 0.01):.0f} KB/s)")
            return True
    except urllib.error.HTTPError as e:
        log(f"HTTP {e.code}: {e.read().decode(errors='replace')}")
    except Exception as e:
        log(f"Upload failed: {e}")
    return False


# ------------------------------------------------------------------ commands

async def run(args):
    address = await find_device(args.name, args.address)
    if args.cmd == "scan":
        return
    log(f"Connecting to {address} ...")
    async with BleakClient(address, timeout=20.0) as client:
        log("Connected")
        aura = Aura(client)
        c = args.cmd
        if c == "id":
            await aura.send("AUDIO:GET_DEVICE_ID")
        elif c == "status":
            await aura.status()
        elif c == "start":
            await aura.start()
        elif c == "stop":
            await aura.stop()
        elif c == "list":
            await aura.track_max()
        elif c == "listall":
            await aura.list_tracks(args.arg or 1000)
        elif c == "play":
            await aura.send(f"AUDIO:PLAY:{args.arg}")
        elif c == "stopaudio":
            await aura.send("AUDIO:STOP")
        elif c == "delete":
            await aura.send(f"AUDIO:DELETE:{args.arg}")
        elif c == "raw":
            await aura.send(args.text)
        elif c == "shell":
            print("Type a command (e.g. AUDIO:UPLOAD_STATUS), 'status', or 'quit'.")
            loop = asyncio.get_running_loop()
            while True:
                line = (await loop.run_in_executor(None, input, "> ")).strip()
                if line in ("quit", "exit", "q"):
                    break
                if line == "status":
                    await aura.status()
                elif line:
                    await aura.send(line)
        elif c == "flow":
            await flow(aura, args)


async def flow(aura, args):
    if not args.file or not os.path.isfile(args.file):
        sys.exit("flow needs --file <song.mp3>")
    if not 1000 <= args.track <= 9999:
        sys.exit("--track must be 1000..9999")
    t0 = time.time()
    info = await aura.start()
    if not info:
        log("Upload mode did not reach READY")
        return
    log(f"READY after {time.time() - t0:.1f} s")
    previous = None
    joined = False
    try:
        if args.join and os.name == "nt":
            previous = win_current_ssid()
            joined = win_join(info["ssid"], info["pass"])
        else:
            input(f"\nJoin Wi-Fi '{info['ssid']}' with password '{info['pass']}', then press Enter... ")
            joined = http_ok(f"http://{AP_IP}/", 3)
            log(f"GET http://{AP_IP}/ -> {'200 OK' if joined else 'no answer'}")
        if joined:
            if upload(args.file, args.track, info["token"]):
                await aura.status()
    finally:
        if args.join and os.name == "nt":
            win_leave(info["ssid"], previous)
        await aura.stop()
    if joined and args.verify:
        await aura.track_max()
        await aura.send(f"AUDIO:PLAY:{args.track}")


def main():
    ap = argparse.ArgumentParser(description="FROST Aura audio upload tester over BLE")
    ap.add_argument("cmd", choices=["scan", "id", "status", "start", "stop", "list", "listall", "play", "stopaudio",
                                    "delete", "raw", "shell", "flow"])
    ap.add_argument("arg", nargs="?", type=int, help="track number for play / delete / list")
    ap.add_argument("text", nargs="?", default="", help="command text for raw")
    ap.add_argument("--name", default="FROST", help="BLE name prefix (default FROST)")
    ap.add_argument("--address", help="BLE address (skips the scan)")
    ap.add_argument("--file", help="MP3 to upload (flow)")
    ap.add_argument("--track", type=int, default=1042, help="track number 1000..9999 (flow, default 1042)")
    ap.add_argument("--join", action="store_true", help="Windows: join the Aura's Wi-Fi with netsh and go back after")
    ap.add_argument("--verify", action="store_true", help="flow: list tracks and play the uploaded one after the stop")
    argv = sys.argv[1:]
    # `raw "TEXT"`: the text is the second positional, not a number
    if argv[:1] == ["raw"] and len(argv) > 1:
        args = ap.parse_args(["raw"] + argv[2:])
        args.text = argv[1]
    else:
        args = ap.parse_args(argv)
    try:
        asyncio.run(run(args))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
