# FROST Aura error codes

Firmware: `main/frost_errors.hpp` / `main/frost_errors.cpp` (catalogue), hooks in `main.cpp`,
`bluetooth.cpp`, `bottle_calibration.cpp`, `ota_manager.cpp`, `display.cpp`.
The old `service_error` E01–E05 calculation in `main.cpp` was removed and now goes through this module.
E01–E05 keep their old numbers and meaning.

## How a code is shown

| Shown as | On the device | Normal use | How to acknowledge |
|---|---|---|---|
| **STOP** | Full screen, red ring, `Exx`, what failed, what to do | Stops until the cause is gone | Cannot be dismissed on the device. It clears by itself within 5 s once the cause is fixed. Developers can use the 10 min service bypass from the app. |
| **BADGE** | Small amber `Exx` at the top of the home screen | Continues | App `ERRORS:ACK` (or Console `FROST ERR ACK`) hides it until it is raised again. It also clears by itself when the cause is fixed. |
| **TOAST** | Amber `Exx title / action` over the reminder pill for 5 s | Continues | Nothing to do. It goes away after 5 s. `ERRORS:ACK` drops a toast that has not been shown yet. |
| **APP** | Nothing on the screen | Continues | Only the app or Console shows it (`ERRORS:GET`, `FROST ERR LIST`). |

Every raise is printed on serial as `W (…) FROST_ERR: RAISE Exx title | detail` (and `CLEAR Exx` when it goes away).
It is also stored in a 20-entry log in NVS (namespace `frost_err`) that survives reboots and updates.
TOAST and APP codes are events: they are logged at most once a minute per code.

### Clear routes used in the table

- **Auto**: clears by itself when the cause is gone (re-checked every 5 s).
- **Restart**: power off and on (unplug USB for 10 s).
- **Reflash**: install the firmware again (app update, or Console > Board > Build & flash).
- **Calibrate**: run bottle setup again (app > Bottle setup, or the calibration gesture).
- **App**: fix it from the FROST app (pair, sync, Wi-Fi, time).
- **Help**: user help article / support chat; no hardware fault.
- **Service**: take to service / return for repair (hardware fault).

## Hardware (E01–E15)

| Code | Title on screen | Shown as | Cause | Detected by | Acknowledge | How to clear |
|---|---|---|---|---|---|---|
| E01 | Scale fault | STOP | HX711 gives no new reading for 1 s, a value that never moves (stuck DOUT) or all readings on a 24-bit rail | `scale_is_healthy()` (last 16 raw readings) fails 3 checks in a row (15 s) | Not possible | Auto once readings return. Restart. If it repeats, **Service** (load cell / HX711). |
| E02 | Clock fault | STOP | DS3231 RTC does not answer on I2C | `rtc_ds3231_is_healthy()` fails 3 checks | Not possible | Auto. Restart. If it repeats, **Service** (RTC module / I2C). Bench builds with `FROST_IGNORE_RTC_ERROR` skip it. |
| E03 | Speaker fault | STOP | DFPlayer does not answer its status query (no UART reply, no SD card, no power) | `dfplayer_is_healthy()` fails 3 checks | Not possible | Auto. Check the speaker board and SD card, then restart. If it repeats, **Service**. Bench builds with `FROST_IGNORE_AUDIO_ERROR` skip it. |
| E04 | Wi-Fi fault | STOP | Wi-Fi driver did not start | `wifi_manager_driver_init_failed()` at boot | Not possible | **Restart**. If it repeats, **Reflash**, then **Service**. |
| E05 | Bluetooth fault | STOP | BLE controller did not start | `bluetooth_controller_init_failed()` at boot | Not possible | **Restart**. If it repeats, **Reflash**, then **Service**. |
| E06 | Time not set | BADGE | Clock reads a date before 2025 (never set, or reset) | Every 5 s, when the RTC itself is healthy | ERRORS:ACK | **App**: open the app; it sets the time on connect. Auto clears. |
| E07 | Clock battery | BADGE | RTC lost power: coin cell flat or missing | DS3231 oscillator-stop flag is set and this board had its time set before (a new board stays quiet) | ERRORS:ACK | Replace the coin cell, then set the time from the **App**. |
| E08 | SD card | BADGE | Audio SD card missing or files not found | DFPlayer reports the card removed or missing, or two card or file errors in a row. Clears when a track plays or a card goes in | ERRORS:ACK | Reinsert the SD card; **Service** if the files are missing. |
| E09 | Display fault | APP | Display or PSRAM sprite did not start | `display_init()` fails at boot (the screen cannot show anything) | – | **Restart**. If it repeats, **Service**. |
| E10 | Dock sensor | BADGE | IR dock sensor stuck on or off | The scale sees the load come or go 4 times with no change on the dock sensor | ERRORS:ACK | Clean the sensor window; **Service** if it stays. |
| E11 | Memory fault | STOP | PSRAM not found | `heap_caps_get_total_size(SPIRAM) == 0` at boot | Not possible | **Restart**. If it repeats, **Service** (module fault). |
| E12 | Settings reset | TOAST | NVS was full or from a newer layout and was erased at boot | `initialize_nvs()` erased NVS | – | **App**: set up again (pairing, reminders, bottle). |
| E13 | Power dips | BADGE | 2 brown-out resets within 10 min (weak USB power or cable) | Reset reason at boot | ERRORS:ACK | Use a proper 5 V / 1 A supply and cable. It clears after a restart that has no brown-out. |
| E14 | Too heavy | TOAST | Readings at the HX711 24-bit limit while the value still moves | `scale_is_healthy()`: a recent reading at ±8388000 | – | Remove the weight. |
| E15 | Speaker busy | BADGE | DFPlayer BUSY line stuck | BUSY pin disagrees with the DFPlayer status for 30 s (6 checks) | ERRORS:ACK | **Restart**; **Service** if it stays. |

