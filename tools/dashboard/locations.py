"""Where everything lives: every FROST code folder on this PC, its GitHub repo and branches,
and other places (Jeevan's laptop, claude.ai documents), read live from git.

Changes & GitHub tab > "Where everything lives". Git on this PC is slow, so the scan runs in a
background thread and the page shows the last result with its time. Fixed rows (other PCs,
documents, folders without git) come from locations_extra.json next to this file.
"""
import json
import os
import subprocess
import threading
import time

FMT = "%(refname)%09%(objectname:short)%09%(committerdate:format:%Y-%m-%d %H:%M)%09%(upstream:short)%09%(upstream:track)%09%(subject)"


def _git(path, *args, timeout=90):
    try:
        p = subprocess.run(["git", "-C", path, *args], capture_output=True, text=True,
                           encoding="utf-8", errors="replace", timeout=timeout)
        return p.stdout.strip() if p.returncode == 0 else ""
    except (OSError, subprocess.TimeoutExpired):
        return ""


def _github_url(remote):
    if not remote:
        return ""
    url = remote[:-4] if remote.endswith(".git") else remote
    if url.startswith("git@github.com:"):
        url = "https://github.com/" + url[len("git@github.com:"):]
    return url


def _scan_repo(path):
    branch = _git(path, "branch", "--show-current")
    remote = _git(path, "remote", "get-url", "origin")
    refs = []
    for line in _git(path, "for-each-ref", "--format=" + FMT, "refs/heads", "refs/remotes/origin").splitlines():
        parts = line.split("\t")
        if len(parts) < 6 or parts[0].endswith("/HEAD"):
            continue
        name = parts[0].replace("refs/heads/", "").replace("refs/remotes/", "")
        refs.append({"ref": name, "local": parts[0].startswith("refs/heads/"), "sha": parts[1], "date": parts[2],
                     "upstream": parts[3], "track": parts[4].strip("[]"), "subject": parts[5]})
    history = []
    for line in _git(path, "log", "-6", "--format=%h%x09%cd%x09%s", "--date=format:%Y-%m-%d %H:%M").splitlines():
        h, d, s = (line.split("\t", 2) + ["", ""])[:3]
        history.append({"sha": h, "date": d, "subject": s})
    dirty = [l for l in _git(path, "status", "--porcelain").splitlines() if l.strip()]
    return {"branch": branch, "remote": remote, "github": _github_url(remote), "refs": refs,
            "history": history, "uncommitted": len(dirty), "uncommitted_files": [l[3:] for l in dirty[:12]]}


def _newest_mtime(path, limit=4000):
    newest, n = 0.0, 0
    for root, dirs, files in os.walk(path):
        dirs[:] = [d for d in dirs if d not in (".git", "build", ".pio", "node_modules", "__pycache__")]
        for f in files:
            n += 1
            try:
                newest = max(newest, os.path.getmtime(os.path.join(root, f)))
            except OSError:
                pass
            if n >= limit:
                return newest
    return newest


class Locations:
    def __init__(self, base, here):
        self.base = base            # FROST_Claude_Firmware
        self.extra = os.path.join(here, "locations_extra.json")
        self.lock = threading.Lock()
        self.state = {"scanning": False, "scanned_at": None, "folders": [], "extra": {}}

    def status(self):
        with self.lock:
            out = dict(self.state)
        if not out["scanned_at"] and not out["scanning"]:
            self.refresh()
            out["scanning"] = True
        return out

    def refresh(self):
        with self.lock:
            if self.state["scanning"]:
                return False
            self.state["scanning"] = True
        threading.Thread(target=self._scan, daemon=True).start()
        return True

    def _scan(self):
        try:
            extra = {}
            try:
                with open(self.extra, encoding="utf-8") as fh:
                    extra = json.load(fh)
            except (OSError, ValueError):
                pass
            notes = extra.get("folders", {})
            folders = []
            for name in sorted(os.listdir(self.base)):
                path = os.path.join(self.base, name)
                if not os.path.isdir(path):
                    continue
                info = {"name": name, "path": path, "note": notes.get(name, "")}
                if os.path.exists(os.path.join(path, ".git")):
                    info.update(git=True, **_scan_repo(path))
                else:
                    info.update(git=False, updated=time.strftime("%Y-%m-%d %H:%M", time.localtime(_newest_mtime(path))))
                folders.append(info)
            with self.lock:
                self.state.update(folders=folders, extra=extra, scanned_at=time.time())
        finally:
            with self.lock:
                self.state["scanning"] = False
