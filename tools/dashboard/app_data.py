"""Data of the App section: its lists (requirements, bugs, roadmap), the JSON files kept for it, and the firmware's commits.

Each list comes with the repository as app_<list>.json. Changes made in the console go to app_<list>_changes.json,
so that pulling a newer list never conflicts with them. Commit those files to share the changes.
app_private.json holds what is known from the private Android repository. This repository is public, so that file is
not in git. It has { android_repo, compatibility, <list>: { about, items } }, and its items change or add to a list.
JSON files are kept in out/app_json, which is not in git.
"""
import datetime
import json
import os
import re
import subprocess
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
JSON_DIR = os.path.join(HERE, "out", "app_json")
PRIVATE = os.path.join(HERE, "app_private.json")
ANDROID_DIR = os.path.join(HERE, "out", "app_android.git")
ANDROID_KEEP_S = 10 * 60

APPS = ("Web", "Android", "iPhone", "Web and Android", "All")
STATUSES = ("none", "partial", "pr", "main", "checked")
# Fields of each list: a number is the longest text allowed, a tuple the allowed values, "date" a day or nothing,
# "requirements" a list of requirement ids. "required" fields cannot be empty, "defaults" fill in a new item.
LISTS = {
    "requirements": {
        "prefix": "APP",
        "fields": {"text": 600, "group": 60, "note": 2000, "priority": ("Must", "Should", "Could"), "web": STATUSES, "android": STATUSES, "ios": STATUSES},
        "required": ("text", "group"),
        "defaults": {"priority": "Should", "web": "none", "android": "none", "ios": "none", "firmware": [], "checks": []},
    },
    "bugs": {
        "prefix": "BUG",
        "fields": {"text": 200, "note": 2000, "app": APPS, "severity": ("High", "Medium", "Low"), "status": ("Open", "Fix in a pull request", "Fixed"), "owner": 80},
        "required": ("text",),
        "defaults": {"app": "Web", "severity": "Medium", "status": "Open", "owner": "", "checks": []},
    },
    "roadmap": {
        "prefix": "MS",
        "fields": {"text": 200, "note": 2000, "app": APPS, "stage": ("Now", "Next", "Later", "Done"), "date": "date", "requirements": "requirements"},
        "required": ("text",),
        "defaults": {"app": "All", "stage": "Later", "date": "", "requirements": []},
    },
}
FILE_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9 _.-]{0,59}")
WINDOWS_DEVICE = re.compile(r"(con|prn|aux|nul|com\d|lpt\d)(\..*)?", re.IGNORECASE)
_lock = threading.Lock()
_android_lock = threading.Lock()
_android = {"repo": None, "at": 0.0, "data": None}


def _write_json(path, data):
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8", newline="\n") as fh:
        json.dump(data, fh, indent=2, ensure_ascii=False)
        fh.write("\n")
    os.replace(tmp, path)


def _private():
    try:
        with open(PRIVATE, encoding="utf-8") as fh:
            return json.load(fh)
    except FileNotFoundError:
        return {}


def _shipped(name):
    """The list that comes with the console, with the private additions."""
    with open(os.path.join(HERE, f"app_{name}.json"), encoding="utf-8") as fh:
        data = json.load(fh)
    extra = _private().get(name, {})
    data["about"] = extra.get("about", data["about"])
    known = {item["id"]: item for item in data["items"]}
    for item in extra.get("items", []):
        if item["id"] in known:
            known[item["id"]].update(item)
        else:
            data["items"].append({"note": "", **LISTS[name]["defaults"], **item})
    return data


def _changes_path(name):
    return os.path.join(HERE, f"app_{name}_changes.json")


def _changes(name):
    # A damaged file raises: treating it as empty would let the next save wipe every change in it.
    try:
        with open(_changes_path(name), encoding="utf-8") as fh:
            return json.load(fh)
    except FileNotFoundError:
        return {}