## Software (E20–E29)

| Code | Title on screen | Shown as | Cause | Detected by | Acknowledge | How to clear |
|---|---|---|---|---|---|---|
| E20 | Restarted | TOAST | Firmware crashed (panic) or a watchdog fired, then the unit rebooted | Reset reason at boot | – | Nothing to do. Report it (**Help**) if it repeats; the log keeps it. |
| E21 | Keeps restarting | STOP | 3 crashes within 10 minutes | Crash counter kept across resets | Not possible | Clears after 10 min without a crash, or after a full power-off. **Reflash** or update the firmware. **Service** if it stays. |
| E22 | Low memory | BADGE | Free internal RAM below 16 KB (memory leak / fragmentation) | Every 5 s (clears above 24 KB) | ERRORS:ACK | **Restart**. Report to the developers (Console > Memory & CPU shows the cause). |
| E23 | Stack low | APP | A task is close to stack overflow | A task has less than 256 bytes of stack left (sent once per task per boot) | – | Developer fix, then **Reflash**. |
| E24 | Settings lost | BADGE | Saved reminder configuration in NVS was invalid and was cleared (defaults loaded) | Boot config load | ERRORS:ACK | **App**: sync the settings again. Clears on next restart. |
| E25 | Update firmware | APP | Settings from the app need a newer firmware | `config_version` in the settings is above the firmware's supported version (1). Known settings are still applied; settings without the field are version 1 | – | Update the firmware (**Reflash** / OTA). |
| E26 | History not saved | BADGE | SPIFFS statistics history could not mount or load | `statistics_history_init()` fails at boot | ERRORS:ACK | **Restart**. If it repeats, **Reflash**; **Service** if flash is failing. |
| E27 | Update failed | TOAST | OTA upload failed (stalled, lost, bad image, flash write) | `ota_manager` upload error (not on cancel) | – | Try the update again. |
| E28 | Update undone | TOAST | New firmware did not confirm itself and the bootloader rolled back | `esp_ota_get_last_invalid_partition()` at boot, once per image | – | Try the update again; report it if it repeats. |
| E29 | Faces reset | APP | Uploaded animation data was invalid, defaults used | An uploaded bundle is refused, or the built-in bundle does not load | – | Upload the faces again. |

## Mechanical (E30–E36)

| Code | Title on screen | Shown as | Cause | Detected by | Acknowledge | How to clear |
|---|---|---|---|---|---|---|
| E30 | Calibrate bottle | BADGE | No bottle has been learned, so consumption is not counted | Every 5 s: scale calibration not valid | ERRORS:ACK | **Calibrate**. Clears when calibration completes. |
| E31 | Setup failed | TOAST | Bottle calibration could not be saved | `bottle_calibration` save failure | – | **Calibrate** again on a level surface. |
| E32 | Not steady | TOAST | Weight never settled during calibration (moving, uneven surface) | Calibration step timed out | – | Place on a level surface, keep still, **Calibrate** again. |
| E33 | Check bottle | TOAST | Empty bottle too light, or full minus empty too small | Calibration range checks | – | Use the right bottle (empty, then full) and **Calibrate** again. |
| E34 | Dock blocked | BADGE | Dock sensor and scale disagree (object on the dock) | Dock sensor and scale disagree for 60 s | ERRORS:ACK | Clear the dock. |
| E35 | Scale drift | BADGE | Empty-dock weight drifted away from zero | Auto-zero on an empty dock: reading over `scl.az_max_g` (5 g) off zero, or more than 5 g followed since the setup | ERRORS:ACK | Clears when the empty dock reads near zero or after a new setup; otherwise re-tare (**Calibrate**). |
| E36 | Bottle moving | TOAST | Weight keeps changing during a reading | No steady weight within `scl.meas_ms` (15 s) after docking; cleared by the next steady reading | – | Keep the bottle still. |

