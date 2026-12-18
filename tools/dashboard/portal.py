"""Data for the Animation portal (web/portal.html, served at /portal).

The portal previews the screens exactly as the firmware draws them, from the
firmware's own files, and puts new designs back into those same files:

    reminder cards   main/assets/cards/card_*.png        (240x240 PNG, EMBED_FILES in main/CMakeLists.txt,
                                                          drawn by aura_draw_card() in main/aura_face.cpp)
    faces            main/assets/aura_live.json          (EMBED_TXTFILES; written by anim.save_to_repo)
    chakra pictures  main/images/chakra_*.h              (RGB565 240x240 arrays, Frost_Spiritual only;
                                                          tools/compress_display_assets.py -> display_assets_z.h)

Two firmware checkouts are known: "aura" is the one the Console builds (checkpoint.firmware_root), and
"spiritual" is the sibling frost_spiritual folder (branch Frost_Spiritual), when it exists.
"""

import base64
import json
import os
import re
import shutil
import struct
import time

CARD_DIR = os.path.join("main", "assets", "cards")
LIVE_PATH = os.path.join("main", "assets", "aura_live.json")
IMAGE_DIR = os.path.join("main", "images")
CARD_RX = re.compile(r"card_[a-z0-9_]{1,24}\.png")
IMAGE_RX = re.compile(r"[a-z0-9_]{1,40}")
PNG_SIG = b"\x89PNG\r\n\x1a\n"
SIZE = 240

# Requirement / feature IDs (tools/dashboard/features.json) the portal shows next to each screen.
FEATURE_IDS = ["FR-UI-04", "FR-UI-05", "FR-REM-03", "FR-DSP-03", "FR-UI-01", "FR-UI-02", "FR-UI-03", "FR-UI-09",
               "FR-SYS-04", "FR-DSP-01", "FR-UI-06", "FR-DSP-05"]


def roots(aura_root):
    """{"aura": path, "spiritual": path or None}."""
    out = {"aura": os.path.abspath(aura_root), "spiritual": None}
    sib = os.path.join(os.path.dirname(os.path.abspath(aura_root)), "frost_spiritual")
    if os.path.exists(os.path.join(sib, "main", "CMakeLists.txt")) and os.path.abspath(sib) != out["aura"]:
        out["spiritual"] = sib
    return out


def _root(aura_root, which):
    r = roots(aura_root).get(which or "aura")
    if not r:
        raise ValueError(f"No firmware folder for {which!r}")
    return r


def _branch(path):
    try:
        with open(os.path.join(path, ".git"), encoding="utf-8") as fh:   # a worktree: "gitdir: ..."
            gitdir = fh.read().split(":", 1)[1].strip()
    except (OSError, IndexError):
        gitdir = os.path.join(path, ".git")
    try:
        with open(os.path.join(gitdir, "HEAD"), encoding="utf-8") as fh:
            head = fh.read().strip()
        return head.rsplit("/", 1)[-1] if head.startswith("ref:") else head[:7]
    except OSError:
        return None


def info(aura_root, features_path):
    """Everything the portal needs at load: folders, branches, card files, faces, chakra pictures, feature names."""
    out = {"roots": {}, "features": {}}
    for which, path in roots(aura_root).items():
        if not path:
            continue
        cards_dir = os.path.join(path, CARD_DIR)
        cards = sorted(f for f in os.listdir(cards_dir) if CARD_RX.fullmatch(f)) if os.path.isdir(cards_dir) else []
        img_dir = os.path.join(path, IMAGE_DIR)
        chakra = sorted(f[:-2] for f in os.listdir(img_dir) if f.startswith("chakra_") and f.endswith(".h")) \
            if os.path.isdir(img_dir) else []
        live = None
        try:
            with open(os.path.join(path, LIVE_PATH), encoding="utf-8") as fh:
                live = json.load(fh)
        except (OSError, ValueError):
            pass
        out["roots"][which] = {"path": path, "branch": _branch(path), "cards": cards, "chakra": chakra, "live": live}
    try:
        with open(features_path, encoding="utf-8") as fh:
            feats = json.load(fh).get("features", [])
        for f in feats:
            if f.get("id") in FEATURE_IDS:
                out["features"][f["id"]] = {"name": f.get("name", ""), "status": f.get("status", "")}
    except (OSError, ValueError):
        pass
    return out


def card_png(aura_root, which, name):
    if not CARD_RX.fullmatch(name or ""):
        raise ValueError("Bad card file name")
    with open(os.path.join(_root(aura_root, which), CARD_DIR, name), "rb") as fh:
        return fh.read()


def rgb565(aura_root, which, name):
    """A 240x240 RGB565 array from main/images/<name>.h, as little-endian bytes (115200)."""
    if not IMAGE_RX.fullmatch(name or ""):
        raise ValueError("Bad image name")
    with open(os.path.join(_root(aura_root, which), IMAGE_DIR, name + ".h"), encoding="utf-8", errors="replace") as fh:
        text = fh.read()
    start = text.index("{", text.index(name + "_data"))
    body = re.sub(r"//[^\n]*|/\*.*?\*/", "", text[start + 1:text.index("};", start)], flags=re.S)
    vals = [int(v, 16) for v in re.findall(r"0x[0-9A-Fa-f]{1,4}", body)]
    if len(vals) != SIZE * SIZE:
        raise ValueError(f"{name}: {len(vals)} pixels, expected {SIZE * SIZE}")
    return struct.pack("<%dH" % len(vals), *vals)


def _png_size(data):
    if not data.startswith(PNG_SIG) or data[12:16] != b"IHDR":
        raise ValueError("Not a PNG file")
    return struct.unpack(">II", data[16:24])


def save_card(aura_root, which, name, png_b64, backup_dir):
    """Write a new card picture into the firmware (main/assets/cards/<name>), keeping the old one in backup_dir."""
    if not CARD_RX.fullmatch(name or ""):
        raise ValueError("Bad card file name")
    data = base64.b64decode(png_b64 or "", validate=True)
    w, h = _png_size(data)
    if (w, h) != (SIZE, SIZE):
        raise ValueError(f"The picture is {w}x{h}; card pictures must be {SIZE}x{SIZE}")
    if len(data) > 200 * 1024:
        raise ValueError(f"The picture is {len(data) // 1024} KB; keep card pictures under 200 KB (they are built into the firmware)")
    root = _root(aura_root, which)
    path = os.path.join(root, CARD_DIR, name)
    if not os.path.exists(path):
        raise ValueError(f"{name} is not one of the firmware's card pictures (main/assets/cards); new cards need code too")
    os.makedirs(backup_dir, exist_ok=True)
    kept = os.path.join(backup_dir, f"{time.strftime('%Y%m%d-%H%M%S')}_{which}_{name}")
    shutil.copy2(path, kept)
    with open(path, "wb") as fh:
        fh.write(data)
    rel = os.path.join(CARD_DIR, name).replace("\\", "/")
    return (f"Saved {rel} in {os.path.basename(root)} ({len(data) // 1024} KB; the old picture is kept in "
            f"tools/dashboard/out/portal_backups/{os.path.basename(kept)}). It is built into the firmware at the next "
            "build and flash; commit it from Changes & GitHub.")