def items(name):
    """A list with the console's changes applied: { about, items }."""
    data, changes = _shipped(name), _changes(name)
    known = {item["id"] for item in data["items"]}
    for item in data["items"]:
        item.update(changes.get(item["id"], {}))
    data["items"] += [{"id": item_id, "added": True, "note": "", **LISTS[name]["defaults"], **change} for item_id, change in changes.items() if item_id not in known]
    return data


def _clean(name, key, value):
    kind = LISTS[name]["fields"][key]
    if kind == "requirements":
        ids = value if isinstance(value, list) else re.split(r"[\s,]+", str(value or "").strip())
        ids = list(dict.fromkeys(str(i).upper() for i in ids if i))
        unknown = set(ids) - {item["id"] for item in items("requirements")["items"]}
        if unknown:
            raise ValueError(f"There is no requirement {', '.join(sorted(unknown))}")
        return ids
    if isinstance(kind, tuple):
        if value not in kind:
            raise ValueError(f"Unknown {key}")
        return value
    text = str(value or "").replace("\r\n", "\n").strip()
    if kind == "date":
        if text:
            datetime.date.fromisoformat(text)
        return text
    if len(text) > kind:
        raise ValueError(f"The {key} is too long ({kind} characters at most)")
    if key in LISTS[name]["required"] and not text:
        raise ValueError(f"The {key} is empty")
    return text


def _known_list(name):
    if name not in LISTS:
        raise ValueError("Unknown list")
    return name


def item_save(name, item_id, fields):
    """Change some fields of an item, or add one when item_id is None."""
    spec = LISTS[_known_list(name)]
    if not isinstance(fields, dict) or not fields or set(fields) - set(spec["fields"]):
        raise ValueError("Nothing to save, or an unknown field")
    fields = {key: _clean(name, key, value) for key, value in fields.items()}
    with _lock:
        changes = _changes(name)
        known = {item["id"] for item in _shipped(name)["items"]} | set(changes)
        if item_id is None:
            if any(not fields.get(key) for key in spec["required"]):
                raise ValueError(f"Fill in: {', '.join(spec['required'])}")
            number = 1
            while f"{spec['prefix']}-NEW-{number:02d}" in known:
                number += 1
            item_id = f"{spec['prefix']}-NEW-{number:02d}"
        elif item_id not in known:
            raise ValueError(f"There is no {item_id}")
        changes[item_id] = {**changes.get(item_id, {}), **fields, "updated": time.strftime("%Y-%m-%d %H:%M")}
        _write_json(_changes_path(name), changes)
    return {"ok": True, "id": item_id, "output": "Saved"}


def item_reset(name, item_id):
    """Drop the changes to an item. One that was added in the console is removed."""
    with _lock:
        changes = _changes(_known_list(name))
        if changes.pop(item_id, None) is None:
            raise ValueError("There are no changes to undo")
        _write_json(_changes_path(name), changes)
    return {"ok": True, "output": "Changes removed"}


def _commits(folder, *which):
    out = subprocess.run(["git", "log", *which, "--no-merges",
                          "--format=%H%x1f%aI%x1f%an%x1f%s%x1f%(trailers:key=Co-Authored-By,valueonly,separator=%x2C)%x1e"],
                         cwd=folder, capture_output=True, encoding="utf-8", errors="replace", timeout=30)
    if out.returncode:
        raise RuntimeError(out.stderr.strip() or "git log failed")
    commits = []
    for record in out.stdout.split("\x1e"):
        parts = record.strip("\n").split("\x1f")
        if len(parts) == 5:
            sha, date, by, text, helpers = parts
            commits.append({"sha": sha, "date": date, "by": by, "text": text, "claude": by == "Claude" or "claude" in helpers.lower()})
    return commits


def firmware_commits(root, weeks=8):
    """Commits on every branch this checkout knows, newest first, for the Activity tab."""
    return {"commits": _commits(root, "--branches", "--remotes", f"--since={weeks}.weeks")}


def compatibility():
    """Results of app versions that the simulator cannot run, written down by hand: { about, rows } or nothing."""
    return _private().get("compatibility", {})


