#!/usr/bin/env python3
"""Text-fit check for the round 240 x 240 screen (docs/DISPLAY_TEXT_RULES.md).

Every text box must lie inside the circle, TEXT_MARGIN px in from the edge; island pills
must lie inside their limit (the Sadhana island stays inside the session ring). Widths come
from the board's own VLW fonts in main/images, and the Sadhana island texts and chakra names
are read from the firmware source, so a longer string there fails this check.

Run before every build that adds or changes a screen, and for every new picture or screen
made in the Animation portal:

    python tools/text_fit_check.py          # exit 1 if anything overflows

To check a new string, add a line to SCREENS (or to the source tables it reads).
"""
import math
import pathlib
import re
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
MAIN = ROOT / "main"
CX = CY = 119.5
RADIUS = 120.0
TEXT_MARGIN = 6.0          # text: 6 px in from the glass edge
ISLAND_MARGIN = 4.0        # action-log island pill: 4 px in
SADHANA_ISLAND_LIMIT = 111.0   # Sadhana island: inside the session ring (114 +- 2.5)


def load_font(name):
    """VLW font from main/images/<name>.h: (ascent, descent, {codepoint: xAdvance})."""
    text = (MAIN / "images" / f"{name}.h").read_text(encoding="utf-8")
    data = bytes(int(h, 16) for h in re.findall(r"0x([0-9A-Fa-f]{2})", text[text.index("{"):]))
    count, _version, size, _pad, ascent, descent = struct.unpack(">6i", data[:24])
    adv = {}
    for i in range(count):
        cp, _h, _w, x_adv, _dy, _dx, _p = struct.unpack(">7i", data[24 + 28 * i:52 + 28 * i])
        adv[cp] = x_adv
    return {"name": name, "ascent": ascent, "descent": descent, "adv": adv, "space": size // 3}


FONTS = {n: load_font(n) for n in ("font_small", "font_regular", "home_font_pill", "home_font_clock", "font")
         if (MAIN / "images" / f"{n}.h").exists()}


def width(font, s, spacing=0):
    f = FONTS[font]
    return sum(f["adv"].get(ord(c), f["space"]) for c in s) + spacing * max(0, len(s) - 1)


def spaced_width(font, s, max_w):
    """chakra_spaced(): letter spacing 2, cut down to 0 to fit max_w (the text itself is not shrunk)."""
    sp = 2
    while sp > 0 and width(font, s, sp) > max_w:
        sp -= 1
    return width(font, s, sp)


def inside(points, limit):
    return all(math.hypot(x - CX, y - CY) <= limit for x, y in points)


def text_box(font, s, x_center, baseline, w=None):
    f = FONTS[font]
    w = width(font, s) if w is None else w
    left, top, bottom = x_center - w / 2, baseline - f["ascent"], baseline + f["descent"]
    return w, [(left, top), (left + w, top), (left, bottom), (left + w, bottom)]


def pill_fits(w, h, bottom, limit):
    """Rounded pill (corner radius h/2): its end caps must lie inside the limit circle."""
    r = h / 2
    yc = bottom - r
    a = max(0.0, w / 2 - r)
    return math.hypot(a, yc - CY) + r <= limit


def source_strings(path, pattern):
    return re.findall(pattern, (MAIN / path).read_text(encoding="utf-8"))


def screens():
    out = []   # (screen, text, kind, detail)
    # Sadhana top line: "DAY d/N" spaced in font_small at baseline 27, at most 92 px; the firmware
    # drops "DAY " when it is wider.
    for s in ("DAY 21/21", "DAY 40/40", "DAY 99/99", "365/365"):
        out.append(("Sadhana top", s, "spaced", ("font_small", 27, 92)))
    out.append(("Sadhana label", "label cut to 140 px", "box", ("font_small", 46, 140)))
    # Island text: one or two lines of font_small in a pill, bottom y 210, as wide as its text + 24.
    # Read from the source, so a longer string there fails here. Sadhana is in the Spiritual build only.
    texts = dict(source_strings("aura_ui.cpp", r'constexpr const char\* (SADHANA_TEXT_\w+) = "([^"]*)"'))
    if texts:
        if len(texts) < 4:
            print("FAIL: expected 4 SADHANA_TEXT_* strings in main/aura_ui.cpp")
            sys.exit(1)
        pairs = [(texts["SADHANA_TEXT_LIFT"], "99 missed"), (texts["SADHANA_TEXT_DOCK"], "99 missed"),
                 (texts["SADHANA_TEXT_PAUSED"], texts["SADHANA_TEXT_RESUME"]), ("1008 / 1008", None)]
        for l1, l2 in pairs:
            out.append(("Sadhana island", l1 + (" / " + l2 if l2 else ""), "island", (l1, l2)))
    pom = dict(source_strings("pomodoro.cpp", r'constexpr const char\* (POMODORO_TEXT_\w+) = "([^"]*)"'))
    if len(pom) < 4:
        print("FAIL: expected 4 POMODORO_TEXT_* strings in main/pomodoro.cpp")
        sys.exit(1)
    # Pomodoro: one-line island; "PAUSED" replaces the FOCUS / BREAK heading.
    for l1 in (pom["POMODORO_TEXT_LIFT"], pom["POMODORO_TEXT_DOCK"], pom["POMODORO_TEXT_RESUME"]):
        out.append(("Pomodoro island", l1, "island", (l1, None)))
    # Pomodoro screen: heading in font_regular centred at y 45; timer in font centred at the default
    # counter place (120, 150); the one-line island (top y 182) must stay below the timer.
    for h in ("FOCUS", "BREAK", pom["POMODORO_TEXT_PAUSED"]):
        out.append(("Pomodoro heading", h, "middle", ("font_regular", 45)))
    if "font" in FONTS:
        out.append(("Pomodoro timer", "25:00", "middle", ("font", 150)))
        out.append(("Pomodoro timer", "25:00 above island", "above", ("font", 150, 182)))
    # Chakra screen: names spaced (max 140) at baseline 42, mantra in home_font_pill at 216.
    names = re.search(r"CHAKRA_NAMES\[CHAKRA_COUNT\] = \{([^}]*)\}", (MAIN / "display.cpp").read_text(encoding="utf-8"))
    for n in re.findall(r'"([^"]*)"', names.group(1)) if names else []:
        out.append(("Chakra name", n, "spaced", ("font_small", 42, 140)))
        out.append(("Chakra rest, next", n, "spaced", ("font_small", 198, 150)))
    out.append(("Chakra mantra", "LAM", "text", ("home_font_pill", 216)))
    out.append(("Chakra rest", "Rest", "text", ("font_regular", 78)))
    out.append(("Chakra rest", "9:59", "text", ("home_font_clock", 150)))
    out.append(("Chakra rest", "NEXT", "spaced", ("font_small", 180, 128)))
    # Face caption (FreeSansBold9pt, about 13 px up, 4 down): scaled to at most 136 px at baseline 206.
    out.append(("Face caption", "any caption, 136 px", "rawbox", (136, 206, 13, 4)))
    # Action-log island: 170 x 42 pill, bottom y 210 (one line).
    out.append(("Action-log island", "170 x 42 pill", "pill", (170, 42, 210, RADIUS - ISLAND_MARGIN)))
    return out


def check(item):
    screen, text, kind, d = item
    lim = RADIUS - TEXT_MARGIN
    if kind == "spaced":
        font, base, max_w = d
        w = spaced_width(font, text, max_w)
        _, pts = text_box(font, text, 120, base, w)
        return inside(pts, lim) and w <= max_w, f"{w} px (max {max_w}) at baseline {base}"
    if kind == "box":
        font, base, w = d
        _, pts = text_box(font, "", 120, base, w)
        return inside(pts, lim), f"{w} px at baseline {base}"
    if kind == "text":
        font, base = d
        w, pts = text_box(font, text, 120, base)
        return inside(pts, lim), f"{w} px at baseline {base}"
    if kind == "middle":
        font, yc = d
        f = FONTS[font]
        w, h = width(font, text), f["ascent"] + f["descent"]
        l, t = 120 - w / 2, yc - h / 2
        pts = [(l, t), (l + w, t), (l, t + h), (l + w, t + h)]
        return inside(pts, lim), f"{w} px, centred at y {yc}"
    if kind == "above":
        font, yc, island_top = d
        f = FONTS[font]
        bottom = yc + (f["ascent"] + f["descent"]) / 2
        return bottom <= island_top, f"timer bottom y {bottom:.0f}, island top y {island_top}"
    if kind == "rawbox":
        w, base, up, down = d
        l = 120 - w / 2
        pts = [(l, base - up), (l + w, base - up), (l, base + down), (l + w, base + down)]
        return inside(pts, lim), f"{w} px at baseline {base}"
    if kind == "pill":
        w, h, bottom, limit = d
        return pill_fits(w, h, bottom, limit), f"{w} x {h}, bottom {bottom}"
    if kind == "island":
        l1, l2 = d
        tw = max(width("font_small", l1), width("font_small", l2) if l2 else 0)
        w, h = max(64, tw + 24), (44 if l2 else 28)
        ok = pill_fits(w, h, 210, SADHANA_ISLAND_LIMIT)
        return ok, f"text {tw} px, pill {w} x {h}"
    raise ValueError(kind)


def main():
    bad = 0
    for item in screens():
        ok, info = check(item)
        bad += not ok
        print(f"{'ok  ' if ok else 'FAIL'}  {item[0]:<20} {item[1]!r:<32} {info}")
    print(f"\n{'All text fits the round screen.' if not bad else f'{bad} item(s) run off the screen: shorten them.'}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
