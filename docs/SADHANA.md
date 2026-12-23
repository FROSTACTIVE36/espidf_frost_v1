# Sadhana reminder (Frost_Spiritual)

A sadhana is a daily practice. At a set time the Aura shows a ready screen, and the user lifts the bottle and puts it back to begin. The session then has:
- a mantra from the SD card, played a set number of times;
- a picture;
- a session ring;
- a count of days done toward a target, and of days missed.

Lifting the bottle during the session pauses it; putting it back resumes it.

## Config

The config lives in `reminders.sadhana` of frost-config.json. The Console's Reminders tab has a Sadhana card for it.

```json
"sadhana": {
  "enabled": true,
  "items": [
    {
      "id": "sadhana_001",
      "label": "Morning Japa",
      "enabled": true,
      "time": {"h": 6, "m": 0},
      "days": ["mon", "tue", "wed", "thu", "fri"],
      "start_date": "2026-12-19",
      "end_date": "2027-12-31",
      "mantra_track": 86,
      "duration_min": 15,
      "picture": "sahasrara",
      "repeat": 108,
      "streak_days": 40,
      "intro": false
    }
  ]
}
```

| Field | Meaning | Limits / default |
| --- | --- | --- |
| `id` | Keeps its days done when the config changes. | 23 characters, `sadhana_N` if missing |
| `label` | Shown at the top of the session screen (capitals) and in the home pill. | 63 characters |
| `time` | Start time, `{"h","m"}` or `"HH:MM"`. | required |
| `days` | Days it runs. An empty list means every day. | same as other reminders |
| `start_date` | First day. | required, `YYYY-MM-DD` |
| `end_date` | Last day. | optional |
| `mantra_track` | `/mp3/NNNN.mp3` on the SD card, played once per repetition. 0 means silent. | 1–9999, default 86 (OM) |
| `duration_min` | Session length. | 1–120, default 10 |
| `picture` | `muladhara`, `svadhisthana`, `manipura`, `anahata`, `vishuddha`, `ajna`, `sahasrara`, or `intro` (the meditating figure). Unknown names use `sahasrara`. | default `sahasrara` |
| `repeat` | Mantra repetitions, spread evenly over the session. | 1–1008, default 108 |
| `streak_days` | Days to complete it. Missed days don't reset it. 0 means it never ends. | 0–365, default 21 |
| `intro` | Show the intro picture for 3 s, fading into the session picture, before the session. | default `false` |

There can be up to 8 items.

A config without `sadhana` (for example one from the mobile app) leaves the board's sadhana and progress as they are.

Mantra tracks for the chakra recordings:

| Track | Mantra |
| --- | --- |
| 0081 | LAM |
| 0082 | VAM |
| 0083 | RAM |
| 0084 | YAM |
| 0085 | HAM |
| 0086 | OM |

## Behaviour

- **Ready screen.** At `time`, on a scheduled day, from `start_date` until `end_date` or until it is finished, the board shows the ready screen: the picture, the label, "DAY n/N", and in the bottom island "Lift to begin" with the days missed under it ("4 missed").
  - Lifting the bottle and putting it back starts the session.
  - Once the bottle is off the dock the island says "Dock to begin", and docking starts the session. If the bottle is already off when the ready screen opens, it shows "Dock to begin" straight away.
  - If nobody lifts the bottle within 30 min, today counts as missed and the ready screen closes (Droop face, "Missed today").
  - `SADHANA:START[:n]` starts the session at once, without the ready screen.
- **Intro.** With `"intro": true` the intro picture shows for 3 s first and fades into the session picture.
- **Session screen** (`display_show_sadhana`):
  - the picture, with clear space round it;
  - "DAY n/streak_days" at the top ("n/streak_days" if that is too wide);
  - the label above the symbol;
  - "count / repeat" in the bottom island (screen text rules: docs/DISPLAY_TEXT_RULES.md);
  - a lavender ring that fills over `duration_min`.
