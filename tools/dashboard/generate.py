#!/usr/bin/env python3
"""Generate data files for the FROST Aura firmware status dashboard.

Reads facts from git and the source tree (version, commits, code size,
requirement tags, TODOs, tests) and merges them with the curated status in
tools/dashboard/features.json. Writes one JSON file per dataset to
tools/dashboard/out/, each shaped {"rows": [...], "meta": [...]}.

Usage (from anywhere inside the repo, standard library only):
    python tools/dashboard/generate.py [--ref origin/main]
"""

import argparse
import datetime as dt
import json
import os
import re
import subprocess
import sys
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
SRC_EXT = (".cpp", ".hpp", ".c", ".h")
REQ_RE = re.compile(r"@req\s+((?:FR|NFR)-[A-Z]{3}-\d{2})")
TODO_RE = re.compile(r"\b(TODO|FIXME|HACK|XXX)\b")
VERSION_RE = re.compile(r'#define\s+FROST_FIRMWARE_VERSION\s+"([^"]+)"')


def git(*args, root):
    return subprocess.run(["git", "-C", root, *args], check=True,
                          capture_output=True, text=True,
                          encoding="utf-8", errors="replace").stdout


class _Blobs:
    """One long-lived `git cat-file --batch` per repo: reading a file costs no new process."""
    procs = {}
    texts = {}

    @classmethod
    def read(cls, root, spec):
        p = cls.procs.get(root)
        if p is None or p.poll() is not None:
            p = subprocess.Popen(["git", "-C", root, "cat-file", "--batch"], stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE)
            cls.procs[root] = p
        p.stdin.write(spec.encode("utf-8") + b"\n")
        p.stdin.flush()
        header = p.stdout.readline().decode("utf-8", "replace").split()
        if len(header) < 3 or header[1] == "missing":
            raise subprocess.CalledProcessError(128, ["git", "cat-file", spec])
        sha, size = header[0], int(header[2])
        data = p.stdout.read(size)
        p.stdout.read(1)  # trailing newline
        if sha not in cls.texts:
            cls.texts[sha] = data.decode("utf-8", "replace")
        return sha, cls.texts[sha]


def show(root, spec):
    """Text of `<rev>:<path>`, like `git show`, through the shared batch reader."""
    return _Blobs.read(root, spec)[1]


_LOC_CACHE = {}


def is_first_party(path):
    """Firmware sources we own: main/ without the generated image headers."""
    return (path.startswith("main/") and not path.startswith("main/images/")
            and path.endswith(SRC_EXT))


def count_lines(text):
    """Split lines into code, comment and blank with a small C/C++ scanner."""
    code = comment = blank = 0
    in_block = False
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            blank += 1
            continue
        has_code = False
        has_comment = in_block
        i = 0
        while i < len(line):
            if in_block:
                end = line.find("*/", i)
                if end < 0:
                    i = len(line)
                else:
                    in_block = False
                    i = end + 2
                continue
            if line.startswith("//", i):
                has_comment = True
                break
            if line.startswith("/*", i):
                has_comment = True
                in_block = True
                i += 2
                continue
            if line[i] in "\"'":
                quote = line[i]
                i += 1
                while i < len(line) and line[i] != quote:
                    i += 2 if line[i] == "\\" else 1
            has_code = True
            i += 1
        if has_code:
            code += 1
        elif has_comment:
            comment += 1
    return code, comment, blank


def count_functions(text):
    """Approximate function definitions: a body brace in column 0 after ')'."""
    n = 0
    prev = ""
    for line in text.splitlines():
        stripped = line.rstrip()
        if stripped == "{" and re.search(r"\)\s*(const)?\s*(noexcept)?\s*(override)?$", prev):
            n += 1
        elif (stripped.endswith("{") and line[:1] not in (" ", "\t", "#", "/", "}")
              and re.search(r"\)\s*(const)?\s*\{$", stripped)
              and not re.match(r"(if|for|while|switch|else|do)\b", stripped)):
            n += 1
        if stripped:
            prev = stripped
    return n


def snapshot_loc(root, commit):
    """First-party code lines at a commit, read straight from git objects."""
    entries = []
    for line in git("ls-tree", "-r", commit, root=root).splitlines():
        meta, path = line.split("\t", 1)
        if is_first_party(path):
            entries.append(meta.split()[2])
    total = 0
    for sha in entries:  # unchanged files keep their blob id, so each is counted once
        if sha not in _LOC_CACHE:
            _LOC_CACHE[sha] = count_lines(_Blobs.read(root, sha)[1])[0]
        total += _LOC_CACHE[sha]
    return len(entries), total


