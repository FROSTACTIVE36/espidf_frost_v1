# Firmware status dashboard

## Live console on your PC

```
pip install pyserial                      # once; already present in the ESP-IDF Python env
pip install bleak                         # optional: Reminders > Firmware lock checks over Bluetooth
python tools/dashboard/server.py          # open http://127.0.0.1:8765
python tools/dashboard/server.py --board-port COM8 --monitor
python tools/dashboard/install_hooks.py   # once: prompt history + checkpoints for Claude Code
```

| Tab | What it does |
|---|---|
| Status bar | Board status (disconnected, connected, busy, booting, running, service error, crashed), branch, sync with GitHub, uncommitted files. Refreshes every 2 s. |
| Board | ESP32 USB ports (CH343/CP210x/FTDI/native), live serial log, firmware state and service error parsed from the log, app version from the boot log, reset reasons and crashes. Attach or release the port, reset the board. |
| Versions | Firmware versions with their commits, features first added, bugs found and fixed; full commit list with a Revert button. |
| Features, Bugs & tests, Code | The same data as the online dashboard, rebuilt whenever HEAD or features.json changes. |
| Changes & GitHub | Uncommitted files, commit all, fetch, push the current branch with your own git login. |
| Prompts & checkpoints | Every Claude Code prompt with a snapshot of the files before it, and a Restore button. Manual checkpoints too. |
| JSON files | Latest JSON files in the repo (generated data, configs, build/*.json), newest first. |
| App: Simulate | Runs the web app's own Bluetooth code (`web/app_clients.js`, made from the app's repository by `build_app_clients.mjs`) against a simulated Aura (`web/aura_sim.js`) or the real board over Bluetooth or USB. Shows what the user would see, every message on the link, the JSON that arrived, and checks linked to requirements for each app version. |
| App: Requirements, Feature parity, Roadmap, Bugs | The app's lists (`app_requirements.json`, `app_roadmap.json`, `app_bugs.json`). Edits made in the console are saved beside them in `app_<list>_changes.json`; commit those files to share them. What comes from the private Android repository is in `app_private.json`, which is not in git because this repository is public: do not copy it into the shared files. |
| App: JSON files | Configurations kept in `out/app_json`: what Aura would do with each one, a comparison of two, and a button that opens one in the simulator. |
| App: Overview, Versions, Activity | Progress, branches, pull requests, checks and weekly changes. The app's repository is read from GitHub without signing in (60 reads an hour), the firmware's commits from this checkout. |
| App: Compatibility | Tries each app version in `web/app_clients.js` with the simulated firmware on main and Frost_Spiritual. |
| Voices | Spoken prompts for the DFPlayer SD card: en-IN female voices from Google Cloud Text-to-Speech, Listen, an editable phrase per reminder (`voice_phrases.json`), Build voice pack (`NN/NNN.mp3` + README into a zip under `out/voice_packs/` and the SD card), Play on board (`VOICE:PLAY`) and Use this voice on board (`VOICE:SET`). Needs `GOOGLE_TTS_API_KEY` in the environment (setup steps on the tab and in `main/FROST_Firmware_README.txt` 2a); ffmpeg on PATH adds 300 ms lead-in and levels loudness. Audio cache in `voice_cache/` (gitignored). |

The server listens on 127.0.0.1 only and every button needs a token that only
its own page has. Commit, revert and restore save a checkpoint first.
Checkpoints are commits under `refs/frost-checkpoints/` and never move your
branch. Prompt history stays on your PC in `tools/dashboard/.history/`.
Close the serial monitor (Release port) before `idf.py flash`.

Put feature and bug ids in commit messages (`FR-AUD-01: ... fixes BUG-01`) and set
`fixed_in` on a bug in features.json to map it to a version.

## Data generator

`generate.py` builds the data behind the FROST Aura firmware status dashboard.
It needs only Python 3 and git.

```
python tools/dashboard/generate.py --ref origin/main
```

It writes six JSON files to `tools/dashboard/out/` (git-ignored):

| File | What it holds | Where it comes from |
|---|---|---|
| `summary.json` | Firmware version, ESP-IDF version, commit and code totals, test and CI counts | git + source tree |
| `commits.json` | Every commit with first-party lines added/removed, code size after it, firmware version and tag | git history |
| `modules.json` | Per-file lines, code, comments, functions (approx.), log calls, TODOs, commits, churn, linked features | source tree + git |
| `features.json` | Each feature/requirement with status, test level, open bugs, TODO and `@req` tags found in code | `features.json` manifest + source scan |
| `issues.json` | Known bugs with severity and status | manifest |
| `tests.json` | Test runs (bench hardware for now) | manifest |

First-party code means `main/**/*.cpp|hpp|c|h` without `main/images/` (generated
image headers) and without `components/`.

## Keeping it current

* Facts from git and the code update themselves every run.
* Status, bugs and test results are curated in `features.json`. Change that file in
  the same PR as the work it describes.

## Requirement tags

Feature ids double as requirement tags (`FR-REM-02`, `NFR-SEC-01`, ...). Put a
comment next to the code that implements a requirement:

```cpp
// @req FR-REM-02
```

The generator counts tags per feature and lists unknown tags in `summary.json`,
so coverage shows up on the dashboard as tags are added.

## Animation portal (master copy)

`web/portal.html` is the master copy of the FROST Aura animation portal, served at `/portal` (Automate > Animation portal) with its data from `portal.py`. It previews the reminder cards, faces and chakra screens from the firmware's own files, as the firmware draws them, and writes new card pictures and faces back into the firmware. See `docs/ANIMATION_PORTAL.md`. The old claude.ai artifact is no longer the source and is not copied back.
