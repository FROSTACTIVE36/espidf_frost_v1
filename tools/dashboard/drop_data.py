"""FROST Drop requirements for the console's Drop section (web/drop.html).

The list lives in drop_requirements.json next to this file. Git ignores it, because Drop is unreleased
and this repository is public. Each save keeps the previous file in out/drop_requirements_backups.

More tabs can come from the folder drop_private, which git ignores for the same reason. Its extension.py has:
  TABS = [(id, label, file)]   the tabs, each a page in that folder
  act(body)                    answers POST /api/act/config_drop_private
"""
import importlib.util
import json
import os
import re
import shutil
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
DETAILS = os.path.join(HERE, "drop_private.json")
PRIVATE = os.path.join(HERE, "drop_private")
PRIVATE_TYPES = {".html": "text/html", ".js": "text/javascript"}
REQS = os.path.join(HERE, "drop_requirements.json")
BACKUPS = os.path.join(HERE, "out", "drop_requirements_backups")
SOURCES = ("raj", "draft", "confirmed")
STATUSES = ("Not started", "Designed", "In progress", "Done", "Verified", "Dropped")
PRIORITIES = ("", "Must", "Should", "Could")
_lock = threading.Lock()


def _load_extension():
    path = os.path.join(PRIVATE, "extension.py")
    if not os.path.exists(path):
        return None
    try:
        spec = importlib.util.spec_from_file_location("drop_private_extension", path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module
    except Exception as exc:  # a fault there must not stop the console
        print(f"drop_private/extension.py could not be loaded: {exc}")
        return None


_extension = _load_extension()


def private_file(name):
    """A page or script of the private folder: (text, content type), or None."""
    kind = PRIVATE_TYPES.get(os.path.splitext(name)[1])
    if not _extension or not kind or not re.fullmatch(r"[a-z0-9_]+\.[a-z]+", name):
        return None
    try:
        with open(os.path.join(PRIVATE, name), encoding="utf-8") as fh:
            return fh.read(), kind
    except FileNotFoundError:
        return None


def private_act(body):
    if not _extension:
        raise ValueError("The folder drop_private is not on this PC")
    return _extension.act(body)


def _load(path):
    try:
        with open(path, encoding="utf-8") as fh:
            return json.load(fh)
    except FileNotFoundError:
        return None


def read():
    """What the page needs. None means that the file is not on this PC."""
    return {"details": _load(DETAILS), "requirements": _load(REQS),
            "tabs": [{"id": i, "label": label, "file": f} for i, label, f in (_extension.TABS if _extension else [])],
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
