# FROST Aqua Console

A local web console for the FROST Aqua (ESP32-C3) reminder device: configure it, watch it live,
test every reminder, see its history and build and flash its firmware.

    pip install -r requirements.txt
    python server.py                      # open http://127.0.0.1:8766
    python server.py --aqua-port COM12 --avoid-port COM9

The board talks newline-terminated JSON at 115200 on USB serial, the same documents the FROST Active
app sends over BLE (`frost-aqua-reminders/1`, `frost-aqua-status/1`, `frost-aqua-history/1`).
Firmware: [frost-aqua-firmware](https://github.com/FROSTACTIVE36/frost-aqua-firmware).

## Connect

- **USB**: the server holds the Aqua's COM port. Press USB, or Board & flash > Find Aqua (probes the
  ESP32 USB ports for a `frost-aqua-status` reply). `--avoid-port` keeps it off another board's port,
  so it can run next to the FROST Aura console (port 8765) with each board on its own COM port.
- **Bluetooth**: Web Bluetooth in Chrome or Edge, service `f7a0a001-6c1e-4f0a-9b1e-a9ad0c0a0001`.
- **Demo**: a simulated Aqua in the page (1 min = 1 s).

## Tabs

| Tab | Requirements (FROST Aqua v1.0) |
|---|---|
| Today | APP-20, FW-21/22, LED-1..3, IF-4 |
| Board & flash | APP-32, FW-31, HW-8: port, device info, clock, build and flash (PlatformIO or ESP-IDF folder next to this one) |
| Reminders | APP-10..12, SND-7, FW-14 |
| Daily goal | APP-13, FW-20..24 |
| Lights | APP-14, LED-1/2/4/5 |
| Sound | APP-15, SND-1..6 |
| Bottle sensor | APP-16, FW-1..7 |
| Actions & test | APP-17, IF-5 |
| History & stats | APP-21..26, IF-6 |
| Display designer | frost-aqua-display/1 LED states |
| Mobile app | the FROST Active app simulated against the board: home, first-time setup, stats, the app self test and LED order (ported from [frost-aqua-tool](https://github.com/frost-active/frost-aqua-tool)) |
| JSON & log | IF-2/3/9 |
| Requirements | all 94 v1.0 requirements with status and the tab that tests each |

Settings screens send only changed fields (APP-18). History is kept in the browser and merged by
event, so it survives a device reset (APP-24).

The same pages are also built into the FROST Aura firmware console (tools/dashboard in
espidf_frost_v1), where an Aura | Aqua switch shows both boards side by side.
