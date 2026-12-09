# Audio upload (shared SD card)

Firmware side of "Requirements for App Developer – Wireless Audio Upload". The app
sends MP3 files to the device's SD card; the DFPlayer then plays them by number.

## Hardware (board with the SD mux)

| Signal | GPIO | Notes |
|---|---|---|
| SD/DFPlayer supply (TR2) | 38 | LOW = on, HIGH = off |
| SD line mux (RL2) | 40 | LOW = DFPlayer, HIGH = ESP32 |
| SD CS / SCK / MOSI / MISO | 21 / 15 / 47 / 48 | SPI3, 1 MHz |
| DFPlayer UART | TX 18 → DFPlayer RX, RX 17 ← DFPlayer TX | 9600 baud |
| DFPlayer BUSY | 14 | |

GPIO41 (RL3) is not used. GPIO1 (TR1) is tied to ground on the board.

The card belongs to one side at a time. Every hand-over runs the sequence from the
hardware team's sketch: mux → 500 ms → supply off 1 s → on (`main/sd_share.cpp`).
While the ESP32 has the card there is no sound; reminders still show on screen.

## BLE commands

Status replies are read from the status characteristic (the app polls, as with OTA).

| Command | Reply |
|---|---|
| `AUDIO:GET_DEVICE_ID` | `DEVICE_ID:3C0F02D80F12` (BLE MAC) |
| `AUDIO:UPLOAD_START` | `AUDIO_UPLOAD_STARTED`, then (poll) `AUDIO_UPLOAD_READY ssid=FROST_Audio ip=192.168.4.1` |
| `AUDIO:UPLOAD_STATUS` | current state (below) |
| `AUDIO:UPLOAD_STOP` | `AUDIO_UPLOAD_STOPPING`, then `AUDIO_UPLOAD_STOPPED` |
| `AUDIO:LIST_TRACKS[:first]` | `TRACKS:1,2,7` (numbers ≥ first). Ends in `,+` when cut at 512 bytes: ask again from the last number + 1. When idle and not known yet: `AUDIO_TRACKS_SCANNING`, poll status for `TRACKS_READY count=N`, then ask again. |

States: `AUDIO_UPLOAD_IDLE`, `AUDIO_UPLOAD_STARTED`, `AUDIO_UPLOAD_READY …`,
`AUDIO_UPLOAD_BUSY` (receiving), `AUDIO_UPLOAD_OK:0042.mp3`, `AUDIO_UPLOAD_STOPPING`,
`AUDIO_UPLOAD_STOPPED`, `AUDIO_UPLOAD_ERROR:<reason>` (`SD_MOUNT`, `WIFI_AP`, `OTA_BUSY`,
`BAD_NAME …`, `SD_WRITE`, `FILE_SIZE`, `INCOMPLETE`, …).

## Wi-Fi and HTTP

- Access point `FROST_Audio`, password `12345678`, device at `192.168.4.1`.
  The home Wi-Fi connection drops while it runs and comes back after.
- `POST /upload` — `multipart/form-data`, one file field `audio`, file named
  `0001.mp3` … `9999.mp3` (or add `?track=42`). Saved as `/mp3/0042.mp3`; an existing
  file is replaced only after the new one is fully written. 200 = saved, 4xx/5xx = not
  saved (the reason is in the body and in the status). Max 16 MB, one upload at a time.
- `GET /` — a small upload page for testing from a phone browser.
- `GET /tracks` — the same list as `AUDIO:LIST_TRACKS`.
- The mode ends on `AUDIO:UPLOAD_STOP` or 2 minutes after the last request.

Play an uploaded file with BLE `AUDIO:PLAY:42` (DFPlayer command 0x12, `/mp3/0042.mp3`) and stop it with `AUDIO:STOP`.

## Bench test without the app

Over the serial console: `FROST BLE AUDIO:UPLOAD_START`, join `FROST_Audio` from a phone,
open `http://192.168.4.1`, upload `0050.mp3`, then `FROST BLE AUDIO:UPLOAD_STOP`.
