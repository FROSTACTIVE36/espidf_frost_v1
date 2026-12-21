# Sadhana reminder (Frost_Spiritual)

A sadhana is a daily practice: at a set time the Aura runs a session with:
- a mantra from the SD card, played a set number of times;
- a picture;
- a session ring;
- a day-streak toward a target.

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
      "streak_days": 40
    }
  ]
}
```

| Field | Meaning | Limits / default |
| --- | --- | --- |
| `id` | Keeps the streak when the config changes. | 23 characters, `sadhana_N` if missing |
| `label` | Shown at the top of the session screen (capitals) and in the home pill. | 63 characters |
| `time` | Start time, `{"h","m"}` or `"HH:MM"`. | required |
| `days` | Days it runs. An empty list means every day. | same as other reminders |
| `start_date` | First day. | required, `YYYY-MM-DD` |
| `end_date` | Last day. | optional |
| `mantra_track` | `/mp3/NNNN.mp3` on the SD card, played once per repetition. 0 means silent. | 1–9999, default 86 (OM) |
| `duration_min` | Session length. | 1–120, default 10 |
| `picture` | `muladhara`, `svadhisthana`, `manipura`, `anahata`, `vishuddha`, `ajna` or `sahasrara`. Unknown names use `sahasrara`. | default `sahasrara` |
| `repeat` | Mantra repetitions, spread evenly over the session. | 1–1008, default 108 |
| `streak_days` | Days in a row to complete it. 0 means it never ends. | 0–365, default 21 |

There can be up to 8 items.

A config without `sadhana` (for example one from the mobile app) leaves the board's sadhana and streaks as they are.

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

- **When it starts.** At `time`, on a scheduled day, from `start_date` until `end_date` or completion, the session starts straight away, with no alert face or card.
- **Session screen** (`display_show_sadhana`):
  - the picture, with clear space round it;
  - "DAY n / streak_days" at the top;
  - the label above the symbol;
  - "count / repeat" below the symbol;
  - a lavender ring that fills over `duration_min`.
- **Mantra.** Repetition k starts at k × duration / repeat, and the mantra plays at each start.
  - One clip is allowed 4 s. If `repeat` does not fit, the board plays as many as fit and logs it.
  - The Console warns about this too.
- **When the session ends.**
  - It ends by itself after `duration_min`. The day counts, the reminder is acknowledged, and the Joy face says "Day 3 of 40" or, on the last day, "Sadhana done!".
  - Ending it early (app or Console Stop, which is `REMINDER:ACK`) does not count the day. The Rest face says "Ended early".
- **Streak.**
  - The streak counts scheduled days done in a row. If a scheduled day passes without a full session, the streak goes back to 0 and the next session is Day 1.
  - When the streak reaches `streak_days`, the sadhana is complete and is no longer scheduled.
  - Raising `streak_days` above the current streak opens it again.
- **Stored progress.** Progress is kept in NVS (namespace `sadhana`, one record per item, matched by `id`). It survives restarts and config changes.
- **Home screen.** The pill shows the label with the Meditation icon, in lavender.
- **Same rules as other reminders.** DND skips it. During a Pomodoro it waits in the queue. It is held during OTA or audio upload and starts again from the beginning afterwards.

## Commands (serial `FROST BLE …` or BLE)

| Command | Effect |
| --- | --- |
| `SADHANA:START` | Start the first enabled sadhana now. |
| `SADHANA:START:<n>` | Start item n (from 0) now. |
| `REMINDER:ACK` | End the session (does not count the day). |
| `SADHANA:RESET` | Clear every streak and days-done count. |

The Console's Board tab has Start Sadhana, Stop and Reset streaks.

## Code

| File | What it does |
| --- | --- |
| `main/reminder_types.hpp` | `SadhanaItem`, `SadhanaConfig`, `sadhana_repeats()` |
| `main/config_parser.cpp` | `parse_sadhana_config()` |
| `main/reminder_engine.cpp` | `update_sadhana()`, next reminder, `reminder_engine_start_sadhana_now()` |
| `main/sadhana.cpp` | streak and days done in NVS |
| `main/aura_ui.cpp` | `Phase::SADHANA`: timing, mantra repetitions, end |
| `main/display.cpp` | `display_show_sadhana()` |
| `main/main.cpp` | counts the day when the session ends; `SADHANA:START` / `SADHANA:RESET` |

The pictures are the 7 chakra pictures in `main/images/chakra_*.h`. More pictures, for example ones made in the animation portal, need an entry in `SADHANA_PICTURE_COUNT` and `CHAKRA_ASSETS`, or a list of their own.
