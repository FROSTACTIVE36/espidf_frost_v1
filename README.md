# FROST Aqua reminder firmware (ESP32-C3, ESP-IDF)

A minimal firmware for FROST Aqua. The app configures 3 reminders over BLE with JSON, each reminder lights its own LED, and the IR bottle sensor acknowledges it.

## Behaviour

| LED | Shows |
|---|---|
| 0 drop (top-left) | `drink` reminder: green, then yellow (slow pulse), then red (blink) until acknowledged |
| 1 bell (top-right) | `bell` custom reminder, same green/yellow/red flow |
| 2 bottle (bottom-left) | Bottle on the dock: soft green. Lifted: soft red. `clean` reminder due: **blinks purple** |
| 3 trophy (bottom-right) | Daily drink goal reached: fast rainbow for 30 s (plus melody), then a soft slow rainbow until midnight |

1. When `drink` or `bell` is due, its LED turns **green**. Not acknowledged within `yellow_after_min` it turns **yellow**, after `red_after_min` **red**.
2. An IR edge acknowledges them (default: bottle lifted). The LED turns off and the reminder is scheduled again.
3. Each acknowledged `drink` counts toward the daily goal (`goal.count`, default 8). Reaching it lights the trophy. The count resets at local midnight and survives a reboot. Other reminders do not count.
4. `clean` blinks purple on the bottle LED. A quick lift to drink does **not** clear it: it is done when the bottle stays off the dock for `clean.off_dock_s` (default 60 s), or when the app sends `{"cmd":"ack","id":"clean"}`. Then the bottle LED goes back to showing the dock.

Default schedules: drink every 45 min 08:00–20:00, clean daily 09:00, bell off until the app sets it.

On boot the LEDs chase white twice. The config is saved in flash and survives power loss. The clock does not, so the app sends `time` on every connect. Interval reminders work without the clock. Daily reminders, active windows, quiet hours and the midnight goal reset need it.

## Sound (speaker on GPIO 5)

A square wave from the LEDC PWM peripheral; pitch is the PWM frequency and volume is the duty (max 50 %). Code: `main/sound.c`.

| Event | Sound |
|---|---|
| Reminder turns green (clean: when due) | its sound once |
| Turns yellow | its sound twice |
| Turns red | `alarm`, then its sound; repeated every `red_repeat_min` (default 10) while red |
| Acknowledged or bottle cleaned | `happy` chirp (if `ack_sound`) and any playing sound stops |
| Daily goal reached | `melody` |
| Boot | `startup` sweep |

Sounds: `chime`, `bubble`, `beep`, `melody`, `robot` (random robot babble, different every time), `alarm`, `happy`, `startup`, `none`. Defaults: drink `bubble`, clean `chime`, bell `robot`. No sound during quiet hours (default 22:00–07:00, needs the clock); the LEDs still work.

**Wiring.** Do not connect a 4–8 Ω speaker straight to the pin (it would try to draw ~400 mA; a C3 pin is rated ~40 mA). Use a small NPN transistor:

```
GPIO5 --[1k]--+-- base  S8050 / 2N2222
              |
            [10k]        emitter -> GND
              |          collector -> speaker (-)
             GND         speaker (+) -> 5V
                         1N4148 across the speaker (cathode to 5V)
```

For a first test with no parts, a 100–220 Ω resistor in series is safe but quiet.


## Pins and options

Run `idf.py menuconfig` (or the VS Code "SDK Configuration Editor") and open **FROST Aqua**:

- `AQUA_LED_GPIO` (default GPIO 8): WS2812B data in
- `AQUA_IR_GPIO` (default GPIO 4): IR proximity sensor digital output, internal pull-up on
- `AQUA_SPK_GPIO` (default GPIO 5): speaker (through a transistor, see Sound)
- `AQUA_LED_COUNT` (default 4)

