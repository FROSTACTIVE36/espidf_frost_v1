# Audio upload (shared SD card)

Firmware side of "Requirements for App Developer – Wireless Audio Upload". The app
sends MP3 files to the device's SD card; the DFPlayer then plays them by number, on
their own or as the sound of a reminder.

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

On the bench, single SD commands fail now and then while Wi-Fi is busy (timeouts,
CRC errors, and once the card stopped answering). The driver retries each sector
access up to 5 times and re-initialises the card if needed, so uploads complete, but
the hardware team should look at the card's supply and the mux wiring.

## Track numbers

| Range | Use |
|---|---|
| 1 … 999 | FROST's own tones, music and prompts. The app cannot upload or delete these. |
| 1000 … 9999 | User audio: recordings, voice notes, text-to-speech made by the app, mantras. |

The app keeps the index (track number → name). The device only knows the numbers.

## BLE commands

Status replies are read from the status characteristic (the app polls, as with OTA).

| Command | Reply |
|---|---|
| `AUDIO:GET_DEVICE_ID` | `DEVICE_ID:3C0F02D80F12` (BLE MAC) |
| `AUDIO:UPLOAD_START` | `AUDIO_UPLOAD_STARTED`, then (poll) `AUDIO_UPLOAD_READY …` (below). Uses the home Wi-Fi when the device has its credentials and can join; otherwise the `FROST_Audio` access point. |
| `AUDIO:UPLOAD_START:HOME` | Home Wi-Fi only; `AUDIO_UPLOAD_ERROR:HOME_WIFI` or `…:NO_WIFI_CREDENTIALS` if not possible. |
| `AUDIO:UPLOAD_START:AP` | `FROST_Audio` access point only. |
| `AUDIO:UPLOAD_STATUS` | current state (below) |
| `AUDIO:UPLOAD_STOP` | `AUDIO_UPLOAD_STOPPING`, then `AUDIO_UPLOAD_STOPPED` |
| `AUDIO:LIST_TRACKS[:first]` | `TRACKS:1,2,7,1000` (numbers ≥ first; use `:1000` for user audio). Ends in `,+` when cut at 512 bytes: ask again from the last number + 1. When idle and not known yet: `AUDIO_TRACKS_SCANNING`, poll status for `TRACKS_READY count=N`, then ask again. |
| `AUDIO:DELETE:<n>` | While upload mode runs: `OK:AUDIO_DELETED:<n>`, `ERROR:AUDIO_NOT_FOUND:<n>`, `ERROR:AUDIO_TRACK_RANGE:<n>` (below 1000) or `ERROR:AUDIO_UPLOAD_NOT_ACTIVE:<n>`. |
| `AUDIO:PLAY:<n>` / `AUDIO:STOP` | Play `/mp3/NNNN.mp3` now, or stop. |

Ready line:

- Home Wi-Fi: `AUDIO_UPLOAD_READY mode=home ip=192.168.1.58 port=80 token=<32 hex>`
- Access point: `AUDIO_UPLOAD_READY mode=ap ssid=FROST_Audio ip=192.168.4.1 port=80 token=<32 hex>`

The token is new for every session and is only sent over BLE. It ends when the mode ends.

States: `AUDIO_UPLOAD_IDLE`, `AUDIO_UPLOAD_STARTED`, `AUDIO_UPLOAD_READY …`,
`AUDIO_UPLOAD_BUSY` (receiving), `AUDIO_UPLOAD_OK:1042.mp3`, `AUDIO_UPLOAD_STOPPING`,
`AUDIO_UPLOAD_STOPPED`, `AUDIO_UPLOAD_ERROR:<reason>` (`HOME_WIFI`, `NO_WIFI_CREDENTIALS`,
`SD_MOUNT`, `WIFI_AP`, `SERVER`, `OTA_BUSY`, `BAD_NAME …`, `NOT_MP3`, `SD_WRITE`,
`FILE_SIZE`, `INCOMPLETE`, …).

## HTTP

Every request except `GET /` needs the token, as the header `X-Frost-Token: <token>`
or as `?token=<token>`. A wrong or missing token gets `403 BAD_TOKEN`.

