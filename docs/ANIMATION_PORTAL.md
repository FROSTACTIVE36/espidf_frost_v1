# FROST Aura animation portal

The portal is the Console's **Automate > Animation portal** tab (`http://127.0.0.1:8765/portal`).
It does two things:

1. **Preview** the screens the firmware draws today, read from the firmware's own files and drawn with the
   firmware's positions, colours and rules.
2. **Put designs into the code**: a new picture or face set chosen here is written into the same firmware file
   the board is built from. It reaches the board at the next build and flash.

Later it will also **generate pictures** (a disabled "Generate picture" step is already in place). Generated
pictures will go into the firmware the same way as a picked PNG.

Files: `tools/dashboard/web/portal.html` (the page), `tools/dashboard/portal.py` (its data), routes in
`tools/dashboard/server.py`.

## Firmware folder

The selector at the top picks which checkout the portal reads and writes:

| Choice | Folder | Branch |
| --- | --- | --- |
| aura | the Console's firmware folder (`FROST_FIRMWARE_DIR`, `out/firmware_dir.txt`, or the sibling `aura_code`) | Aura_Code |
| spiritual | the sibling `frost_spiritual` folder, when it exists | Frost_Spiritual |

`/portal?root=spiritual` opens it on the second folder.

## What it shows and where each piece lives

| Screen | File in the firmware | Drawn by | Requirement |
| --- | --- | --- | --- |
| Reminder cards (10) | `main/assets/cards/card_*.png` (240 × 240, picture only; hydration has 5 fill levels `card_hydration_{0,25,50,75,100}.png`), listed in `main/CMakeLists.txt` EMBED_FILES | `aura_draw_card()` in `main/aura_face.cpp`: status ring (r 113), title (`CARDS[]`, FreeSansBold 12 fitted to 160 px, baseline 203), up to 10 dots on an arc (r 104) | FR-UI-04, FR-UI-05, FR-REM-03 |
| Faces (20 expressions) | `main/assets/aura_live.json` (schema `frost.aura.anim`), fallback `POSES` in `main/aura_face.cpp` | `draw_face_core()` / `draw_eye()` in `main/aura_face.cpp`; chosen by `face()` in `main/aura_ui.cpp` | FR-DSP-03, FR-UI-09 |
| Face captions | `caption_for()` in `main/aura_ui.cpp` | `draw_face_caption()` in `main/display.cpp` | FR-UI-01 |
| Chakra screens (Frost_Spiritual) | `main/images/chakra_*.h` (RGB565), packed into `main/images/display_assets_z.h` | `display_show_chakra()`, `display_show_chakra_rest()` in `main/display.cpp` | none yet (temporary habit) |
| Everything else (home, clock, pill, Good morning, calibration) | firmware code | `main/display.cpp` | shown live from the board (screen mirror) |

Each face carries a badge: **UI** (used by reminder and idle screens) or **demo** (only in the Demo gallery:
`ask`, `lookup`, `peek`).

The card previews use the Demo gallery's sample numbers (`main/demo_mode.cpp`). Done, planned, missed, water
level, hours since a drink and the title can be changed per card to see the ring colours and dots. The ring
thresholds are the `dsp.ring_*` tuning defaults (orange at 1 miss or 2 h, red at 2 misses or 5 h).

Browser fonts differ a little from the board's (FreeSansBold on the board, Arial Bold in the preview), so text
widths can be a few pixels off. The **Live from the board** panel shows the real thing.

## Design → code

| Design | How it gets into the firmware |
| --- | --- |
| Card picture | Cards → pick a card → *Try a new picture* (must be 240 × 240 PNG, under 200 KB) → preview with the firmware's ring, title and dots → *Save picture to firmware*. It writes `main/assets/cards/<file>` in the chosen folder; the old file is kept in `tools/dashboard/out/portal_backups/`. Only replaces an existing card file: a new card type needs code too. |
| Faces | Design → code → *Load faces from a file* (frost-anim.json) → the Faces grid previews the file → *Send to board* (test, no flash) or *Save faces to firmware* (writes `main/assets/aura_live.json`, same as before). |
| Full-screen picture (chakra, backgrounds) | Make `main/images/<name>.h`, run `python tools/compress_display_assets.py`, build. (Not from the portal yet.) |
| Card title, captions | Code change (`CARDS[]`, `caption_for()`). |
| Generate picture | Coming later: generate here, preview with the overlays, then save through the same card or full-screen path. |

Then **Build & flash** and **Changes & GitHub** in the Console.

## API (portal.py)

| Route | Answer |
| --- | --- |
| `GET /api/portal/info` | folders, branches, card files, chakra pictures, each folder's `aura_live.json`, names of the requirement IDs above |
| `GET /api/portal/card?root=&name=card_x.png` | the card PNG |
| `GET /api/portal/rgb565?root=&name=chakra_x` | 240 × 240 little-endian RGB565 from `main/images/<name>.h` |
| `POST /api/act/portal_card_save` `{root, name, png}` | writes a card picture (base64 PNG), keeps a backup |

Faces use the existing `anim_load`, `anim_save`, `anim_send`, `anim_play` actions; the live panel uses `/api/mirror`.

## What was removed (2026-12-18)

The old portal (969 KB) had a design simulator, editions, a display-schema editor, a snapshot of the
traceability table from November, flow diagrams and keyframe export. None of them matched the firmware any
more, so they were taken out. The old page and the audit are in `bench_backups/portal_20261218/`.