def version_at(root, commit):
    for path in ("main/ota_manager.hpp", "main/version.hpp"):
        try:
            m = VERSION_RE.search(show(root, f"{commit}:{path}"))
        except subprocess.CalledProcessError:
            continue
        if m:
            return m.group(1)
    return ""


def idf_version(root, ref):
    """ESP-IDF version pinned in dependencies.lock (the 'idf' entry)."""
    in_idf = False
    for line in show(root, f"{ref}:dependencies.lock").splitlines():
        if re.match(r"^  \S", line):
            in_idf = line.strip() == "idf:"
        elif in_idf and line.strip().startswith("version:"):
            return line.split(":", 1)[1].strip()
    return ""


ID_RE = re.compile(r"\b((?:FR|NFR)-[A-Z]{3}-\d{2}|BUG-\d{2})\b")


def build(ref="HEAD"):
    """Return {dataset name: rows} plus the shared meta list for one git ref."""
    sys.path.insert(0, HERE)
    import checkpoint  # noqa: E402
    root = checkpoint.firmware_root(HERE)
    head = git("rev-parse", "--short", ref, root=root).strip()
    with open(os.path.join(HERE, "features.json"), encoding="utf-8") as fh:
        manifest = json.load(fh)
    with open(os.path.abspath(__file__), encoding="utf-8") as fh:
        script_text = fh.read()
    meta = [
        {"label": "generate.py", "value": script_text, "type": "code", "lang": "python"},
        {"label": "Input", "value": f"git {ref} at {head}; tools/dashboard/features.json (updated {manifest.get('updated', '')})"},
        {"label": "Generated", "value": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%d %H:%M UTC")},
    ]

    # ---- commits ---------------------------------------------------------
    tags = defaultdict(list)
    for line in git("show-ref", "--tags", "-d", root=root).splitlines():
        sha, name = line.split(" ", 1)
        tags[sha[:7]].append(name.replace("refs/tags/", "").replace("^{}", ""))
    bodies = {}
    for chunk in git("log", ref, "--format=%h%x00%B%x1e", root=root).split("\x1e"):
        if "\x00" in chunk:
            h, body = chunk.strip("\n").split("\x00", 1)
            bodies[h] = body
    # File -> blob id after each commit, from one `git log --raw` (linear history; merges fall back to ls-tree).
    blob_after = {}
    tree_state = {}
    merges = set(git("rev-list", "--merges", ref, root=root).split())
    for chunk in git("log", ref, "--reverse", "--raw", "-r", "--no-abbrev", "--no-renames",
                     "--format=@@%H", root=root).split("@@")[1:]:
        full_sha, *raw = chunk.strip("\n").splitlines()
        for line in raw:
            if not line.startswith(":"):
                continue
            meta, path = line.split("\t", 1)
            parts = meta.split()
            if parts[4] == "D":
                tree_state.pop(path, None)
            else:
                tree_state[path] = parts[3]
        blob_after[full_sha] = None if full_sha in merges else dict(tree_state)

    def loc_at(full_sha):
        files = blob_after.get(full_sha)
        if files is None:
            return snapshot_loc(root, full_sha)
        shas = [b for p, b in files.items() if is_first_party(p)]
        total = 0
        for sha in shas:
            if sha not in _LOC_CACHE:
                _LOC_CACHE[sha] = count_lines(_Blobs.read(root, sha)[1])[0]
            total += _LOC_CACHE[sha]
        return len(shas), total

    log = git("log", ref, "--reverse", "--date=short", "--numstat",
              "--format=@@%h|%H|%ad|%an|%s", root=root)
    commits = []
    for block in log.split("@@")[1:]:
        head_line, *stat_lines = block.strip("\n").splitlines()
        short, full, date, author, subject = head_line.split("|", 4)
        added = removed = files = assets = 0
        touched = []
        for s in stat_lines:
            parts = s.split("\t")
            if len(parts) != 3:
                continue
            a, d, path = parts
            if is_first_party(path):
                files += 1
                touched.append(os.path.basename(path))
                added += int(a) if a.isdigit() else 0
                removed += int(d) if d.isdigit() else 0
            elif path.startswith("main/images/"):
                assets += 1
        nfiles, loc = loc_at(full)
        commits.append({
            "hash": short, "date": date, "author": author, "subject": subject,
            "src_files_changed": files, "lines_added": added, "lines_removed": removed,
            "asset_files_changed": assets, "src_files": nfiles, "code_loc": loc,
            "fw_version": version_at(root, full),
            "tag": ", ".join(sorted(set(tags.get(short, [])))),
            "refs": ", ".join(sorted(set(ID_RE.findall(bodies.get(short, subject))))),
            "_touched": touched,
        })
    for i, c in enumerate(commits):
        c["seq"] = i + 1

    # ---- modules ---------------------------------------------------------
    touch = defaultdict(int)
    last = {}
    churn = defaultdict(int)
    for block in git("log", ref, "--date=short", "--numstat", "--format=@@%ad", root=root).split("@@")[1:]:
        date, *stats = block.strip("\n").splitlines()
        for s in stats:
            parts = s.split("\t")
            if len(parts) == 3 and is_first_party(parts[2]):
                touch[parts[2]] += 1
                last.setdefault(parts[2], date)
                churn[parts[2]] += sum(int(x) for x in parts[:2] if x.isdigit())
    feature_by_module = defaultdict(list)
    for f in manifest["features"]:
        for m in f.get("modules", []):
            feature_by_module[m].append(f["id"])
    req_hits = defaultdict(list)
    modules = []
    todo_total = 0
    for path in sorted(p for p in git("ls-tree", "-r", "--name-only", ref, root=root).splitlines()
                       if is_first_party(p)):
        text = show(root, f"{ref}:{path}")
        code, comment, blank = count_lines(text)
        name = os.path.basename(path)
        for n, line in enumerate(text.splitlines(), 1):
            for tag in REQ_RE.findall(line):
                req_hits[tag].append(f"{path}:{n}")
        todos = len(TODO_RE.findall(text))
        todo_total += todos
        stem = os.path.splitext(name)[0]
        modules.append({
            "file": path, "module": stem,
            "kind": "header" if name.endswith((".hpp", ".h")) else "source",
            "lines": len(text.splitlines()), "code": code, "comments": comment, "blank": blank,
            "functions": count_functions(text) if name.endswith((".cpp", ".c")) else 0,
            "log_calls": len(re.findall(r"\bESP_LOG[EWIDV]\b", text)),
            "todos": todos, "commits": touch.get(path, 0), "churn": churn.get(path, 0),
            "last_changed": last.get(path, ""),
            "features": ", ".join(sorted(set(feature_by_module.get(name, []) +
                                             feature_by_module.get(stem + ".cpp", []))))
                        if name.endswith((".cpp", ".c")) else "",
        })

    # ---- features & requirements ----------------------------------------
    issues = manifest.get("issues", [])
    tests = manifest.get("tests", [])
    open_by_feature = defaultdict(list)
    for b in issues:
        if b.get("status") != "fixed":
            open_by_feature[b["feature"]].append(b["id"])
    tests_by_feature = defaultdict(list)
    for t in tests:
        tests_by_feature[t["feature"]].append(t)
    def first_touch(mods):
        for c in commits:
            if any(m in c["_touched"] for m in mods) or any(
                    os.path.splitext(m)[0] + ".hpp" in c["_touched"] for m in mods):
                return c
        return None

    def last_touch(mods):
        for c in reversed(commits):
            if any(m in c["_touched"] for m in mods):
                return c
        return None

    features = []
    for f in manifest["features"]:
        ts = tests_by_feature.get(f["id"], [])
        mods = f.get("modules", [])
        # Date a feature by its most specific module: the one shared by the fewest features.
        specific = sorted(mods, key=lambda m: (len(feature_by_module.get(m, [])), mods.index(m)))[:1]
        first = first_touch(specific) if specific and f["status"] not in ("proposed", "in_progress") else None
        if f.get("introduced_in"):
            first = next((c for c in commits if c["hash"].startswith(f["introduced_in"])), first)
        latest = last_touch(mods) if mods else None
        mentioned = [c["hash"] for c in commits if f["id"] in c["refs"].split(", ")]
        features.append({
            "id": f["id"], "area": f["area"], "name": f["name"], "status": f["status"],
            "tested": f.get("tested", "none"), "test_note": f.get("test_note", ""),
            "tests_run": len(ts), "tests_failed": sum(1 for t in ts if t["result"] == "fail"),
            "open_bugs": len(open_by_feature.get(f["id"], [])),
            "bug_ids": ", ".join(open_by_feature.get(f["id"], [])),
            "todo": f.get("todo", ""), "modules": ", ".join(f.get("modules", [])),
            "req_tags_in_code": len(req_hits.get(f["id"], [])),
            "req_locations": ", ".join(req_hits.get(f["id"], [])),
            "introduced_commit": first["hash"] if first else "",
            "introduced_date": first["date"] if first else "",
            "introduced_version": (first["fw_version"] or "pre-1.1.4") if first else "",
            "last_changed_commit": latest["hash"] if latest else "",
            "last_changed_version": (latest["fw_version"] or "pre-1.1.4") if latest else "",
            "commits_mentioning": ", ".join(mentioned),
        })
    known = {f["id"] for f in manifest["features"]}
    unknown_tags = sorted(t for t in req_hits if t not in known)

    # ---- automated tests & CI -------------------------------------------
    tree = git("ls-tree", "-r", "--name-only", ref, root=root).splitlines()
    test_files = [p for p in tree if re.search(r"(^|/)(test|tests)/", p) and p.endswith(SRC_EXT)
                  and not p.startswith("components/")]
    unit_cases = 0
    for p in test_files:
        unit_cases += len(re.findall(r"\bTEST_CASE\s*\(", show(root, f"{ref}:{p}")))
    ci_files = [p for p in tree if p.startswith(".github/workflows/")]

    # ---- versions --------------------------------------------------------
    versions = []
    for c in commits:
        v = c["fw_version"] or "pre-1.1.4"
        if not versions or versions[-1]["version"] != v:
            versions.append({"version": v, "first_commit": c["hash"], "from_date": c["date"],
                             "commits": 0, "tags": [], "refs": set(), "code_loc_start": c["code_loc"]})
        cur_v = versions[-1]
        cur_v["commits"] += 1
        cur_v["last_commit"] = c["hash"]
        cur_v["to_date"] = c["date"]
        cur_v["code_loc_end"] = c["code_loc"]
        if c["tag"]:
            cur_v["tags"].append(c["tag"])
        cur_v["refs"].update(x for x in c["refs"].split(", ") if x)
    for v in versions:
        v["tags"] = ", ".join(v["tags"])
        v["features_introduced"] = ", ".join(f["id"] for f in features if f["introduced_version"] == v["version"])
        v["features_changed"] = len([f for f in features if f["last_changed_version"] == v["version"]])
        v["bugs_fixed"] = ", ".join(b["id"] for b in issues if b.get("fixed_in") == v["version"])
        v["bugs_found"] = ", ".join(b["id"] for b in issues if b.get("found_in") == v["version"])
        v["refs"] = ", ".join(sorted(v["refs"]))
    for c in commits:
        c.pop("_touched", None)

    # ---- summary ---------------------------------------------------------
    cur = commits[-1]
    branch = git("rev-parse", "--abbrev-ref", ref, root=root).strip()
    assets = [p for p in tree if p.startswith("main/images/") and p.endswith(".h")]
    summary = [{
        "fw_version": version_at(root, ref), "ref": branch if branch != "HEAD" else ref,
        "head": head, "head_date": cur["date"], "head_subject": cur["subject"],
        "first_commit": commits[0]["date"], "commits": len(commits),
        "contributors": len({c["author"] for c in commits}),
        "tags": len({t for v in tags.values() for t in v}),
        "src_files": len(modules), "code_loc": sum(m["code"] for m in modules),
        "comment_lines": sum(m["comments"] for m in modules),
        "total_lines": sum(m["lines"] for m in modules),
        "functions": sum(m["functions"] for m in modules),
        "image_assets": len(assets), "todos_in_code": todo_total,
        "unit_test_files": len(test_files), "unit_test_cases": unit_cases,
        "ci_workflows": len(ci_files),
        "req_tags_in_code": sum(len(v) for v in req_hits.values()),
        "unknown_req_tags": ", ".join(unknown_tags),
        "idf_version": idf_version(root, ref) if "dependencies.lock" in tree else "",
    }]

    datasets = {"summary": summary, "features": features, "issues": issues, "tests": tests,
                "commits": commits, "modules": modules, "versions": versions}
    return datasets, meta


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--ref", default="HEAD", help="git ref to report on (default HEAD)")
    ap.add_argument("--out", default=os.path.join(HERE, "out"))
    args = ap.parse_args()
    datasets, meta = build(args.ref)
    os.makedirs(args.out, exist_ok=True)
    for name, rows in datasets.items():
        with open(os.path.join(args.out, f"{name}.json"), "w", encoding="utf-8") as fh:
            json.dump({"rows": rows, "meta": meta}, fh, indent=1, ensure_ascii=False)
    print(f"Wrote {', '.join(datasets)} to {args.out} for {args.ref}", file=sys.stderr)


if __name__ == "__main__":
    main()