**LED order.** The `led` numbers in the config are symbols (0 drop, 1 bell, 2 bottle, 3 trophy). `led_map` says where each symbol sits on the WS2812 chain, default `[3, 2, 0, 1]` (drop is the 4th LED on the chain, bell the 3rd, bottle the 1st, trophy the 2nd), as found on the Aqua board. If a board is wired differently, send a new `led_map` (the app's LEDs tab has Flash buttons to check each one); no reflash needed.

**Check these against the Aqua PCB before flashing.**

Serial console: `sdkconfig.defaults` uses the C3's native USB (shows as "USB JTAG/serial debug unit"). If your board has a CH340/CH343 USB-serial chip, change `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y` to `CONFIG_ESP_CONSOLE_UART_DEFAULT=y`, then delete `sdkconfig` and the `build` folder before rebuilding. Both settings were built and checked.

## Build and flash (ESP-IDF v5.3 or v6.0)

In VS Code with the ESP-IDF extension: open this folder, set the target to `esp32c3`, select the port (COM8), then Build, Flash and Monitor.

From the ESP-IDF terminal:

```
idf.py set-target esp32c3
idf.py -p COM8 flash monitor
```

No extra components are downloaded: the LEDs use a small built-in RMT driver (`main/ws2812.c`), JSON uses cJSON bundled in `components/cjson` (MIT licence), and BLE uses NimBLE. Built and checked on ESP-IDF v5.3.1 and v6.0.2.

If a build log says "target esp32" or uses the xtensa compiler, the target is wrong: run `idf.py set-target esp32c3` (in VS Code: "Set Espressif Device Target" > esp32c3), which also clears the old build.

## BLE protocol

- Device name: `FROST Aqua-XXXX`
- Service `f7a0a001-6c1e-4f0a-9b1e-a9ad0c0a0001`
- RX `f7a0a002-…` (write): app to device
- TX `f7a0a003-…` (notify, read): device to app

Each message is one JSON document followed by `\n`. The message can be split across several writes, and the device joins them until the newline. Replies come back the same way on TX.

| Send | Reply |
|---|---|
| A config document (`schema/frost-aqua-reminders.schema.json`) | `{"ok":true,"info":"config saved"}` then a status, or `{"ok":false,"error":"…"}` |
| `{"cmd":"get_config"}` | The current config |
| `{"cmd":"get_status"}` | `frost-aqua-status/1`: state of each reminder (off/green/yellow/red/disabled), seconds active or until next, ack counts, bottle present |
| `{"cmd":"set_time","time":1765283400,"tz_offset_min":330}` | Sets the clock |
| `{"cmd":"trigger","id":"drink"}` | Fires a reminder now (testing) |
| `{"cmd":"ack"}` | Same as an IR edge (testing). Does not clear `clean` unless `off_dock_s` is 0 |
| `{"cmd":"ack","id":"clean"}` | Acknowledge one reminder, e.g. "Mark cleaned" in the app |
| `{"cmd":"identify","led":0}` | Flash one symbol's LED white for 3 s (0 drop, 1 bell, 2 bottle, 3 trophy) |
| `{"cmd":"celebrate"}` | Preview the trophy rainbow |
| `{"cmd":"goal_reset"}` | Set today's drink count to 0 |
| `{"cmd":"play","sound":"robot"}` | Plays a sound now (ignores mute and quiet hours; optional `"volume"`). `"none"` stops |
| `{"cmd":"factory_reset"}` | Clears the saved config and restarts |

The device also sends a status on its own whenever a reminder changes state.

A config document only changes the fields it contains, so the app can send a single reminder:

```json
{"reminders":[{"id":"bell","label":"Take vitamin","enabled":true,"mode":"daily","times":["13:30"]}]}
```

Full example: `schema/example-config.json`.

## Bench test without the app

Open the monitor (`idf.py monitor`) and type the same JSON lines, for example:

```
{"cmd":"trigger","id":"drink"}
{"reminders":[{"id":"drink","yellow_after_min":1,"red_after_min":2}]}
{"cmd":"get_status"}
```

Then lift the bottle (or cover and uncover the IR sensor) to acknowledge.