- **Pause.** Lifting the bottle pauses the session. The ring and count stop, the mantra clip stops, and the island says "Paused" / "Dock to resume". Docking resumes from the same point.
  - Paused for more than 10 min: the session ends early, and the day doesn't count (Rest face, "Ended early").
  - A sip during the session is logged as a drink but doesn't end the session. A lift with no drink logs nothing.
- **Mantra.** Repetition k starts at k × duration / repeat, and the mantra plays at each start.
  - One clip is allowed 4 s. If `repeat` does not fit, the board plays as many as fit and logs it.
  - The Console warns about this too.
- **When the session ends.**
  - It ends by itself after `duration_min`. The day counts, the reminder is acknowledged, and the Joy face says "Day 3 of 40" or, on the last day, "Sadhana done!".
  - Ending it early (app or Console Stop, which is `REMINDER:ACK`) does not count the day. The Rest face says "Ended early".
- **Days done and missed.**
  - Days done counts every full session (one per day). Nothing resets it.
  - Days missed = scheduled days from `start_date` up to yesterday that were not done, plus today once its ready screen has timed out. A session started by hand on another day makes up for one.
  - When days done reaches `streak_days`, the sadhana is finished and is no longer scheduled.
  - Raising `streak_days` above the days done opens it again.
- **Stored progress.** Progress is kept in NVS (namespace `sadhana`, one record per item, matched by `id`). It survives restarts and config changes.
- **Home screen.** The pill shows the label with the Meditation icon, in lavender.
- **Same rules as other reminders.** DND skips it. During a Pomodoro it waits in the queue. It is held during OTA or audio upload and starts again from the beginning afterwards.

## Commands (serial `FROST BLE …` or BLE)

| Command | Effect |
| --- | --- |
| `SADHANA:START` | Start the first enabled sadhana now. |
| `SADHANA:START:<n>` | Start item n (from 0) now. |
| `REMINDER:ACK` | End the session (does not count the day). |
| `SADHANA:RESET` | Clear every days-done count. |
| `SADHANA:STATUS` | Every item in one reply: `SADHANA:COUNT=<n>;SADHANA:<i>:done=<d>/<N>:missed=<m>:today=<state>:finished=<0\|1>;…` |
| `SADHANA:STATUS:<n>` | Item n (from 0), with its label: `SADHANA:<n>:<label>:done=<d>/<N>:missed=<m>:today=<state>:finished=<0\|1>`. `ERROR:SADHANA_INDEX` if there is no such item. |

`today` is one of `done`, `pending`, `missed`, `waiting` (ready screen), `running` or `paused`.

Time limits are constants in `main/reminder_types.hpp`: `SADHANA_WAIT_MS` (30 min), `SADHANA_PAUSE_MAX_MS` (10 min), `SADHANA_INTRO_MS` (3 s), `SADHANA_MIN_REPEAT_MS` (4 s).

The Console's Board tab has Start Sadhana, Stop, Status and Reset.

## Code

| File | What it does |
| --- | --- |
| `main/reminder_types.hpp` | `SadhanaItem`, `SadhanaConfig`, `sadhana_repeats()` |
| `main/config_parser.cpp` | `parse_sadhana_config()` |
| `main/reminder_engine.cpp` | `update_sadhana()`, next reminder, `reminder_engine_start_sadhana_now()` |
| `main/sadhana.cpp` | days done in NVS, days missed, `SADHANA:STATUS` lines |
| `main/aura_ui.cpp` | `Phase::SADHANA_WAIT` (ready screen, bottle start) and `Phase::SADHANA` (intro, pause, mantra repetitions, end) |
| `main/display.cpp` | `display_show_sadhana()` |
| `main/main.cpp` | counts the day when the session ends; `SADHANA:START` / `SADHANA:RESET` |

The pictures are the 7 chakra pictures in `main/images/chakra_*.h` and the intro picture. To add one, for example from the Animation portal, add its name to `SADHANA_PICTURE_NAMES` (reminder_types.hpp) and its asset to `SADHANA_PICTURE_ASSETS` (display.cpp), at the same place in both lists.
