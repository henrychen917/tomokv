#!/usr/bin/env python3
"""Check local links in the manuals and document references in source and tests."""
import re
import subprocess
from pathlib import Path
from urllib.parse import unquote

ROOT = Path(__file__).resolve().parents[1]
LINK = re.compile(r"\[[^\]\n]*\]\(([^)\s]+)(?:\s+[^)]*)?\)")
REFERENCE = re.compile(r"(?<![\w-])docs/[\w./-]+\.md(?:#[\w-]+)?")
GUIDE = "docs/design/"


def tracked(root):
    # A sparse checkout need not have historical evidence on disk.
    try:
        files = subprocess.check_output(["git", "ls-files", "-z"], cwd=root,
                                        stderr=subprocess.DEVNULL)
    except (FileNotFoundError, subprocess.CalledProcessError):
        return {p.relative_to(root).as_posix() for d in ("docs", "src", "tests", "tools", "third_party")
                for p in (root / d).rglob("*") if p.is_file()} | {
                    p.name for p in root.iterdir() if p.is_file()}
    return set(files.decode().rstrip("\0").split("\0"))


def slugs(text):
    for line in text.splitlines():
        if line.startswith("#"):
            yield re.sub(r"[^\w -]", "", line.lstrip("# ").lower()).replace(" ", "-")


def problems(root, files):
    # Only form directory names on a miss. Evidence can contain hundreds
    # of thousands of entries, almost all irrelevant to an ordinary run.
    paths = set(files)
    architecture = (root / "docs/ARCHITECTURE.md").read_text()
    anchors = {}
    for name in sorted(files):
        manual = (name == "README.md" or name.startswith("docs/") and
                  name.endswith(".md") and (name.count("/") == 1 or name.startswith(GUIDE)))
        source = (name == "Makefile" or name.startswith(("src/", "tests/")))
        if not (manual or source):
            continue
        path = root / name
        if name.startswith(GUIDE) and f"]({name[5:]}" not in architecture:
            yield f"{name} is missing from the architecture guide"
        if not path.is_file():
            yield f"{name} missing from checkout"
            continue
        data = path.read_bytes()
        if b"\0" in data:
            continue
        text = data.decode(errors="replace")
        for n, line in enumerate(text.splitlines(), 1):
            refs = set(REFERENCE.findall(line))
            if manual:
                for target in LINK.findall(line):
                    if ":" in target or target.startswith(("#", "/")):
                        continue
                    resolved = (path.parent / unquote(target)).resolve()
                    if not resolved.is_relative_to(root):
                        yield f"{name}:{n} link outside source tree {target}"
                        continue
                    refs.add(str(resolved.relative_to(root)))
            for ref in sorted(refs):
                target, _, fragment = ref.partition("#")
                if target not in paths:
                    if any(f.startswith(target + "/") for f in files):
                        paths.add(target)
                    else:
                        yield f"{name}:{n} missing {target}"
                elif fragment and target.startswith(GUIDE):
                    if target not in anchors:
                        anchors[target] = set(slugs((root / target).read_text()))
                    if fragment not in anchors[target]:
                        yield f"{name}:{n} missing section {ref}"


if __name__ == "__main__":
    files = tracked(ROOT)
    issues = list(problems(ROOT, files))
    for issue in issues[:10]:
        print(issue)
    print(f"Documentation references checked, {len(issues)} problems")
    raise SystemExit(bool(issues))
