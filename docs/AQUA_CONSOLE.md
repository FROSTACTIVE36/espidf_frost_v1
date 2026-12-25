# FROST Aqua in the FROST Console

The Console (tools/dashboard/server.py) now serves two products. The switch in the header picks
**Aura** or **Aqua** tabs; both boards stay connected while you switch, each on its own COM port.

## Start

    python tools\dashboard\server.py --monitor                      (Aura: first free ESP32 port)
    python tools\dashboard\server.py --monitor --board-port COM9 --aqua-port COM12

Without `--aqua-port`, press **USB** (or **Find Aqua** on Board & flash) on an Aqua tab: the Console
probes the ESP32 USB ports that the Aura monitor does not hold, sends `{"cmd":"get_status"}` and takes
the port that answers with `frost-aqua-status/1`. The chosen port is remembered in
tools/dashboard/out/aqua_port.txt. The Aura monitor never opens the Aqua's port and the Aqua link never
opens the Aura port.

## Aqua tabs (web/aqua.html, also at http://127.0.0.1:8765/aqua)

| Tab | Requirements |
|---|---|
| Today | APP-20, FW-21/22, LED-1..3, IF-4: live front window, goal progress, last drink, next reminder |
| Board & flash | APP-32, FW-31, HW-8: COM port, device info, set clock, build and flash (PlatformIO or ESP-IDF folder) |
| Actions & test | APP-17, IF-5: fire, acknowledge, mark cleaned, preview trophy, reset count, fast colour test, factory reset |
| JSON & log | IF-2/3/9: serial and BLE traffic, raw JSON, config file download and send |
| Reminders | APP-10..12, SND-7, FW-14: drink, bell, clean with sound per reminder and clean off-dock seconds |
| Daily goal | APP-13, FW-20..24 |
| Lights | APP-14, LED-1/2/4/5: brightness, colours, dock LED, night dim |
| Sound | APP-15, SND-1..6: on/off, volume, quiet hours, red repeat, chirp, preview every sound |
| Bottle sensor | APP-16, FW-1..7: edge, clears, polarity, debounce, lift timing (3 s rule) |
| Display designer | frost-aqua-display/1 LED state designer (copy of the Aqua Display Simulator) |
| History & stats | APP-21..26, IF-6: get_history sync, 7/30-day drinks, streak, response share, clean stats, CSV, ml estimate |
| Requirements | All 94 v1.0 requirements with status and the tab that tests each |

Settings screens send only changed fields (APP-18). Fields the board's firmware did not report are
marked "new"; an older firmware answers those with an error, which the page shows.
History is kept in the browser and merged by event sequence, so it survives an Aqua reset (APP-24).
Until the firmware has `get_history` (IF-6, FW-32) the stats use the status changes the Console saw.

**Bluetooth** (Web Bluetooth, service f7a0a001-…) and **Demo** (simulated Aqua, 1 min = 1 s) work
from the same page without the COM port.