def _android_git(*args, timeout=60):
    # Git may use a sign-in saved on this PC, but must never stop to ask for one.
    env = {**os.environ, "GIT_TERMINAL_PROMPT": "0", "GCM_INTERACTIVE": "never"}
    try:
        out = subprocess.run(["git", *args], stdin=subprocess.DEVNULL, capture_output=True, encoding="utf-8", errors="replace", timeout=timeout, env=env)
    except subprocess.TimeoutExpired:
        raise RuntimeError("GitHub did not answer in time") from None
    if out.returncode:
        raise RuntimeError((out.stderr.strip().splitlines() or ["git failed"])[-1])
    return out.stdout


def _read_android(repo):
    url = f"https://github.com/{repo}"
    _android_git("init", "--quiet", "--bare", ANDROID_DIR)   # changes nothing when it is there already
    _android_git("--git-dir", ANDROID_DIR, "fetch", "--quiet", "--prune", url, "+refs/heads/*:refs/heads/*", timeout=120)
    main = _android_git("--git-dir", ANDROID_DIR, "rev-parse", "refs/heads/main").strip()
    build = _android_git("--git-dir", ANDROID_DIR, "show", f"{main}:app/build.gradle.kts")
    number = re.search(r'versionName\s*=\s*"([^"]+)"', build)
    commits = [{**c, "url": f"{url}/commit/{c['sha']}", "where": "Android main"} for c in _commits(ANDROID_DIR, "main")]
    return {"repo": repo, "url": url, "commits": commits, "sha": main, "version": number and number.group(1)}


def android(again=False):
    """The Android app's private repository, read with this PC's own Git sign-in: { repo } and either { commits, … } or { error }."""
    repo = _private().get("android_repo")
    if not repo:
        return {"repo": None}
    if not re.fullmatch(r"[A-Za-z0-9-]+/[A-Za-z0-9._-]+", repo):
        raise ValueError("android_repo in app_private.json must be owner/name")
    with _android_lock:
        if again or _android["repo"] != repo or time.time() - _android["at"] > ANDROID_KEEP_S:
            try:
                _android.update(repo=repo, data=_read_android(repo), at=time.time())
            except (OSError, RuntimeError) as exc:
                return {"repo": repo, "url": f"https://github.com/{repo}", "error": str(exc)}
        return _android["data"]


def _json_path(name):
    name = str(name or "").strip()
    if name.lower().endswith(".json"):
        name = name[:-5]
    if not FILE_NAME.fullmatch(name) or name.endswith((".", " ")) or WINDOWS_DEVICE.fullmatch(name):
        raise ValueError("Use a name of up to 60 letters, digits, spaces, dots, dashes or underscores")
    return os.path.join(JSON_DIR, name + ".json"), name


def json_files():
    files = []
    if os.path.isdir(JSON_DIR):
        for entry in sorted(os.listdir(JSON_DIR), key=str.lower):
            if not entry.endswith(".json"):
                continue
            path = os.path.join(JSON_DIR, entry)
            item = {"name": entry[:-5], "saved_at": os.path.getmtime(path)}
            try:
                with open(path, encoding="utf-8") as fh:
                    item["config"] = json.load(fh)
            except (OSError, ValueError) as exc:
                item["error"] = f"Cannot be read: {exc}"
            files.append(item)
    return {"files": files}


def json_save(name, config):
    path, name = _json_path(name)
    if not isinstance(config, dict):
        raise ValueError("A configuration must be a JSON object")
    with _lock:
        os.makedirs(JSON_DIR, exist_ok=True)
        _write_json(path, config)
    return {"ok": True, "name": name, "output": f"Saved as {name}"}


def json_delete(name):
    path, name = _json_path(name)
    with _lock:
        if not os.path.isfile(path):
            raise ValueError(f"There is no file {name}")
        os.remove(path)
    return {"ok": True, "output": f"{name} deleted"}
