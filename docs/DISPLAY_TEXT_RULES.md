# Display text rules

The Aura screen is round, 240 x 240 px, and text near the edge gets cut off. These rules apply to every screen, card and picture, including new ones made in the Animation portal.

## Rules

1. **Short text.** Use as few words as the screen needs: "Lift to begin", not "Lift and return the bottle to begin". Leave the explanation to the docs, the app or a voice prompt.
2. **Text in the island, not on the picture.** Status and instructions go in a small black pill at the bottom of the screen, the same look as the action-log island. Only a title or label goes on the picture itself, in the clear space above it.
3. **Inside the circle.** Every text box must sit at least 6 px inside the round edge. The Sadhana island also stays inside the session ring.
4. **Check before you build.** Run the text-fit check for any new or changed text, screen or picture:

   ```
   python tools/text_fit_check.py
   ```

   It measures each string with the board's own fonts and fails if anything runs off. When you add a screen, add its strings to the `screens()` table in the script, or read them from the source like the Sadhana texts.
5. **Check on the board.** The firmware logs `TEXT_FIT_WARN "<text>" at x= y= (w x h px) runs off the round screen` once for any text box outside the circle. After flashing, run the new screen and search the serial log for `TEXT_FIT_WARN`. A new screen's text should be drawn with `draw_text_checked()` (display.cpp) so it is checked too.

## How much fits

font_small is about 8 px per character. The widths below are inside the 6 px margin:

| Place | Height | Width | About |
|---|---|---|---|
| Top line (baseline 27) | 11 px text | 92 px | 11 characters |
| Label above the picture (baseline 46) | 11 px text | 140 px | 17 characters |
| Island, one line (y 182 to 210) | 28 px pill | 148 px pill, 124 px text | 15 characters |
| Island, two lines (y 166 to 210) | 44 px pill | 158 px pill, 134 px text | 16 characters |
| Face caption (baseline 206) | 9 pt bold | 136 px, scaled down to fit | 14 characters |

## Sadhana screens

| Screen | Top | Island |
|---|---|---|
| Ready, bottle on the dock | DAY 2/21 | Lift to begin / 4 missed |
| Ready, bottle lifted | DAY 2/21 | Dock to begin / 4 missed |
| Session | DAY 2/21 | 23 / 108 |
| Paused | DAY 2/21 | Paused / Dock to resume |
| Missed (face) | | Missed today (caption) |
| Ended early (face) | | Ended early (caption) |

The island texts are the `SADHANA_TEXT_*` constants in `main/aura_ui.cpp`, and the check reads them from there.

## Pomodoro screens

| Screen | Heading | Island |
|---|---|---|
| Focus lap ready, bottle on the dock | FOCUS | Lift to start |
| Focus lap ready, bottle lifted or not there | FOCUS | Dock to start |
| Focus or break running | FOCUS / BREAK | (none) |
| Paused, bottle off the dock | PAUSED | Dock bottle |

The island texts are the `POMODORO_TEXT_*` constants in `main/pomodoro.cpp` (FR-POM-05, FR-POM-06), and the check reads them from there. The Sadhana screens exist in the Frost_Spiritual build only; the check skips them where they are not in the source.
