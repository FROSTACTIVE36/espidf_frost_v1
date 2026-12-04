#!/usr/bin/env python3
"""Turn on prompt history and checkpoints for Claude Code in this repo.

    python tools/dashboard/install_hooks.py            # add the hooks
    python tools/dashboard/install_hooks.py --remove   # take them out again

Writes .claude/settings.local.json (personal, not committed), adding a
UserPromptSubmit hook (checkpoint before each prompt) and a Stop hook
(checkpoint after Claude finishes). Other settings in the file are kept.
"""

import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
SETTINGS = os.path.join(ROOT, ".claude", "settings.local.json")
MARK = "tools/dashboard/checkpoint.py"


def main():
    remove = "--remove" in sys.argv
    settings = {}
    if os.path.exists(SETTINGS):
        with open(SETTINGS, encoding="utf-8") as fh:
            settings = json.load(fh)
    hooks = settings.setdefault("hooks", {})
    command = f'"{sys.executable}" "{os.path.join(ROOT, MARK)}" hook'.replace("\\", "/")
    for event in ("UserPromptSubmit", "Stop"):
        groups = [g for g in hooks.get(event, [])
                  if not any(MARK in h.get("command", "").replace("\\", "/") for h in g.get("hooks", []))]
        if not remove:
            groups.append({"hooks": [{"type": "command", "command": command, "timeout": 30}]})
        if groups:
            hooks[event] = groups
        else:
            hooks.pop(event, None)
    if not hooks:
        settings.pop("hooks")
    os.makedirs(os.path.dirname(SETTINGS), exist_ok=True)
    with open(SETTINGS, "w", encoding="utf-8") as fh:
        json.dump(settings, fh, indent=2)
    print(("Removed" if remove else "Installed") + f" checkpoint hooks in {SETTINGS}")


if __name__ == "__main__":
    main()
