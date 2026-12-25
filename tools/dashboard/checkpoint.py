#!/usr/bin/env python3
"""Snapshot the working tree and log prompts, for the firmware dashboard.

Used two ways:

* As a Claude Code hook (UserPromptSubmit and Stop). The hook reads the event
  JSON on stdin, snapshots every tracked and untracked file (respecting
  .gitignore) into a commit under refs/frost-checkpoints/, and appends one line
  to tools/dashboard/.history/prompts.jsonl. Nothing in your branch, index or
  working tree changes.
      python tools/dashboard/checkpoint.py hook

* From the command line or the dashboard:
      python tools/dashboard/checkpoint.py snapshot "before flashing"
      python tools/dashboard/checkpoint.py list
      python tools/dashboard/checkpoint.py restore <checkpoint>

`restore` first snapshots the current state (so a restore can itself be undone),
then makes the working tree match the checkpoint. Commits and branches are
left alone; you see the result as uncommitted changes.
"""

import datetime as dt
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REF_PREFIX = "refs/frost-checkpoints/"
HISTORY = os.path.join(HERE, ".history", "prompts.jsonl")


def git(*args, root, env=None, check=True, stdin=None):
    return subprocess.run(["git", "-C", root, *args], check=check, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", env=env, input=stdin).stdout.strip()


def repo_root(start=HERE):
    return git("rev-parse", "--show-toplevel", root=start)


def firmware_root(start=HERE):
    """The Aura firmware checkout the Console builds, flashes and reports on.

    The Console lives on its own branch (Aura_Aqua_Console), so the firmware is another folder. In order:
    FROST_FIRMWARE_DIR, then tools/dashboard/out/firmware_dir.txt, then this checkout if it holds the
    firmware (main/CMakeLists.txt), then a sibling folder aura_code or espidf_frost_v1."""
    env = os.environ.get("FROST_FIRMWARE_DIR", "").strip()
    if env and os.path.isdir(env):
        return os.path.abspath(env)
    try:
        with open(os.path.join(HERE, "out", "firmware_dir.txt"), encoding="utf-8") as fh:
            saved = fh.read().strip()
        if saved and os.path.isdir(saved):
            return os.path.abspath(saved)
    except OSError:
        pass
    own = repo_root(start)
    if os.path.exists(os.path.join(own, "main", "CMakeLists.txt")):
        return own
    parent = os.path.dirname(own)
    for name in ("aura_code", "espidf_frost_v1"):
        path = os.path.join(parent, name)
        if os.path.exists(os.path.join(path, "main", "CMakeLists.txt")):
            return path
    return own


def now():
    return dt.datetime.now(dt.timezone.utc)


def snapshot(root, label, kind="manual"):
    """Commit the whole working tree to a checkpoint ref without touching HEAD or the index."""
    head = git("rev-parse", "HEAD", root=root)
    with tempfile.TemporaryDirectory() as tmp:
        env = dict(os.environ, GIT_INDEX_FILE=os.path.join(tmp, "index"))
        git("read-tree", head, root=root, env=env)
        git("add", "-A", root=root, env=env)
        tree = git("write-tree", root=root, env=env)
    stamp = now()
    message = f"checkpoint ({kind}): {label}"[:500]
    env = dict(os.environ, GIT_AUTHOR_NAME="FROST checkpoint", GIT_AUTHOR_EMAIL="checkpoint@localhost",
               GIT_COMMITTER_NAME="FROST checkpoint", GIT_COMMITTER_EMAIL="checkpoint@localhost")
    sha = git("commit-tree", tree, "-p", head, "-m", message, root=root, env=env)
    name = stamp.strftime("%Y%m%dT%H%M%S%fZ")
    git("update-ref", REF_PREFIX + name, sha, root=root)
    changed = git("diff", "--name-only", head, sha, root=root).splitlines()
    return {"checkpoint": name, "sha": sha[:10], "head": head[:10], "tree": tree,
            "branch": git("rev-parse", "--abbrev-ref", "HEAD", root=root),
            "uncommitted_files": changed, "at": stamp.isoformat(timespec="seconds"), "label": label, "kind": kind}


def list_checkpoints(root, limit=200):
    out = git("for-each-ref", "--sort=-refname", f"--count={limit}",
              "--format=%(refname:strip=2)%00%(objectname:short=10)%00%(subject)%00%(creatordate:iso-strict)",
              REF_PREFIX, root=root)
    rows = []
    for line in out.splitlines():
        name, sha, subject, when = line.split("\x00")
        rows.append({"checkpoint": name, "sha": sha, "subject": subject, "at": when})
    return rows


def resolve(root, name):
    ref = name if name.startswith("refs/") else REF_PREFIX + name
    return git("rev-parse", "--verify", ref + "^{commit}", root=root)


def restore(root, name):
    target = resolve(root, name)
    safety = snapshot(root, f"before restoring {name}", kind="pre-restore")
    # Remove files that exist now but not in the checkpoint, then check out its tree.
    current = set(git("ls-files", "-co", "--exclude-standard", root=root).splitlines())
    wanted = set(git("ls-tree", "-r", "--name-only", target, root=root).splitlines())
    for path in sorted(current - wanted):
        full = os.path.join(root, path)
        if os.path.isfile(full):
            os.remove(full)
    git("checkout", target, "--", ".", root=root)
    git("reset", "-q", root=root)  # keep the branch's index; restored files show as changes
    return {"restored": name, "safety_checkpoint": safety["checkpoint"]}


def log_event(entry):
    os.makedirs(os.path.dirname(HISTORY), exist_ok=True)
    with open(HISTORY, "a", encoding="utf-8") as fh:
        fh.write(json.dumps(entry, ensure_ascii=False) + "\n")


def run_hook(root):
    try:
        event = json.load(sys.stdin)
    except ValueError:
        event = {}
    name = event.get("hook_event_name", "UserPromptSubmit")
    prompt = event.get("prompt", "")
    label = prompt.splitlines()[0][:120] if prompt else name
    snap = snapshot(root, label, kind="before-prompt" if name == "UserPromptSubmit" else "after-turn")
    log_event({"event": name, "session": event.get("session_id", ""), "prompt": prompt, **snap})


def main():
    cmd = sys.argv[1] if len(sys.argv) > 1 else "hook"
    root = repo_root(os.getcwd() if cmd != "hook" else os.environ.get("CLAUDE_PROJECT_DIR", HERE))
    if cmd == "hook":
        try:
            run_hook(root)
        except Exception as exc:  # never block the prompt because of a checkpoint
            print(f"checkpoint skipped: {exc}", file=sys.stderr)
        return
    if cmd == "snapshot":
        snap = snapshot(root, " ".join(sys.argv[2:]) or "manual snapshot")
        log_event({"event": "Manual", **snap})
        print(json.dumps(snap, indent=1))
    elif cmd == "list":
        print(json.dumps(list_checkpoints(root), indent=1))
    elif cmd == "restore" and len(sys.argv) > 2:
        print(json.dumps(restore(root, sys.argv[2]), indent=1))
    else:
        print(__doc__)
        sys.exit(2)


if __name__ == "__main__":
    main()
