"""FROST Drop requirements for the console's Drop section (web/drop.html).

The list lives in drop_requirements.json next to this file. Git ignores it, because Drop is unreleased
and this repository is public. Each save keeps the previous file in out/drop_requirements_backups.
"""
import json
import os
import re
import shutil
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
DETAILS = os.path.join(HERE, "drop_private.json")
REQS = os.path.join(HERE, "drop_requirements.json")
BACKUPS = os.path.join(HERE, "out", "drop_requirements_backups")
SOURCES = ("raj", "draft", "confirmed")
STATUSES = ("Not started", "Designed", "In progress", "Done", "Verified", "Dropped")
PRIORITIES = ("", "Must", "Should", "Could")
_lock = threading.Lock()


def _load(path):
    try:
        with open(path, encoding="utf-8") as fh:
            return json.load(fh)
    except FileNotFoundError:
        return None


def read():
    """What the page needs. None means that the file is not on this PC."""
    return {"details": _load(DETAILS), "requirements": _load(REQS),
            "sources": SOURCES, "statuses": STATUSES, "priorities": PRIORITIES}


def _clean(fields):
    if not isinstance(fields, dict):
        raise ValueError("No requirement given")
    out = {k: str(fields.get(k) or "").strip() for k in ("text", "notes", "source", "status", "priority")}
    if not out["text"]:
        raise ValueError("Write the requirement first")
    if len(out["text"]) > 2000 or len(out["notes"]) > 4000:
        raise ValueError("The text is too long")
    for key, allowed in (("source", SOURCES), ("status", STATUSES), ("priority", PRIORITIES)):
        if out[key] not in allowed:
            raise ValueError(f"Unknown {key}: {out[key]}")
    return out


def save(rid, area, fields):
    """Change requirement `rid`, or add one to `area` when rid is empty."""
    new = _clean(fields)
    with _lock:
        data = _load(REQS)
        if data is None:
            raise ValueError("drop_requirements.json is not on this PC")
        items = data["items"]
        if rid:
            item = next((x for x in items if x["id"] == rid), None)
            if item is None:
                raise ValueError(f"Unknown requirement {rid}")
        else:
            if area not in data["areas"]:
                raise ValueError("Pick an area")
            used = [int(m.group(1)) for x in items if (m := re.fullmatch(rf"DR-{area}-(\d+)", x["id"]))]
            item = {"id": f"DR-{area}-{max(used, default=0) + 1:02d}", "area": area}
            items.append(item)
        item.update(new, updated=time.strftime("%Y-%m-%d"))
        os.makedirs(BACKUPS, exist_ok=True)
        shutil.copy2(REQS, os.path.join(BACKUPS, f"drop_requirements_{time.strftime('%Y%m%d_%H%M%S')}_{time.time_ns() % 10**6:06d}.json"))
        tmp = REQS + ".tmp"
        with open(tmp, "w", encoding="utf-8") as fh:
            json.dump(data, fh, ensure_ascii=False, indent=1)
        os.replace(tmp, REQS)
        return item