- `POST /upload`: `multipart/form-data`, one file field `audio`, file named
  `1000.mp3` … `9999.mp3` (or add `?track=1042`). Saved as `/mp3/1042.mp3`; an existing
  file is replaced only after the new one is fully written. The file must be an MP3
  (ID3 tag or MPEG frame at the start), else `415 NOT_MP3`. 200 = saved, 4xx/5xx = not
  saved (the reason is in the body and in the status). Max 16 MB, one upload at a time.
  Measured speed on the bench: about 80 KB/s (3 MB in 40 s).
  The reply and the status carry the stored size: `Upload complete: 1042.mp3 (834000 bytes)`,
  `AUDIO_UPLOAD_OK:1042.mp3 bytes=834000`. Compare it with the file you sent.
- `POST /upload?folder=2&track=11`: a voice pack prompt, saved as `/02/011.mp3`
  (folder 1 … 99, track 1 … 255, as the DFPlayer folder play needs). Used by the
  Console's Voices tab to put a whole pack on the card.
- `POST /delete?track=1042`: delete a user file (200, 404 `NOT_FOUND`, 400 `RANGE`).
- `GET /tracks`: the same list as `AUDIO:LIST_TRACKS`.
- `GET /`: on the access point, a small upload page for testing from a phone browser.
- CORS headers are sent; `OPTIONS` works on every path.
- The mode ends on `AUDIO:UPLOAD_STOP` or 2 minutes after the last request. The home
  Wi-Fi is disconnected again afterwards (as after OTA).

## Sound for a reminder

Add `"sound": <n>` (1000 … 9999) to a reminder in the config to play that file when it
fires instead of the built-in tone:

- `hydration`, `stretch`, `eye`, `walk`, `bottle_clean`: in the reminder's object.
- `medication`: in each medicine, so each medicine can have its own voice note.
- `custom`: in each event.

If the file is not on the card, the built-in tone plays. During upload mode no sound plays.

Meditation music (for example an OM mantra) is set with the existing
`audio.meditation.tracks` list: upload it as, say, `1100.mp3` and put `1100` in the list.

## Bench test from the Console

Voices tab, card "Wireless to the board": start upload mode, then Speak on board (Google
TTS to a user track, then played), Send a file, or Send a voice pack. Stop upload mode to
give the card back to the DF Mini before playing.

## Bench test without the app

Over the serial console: `FROST BLE AUDIO:UPLOAD_START`, read the ready line, then from a
PC on the same network:

```
curl -H "X-Frost-Token: <token>" -F "audio=@1050.mp3" http://<ip>/upload
```

Then `FROST BLE AUDIO:UPLOAD_STOP` and `FROST BLE AUDIO:PLAY:1050`.

## Diagnosing an upload from the app

Console > Automate > **Audio upload log** (`/audiolog`) follows the board's serial log while the app sends a
file. It shows the nine steps of the flow above with the time each one happened, the session (mode, board IP,
last 4 characters of the token, how often the app read the status), every HTTP request the phone made, and
the board log filtered to BLE, upload, Wi-Fi, SD card and HTTP lines. Hints name the likely cause when a step
fails or never happens (for example: ready for 30 s but no HTTP request at all means the phone never reached
the board: wrong network, mobile data taking over on the access point, or cleartext HTTP blocked in the app).
**Save log** downloads the text; the token is shortened to its last 4 characters.

The firmware logs one line per HTTP request (the token itself is never logged):

    AUDIO_UPLOAD: HTTP POST /upload from 192.168.4.2 len=834512 type=multipart/form-data; boundary=… token=ok(header) track=1042
    AUDIO_UPLOAD: HTTP reply 403 Forbidden: BAD_TOKEN
    AUDIO_UPLOAD: Receiving 1042.mp3 (834512 bytes in the request)
    AUDIO_UPLOAD: Receiving 1042.mp3: 512 KB of about 814 KB
    AUDIO_UPLOAD: Upload of 1042.mp3 ended early: 301120 bytes, 533392 of the request not received, closing boundary missing
