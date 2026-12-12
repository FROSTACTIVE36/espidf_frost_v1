#!/usr/bin/env python3
"""
Cut a VLW smooth font array (main/images/<name>.h) down to the characters the firmware draws.

Glyph records and bitmaps of the kept characters are copied byte for byte, so text looks the
same; only characters outside the set are dropped. The original file is kept as <name>.full.h
the first time (not compiled), and the cut-down array is written back to <name>.h.

    python tools/subset_vlw.py            # applies the FROST set below
"""
import os
import re

HERE = os.path.dirname(os.path.abspath(__file__))
IMAGES = os.path.join(HERE, "..", "main", "images")


def latin_and_punctuation(cp):
    # ASCII, Latin-1 accents (e, n, u with marks) and typographic punctuation the phone keyboard
    # inserts in names (curly quotes, dashes, ellipsis, bullet, euro, TM).
    return cp <= 0xFF or 0x2010 <= cp <= 0x20FF or cp == 0x2122


FONTS = {
    # font: the error code "E%02u" and the Pomodoro timer "%02lu:%02lu" only
    "font": lambda cp: chr(cp) in "E0123456789: ",
    "font_regular": latin_and_punctuation,
    "font_small": latin_and_punctuation,
}


def parse(text, name):
    start = text.index("{", text.index(f"{name}[]"))
    end = text.index("}", start)
    data = bytes(int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", text[start:end]))
    return text[:start], data, text[end:]


def be(b, i):
    return int.from_bytes(b[i:i + 4], "big")


def subset(data, keep):
    count = be(data, 0)
    header = data[4:24]
    recs = [data[24 + 28 * k:24 + 28 * (k + 1)] for k in range(count)]
    off = 24 + 28 * count
    bitmaps = []
    for r in recs:
        size = be(r, 4) * be(r, 8)
        bitmaps.append(data[off:off + size])
        off += size
    tail = data[off:]   # font name strings
    # LovyanGFX sets the line height (maxAscent + maxDescent) from every glyph in the font, and
    # text datums such as middle_center use it: keep the glyphs with the largest ascent and
    # descent so the cut-down font places text exactly where the full one did. Same filter as
    # VLWfont::loadFont: only 0x21-0x9F (not 0x7F) and above 0xFF count, never 0x3000.
    def s32(r, i):
        v = be(r, i)
        return v - (1 << 32) if v & 0x80000000 else v
    def counted(cp):
        return cp != 0x3000 and (cp > 0xFF or (0x20 < cp < 0xA0 and cp != 0x7F))
    extremes = set()
    for metric in (lambda r: s32(r, 16), lambda r: be(r, 4) - s32(r, 16)):
        best = max((metric(r) for r in recs if counted(be(r, 0))), default=None)
        ties = [r for r in recs if counted(be(r, 0)) and metric(r) == best]
        if not any(keep(be(r, 0)) for r in ties):   # one extra glyph, the smallest, is enough
            extremes.add(be(min(ties, key=lambda r: be(r, 4) * be(r, 8)), 0))
    kept = [(r, bm) for r, bm in zip(recs, bitmaps) if keep(be(r, 0)) or be(r, 0) in extremes]
    out = len(kept).to_bytes(4, "big") + header + b"".join(r for r, _ in kept) + b"".join(bm for _, bm in kept) + tail
    return out, count, len(kept)


def c_bytes(data):
    return "\n".join(", ".join(f"0x{b:02X}" for b in data[i:i + 16]) + ("," if i + 16 < len(data) else "")
                     for i in range(0, len(data), 16))


def main():
    for name, keep in FONTS.items():
        path = os.path.join(IMAGES, f"{name}.h")
        full = os.path.join(IMAGES, f"{name}.full.h")
        if not os.path.exists(full):
            os.replace(path, full)
        text = open(full, encoding="utf-8", errors="replace").read()
        before, data, after = parse(text, name)
        out, n_all, n_kept = subset(data, keep)
        note = (f"// {name}: cut down by tools/subset_vlw.py from {name}.full.h "
                f"({n_kept} of {n_all} characters, {len(data)} -> {len(out)} bytes).\n")
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(note + before + "{\n" + c_bytes(out) + "\n" + after)
        print(f"{name:14s} {n_all} -> {n_kept} characters, {len(data)} -> {len(out)} bytes")


if __name__ == "__main__":
    main()
