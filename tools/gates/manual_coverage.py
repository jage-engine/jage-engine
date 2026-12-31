#!/usr/bin/env python3
"""Manual gate: every engine subsystem directory has a manual chapter that
names it, and every chapter listed in docs/manual/00-index.md exists. Exit 1 on any miss."""
import pathlib, re, subprocess, sys

root = pathlib.Path(__file__).resolve().parents[2]
manual = root / "docs" / "manual"
index = (manual / "00-index.md").read_text(encoding="utf-8")
listed = set(re.findall(r"\(([0-9]{2}-[a-z0-9-]+\.md)\)", index))
missing = [c for c in sorted(listed) if not (manual / c).exists()]
chapters = {p.name: p.read_text(encoding="utf-8") for p in manual.glob("[0-9][0-9]-*.md")}
subsystems = sorted(p.name for p in (root / "engine").iterdir() if p.is_dir() and (p / "CMakeLists.txt").exists())
uncovered = [s for s in subsystems if not any(re.search(rf"\b{re.escape(s)}\b", t) for t in chapters.values())]
unlisted = sorted(set(chapters) - listed - {"00-index.md"})
for c in missing: print(f"manual: listed chapter missing: {c}")
for s in uncovered: print(f"manual: subsystem engine/{s} has no manual chapter naming it")
for c in unlisted: print(f"manual: chapter not listed in 00-index.md: {c}")
if missing or uncovered or unlisted:
    sys.exit(1)
for script in ("jage_manual.py", "test_jage_manual.py"):
    result = subprocess.run([sys.executable, "-X", "utf8", str(root / "tools/gates" / script)])
    if result.returncode:
        sys.exit(result.returncode)