## App and connection (E40–E47)

| Code | Title on screen | Shown as | Cause | Detected by | Acknowledge | How to clear |
|---|---|---|---|---|---|---|
| E40 | Not paired | APP | Device has not been paired with the app yet | Boot, while onboarding is required | – | **App**: scan the QR code on the device. |
| E41 | Sync failed | TOAST | App settings JSON was rejected (begin missing, empty, parse failed) | BLE status `ERROR:JSON_*`, `EMPTY_JSON` | – | Sync again from the **App**; **Help** if it repeats. |
| E42 | Wi-Fi failed | TOAST | Device could not join the Wi-Fi network sent by the app | BLE status `ERROR:WIFI*` | – | Check the Wi-Fi name and password in the **App**. |
| E43 | Update server | APP | Update server could not be reached | version.json or the update server gives no valid answer | – | Try later. |
| E44 | App mismatch | APP | App sent a command this firmware does not know | BLE status `ERROR:UNKNOWN_COMMAND`, `COMMAND_TOO_LONG`, `TIME_RESPONSE` | – | Update the app or the firmware so they match. |
| E45 | Dev refused | APP | Developer command refused (wrong key or not allowed) | BLE status `ERROR:DEV_*` | – | Use the right developer key. |
| E46 | Stats not ready | APP | App asked for statistics before they were loaded | BLE status `ERROR:STATS_NOT_READY`, `HISTORY_NOT_READY` | – | Retry after a few seconds. |
| E47 | Time sync failed | TOAST | App could not set or read the clock | BLE status `ERROR:TIME_SET_FAILED`, `RTC_READ_FAILED` | – | Sync again; if it repeats, see E02. |

## Commands

| Where | Command | Reply / effect |
|---|---|---|
| BLE (app) | `ERRORS:GET` | `OK:ERRORS:active=03,30;log=03@1765190000,30@…` (newest first, as many as fit in 128 bytes; the number after `@` is Unix time, or uptime in seconds if the clock was not set) |
| BLE (app) | `ERRORS:ACK` | `OK:ERRORS_ACK`, hides current badges and pending toasts |
| BLE (app) | `ERRORS:CLEAR_LOG` | `OK:ERRORS_LOG_CLEARED` |
| USB serial (Console / bench) | `FROST ERR LIST` / `ACK` / `CLEARLOG` | Same as the BLE commands, printed as `FROST_ERR: …` |
| USB serial (bench) | `FROST ERR RAISE <n>` / `FROST ERR CLEAR <n>` | Raise or clear a code to test the screens. Health codes (E01–E08, E10, E15, E22, E30, E34) are re-checked every 5 s, so a test raise of those is cleared again if the hardware is fine. |

## Module switches (test boards)

A test board may not have every part fitted. Switch the missing module off in the
Console (Macros tab, "Hardware modules") and its errors are ignored: not raised, not
shown, not logged. The setting is saved on the board (NVS key `frost_err/mod_off`) and
logged at every boot as `FROST_ERR: Bench setting: MODULES off=...`.

| Module | Codes ignored when off |
|---|---|
| SCALE | E01, E14, E30–E36 |
| RTC | E02, E06, E07, E47 |
| AUDIO (DFPlayer, speaker) | E03, E15 |
| SD | E08 |
| WIFI | E04, E42 |
| BLE | E05, E40, E41, E44, E45, E46 |
| IR | E10, E34 |
| DISPLAY | E09, E29 |
| OTA | E27, E28, E43 |
| USB, SERIAL | none yet |

Commands: serial `FROST MOD LIST | OFF <module> | ON <module> | ALL ON`;
BLE `MODULES:GET | MODULES:OFF:<module> | MODULES:ON:<module>`.
Turn every module back on (`FROST MOD ALL ON`) before a unit ships.
