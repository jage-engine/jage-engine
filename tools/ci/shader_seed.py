#!/usr/bin/env python3
"""The shaders a test run compiled once, handed to the next test's project (manual 01, "One shader bake per test run").

usage: shader_seed.py take|keep <project> <platform>
       shader_seed.py plays <folder>

`take` fills <project>/cache/build/shaders-<platform>, the cache its `jage build` compiles into, from the run's shared folder and from what
the run's plays compiled; `keep` puts what the build compiled into the shared folder; `plays` fills a JAGE_SHADER_CACHE of a test's own.
Entries are named by the hash of all their inputs, so an entry of other sources is never read.
Outside CTest there is no JAGE_USER_CACHE_DIR and neither does anything, so a test's project stays cold.
"""
from __future__ import annotations

import os
import pathlib
import shutil
import sys
import time

KEEP_DAYS = 7


def folders(project: str | os.PathLike[str], platform: str) -> tuple[pathlib.Path, pathlib.Path, pathlib.Path] | None:
    root = os.environ.get("JAGE_USER_CACHE_DIR", "")
    if not root:
        return None
    return pathlib.Path(project) / "cache" / "build" / ("shaders-" + platform), pathlib.Path(root) / "build-shaders" / platform, pathlib.Path(root) / "jage" / "shaders"


def hand_over(entry: pathlib.Path, place: pathlib.Path) -> bool:
    """One entry under a second name: a hard link takes no space; a file system without them gets a copy, under a name no pattern matches till it is whole."""
    try:
        os.link(entry, place)
        return True
    except (FileExistsError, FileNotFoundError):  # another test was first, or the owner trimmed it
        return False
    except OSError:
        pass
    temporary = place.with_name(f"{place.name}.{os.getpid()}.part")
    try:
        shutil.copyfile(entry, temporary)
        os.replace(temporary, place)
        return True
    except OSError:  # trimmed meanwhile, or open in another process on Windows: the entry compiles there
        temporary.unlink(missing_ok=True)
        return False


def copy_missing(source: pathlib.Path, target: pathlib.Path, patterns: tuple[str, ...]) -> int:
    copied = 0
    for pattern in patterns:
        for entry in sorted(source.glob(pattern)):
            place = target / entry.relative_to(source)
            if place.exists():
                continue
            place.parent.mkdir(parents=True, exist_ok=True)
            if hand_over(entry, place):
                copied += 1
    return copied


def take(project: str | os.PathLike[str], platform: str) -> int:
    found = folders(project, platform)
    if found is None:
        return 0
    own, shared, plays = found
    return copy_missing(shared, own, ("*.bin", "metal/*.metallib")) + copy_missing(plays, own, ("*.bin",))


def keep(project: str | os.PathLike[str], platform: str) -> int:
    found = folders(project, platform)
    if found is None:
        return 0
    own, shared, _ = found
    old = time.time() - KEEP_DAYS * 86400
    for entry in shared.rglob("*"):
        try:
            if entry.is_file() and entry.stat().st_mtime < old:
                entry.unlink()
        except OSError:  # gone, or open in another process on Windows
            pass
    return copy_missing(own, shared, ("*.bin", "metal/*.metallib"))


def plays(folder: str | os.PathLike[str]) -> int:
    root = os.environ.get("JAGE_USER_CACHE_DIR", "")
    return copy_missing(pathlib.Path(root) / "jage" / "shaders", pathlib.Path(folder), ("*.bin",)) if root else 0


def main() -> int:
    if len(sys.argv) == 3 and sys.argv[1] == "plays":
        print(f"shader seed: {plays(sys.argv[2])} entries of the run's plays")
        return 0
    if len(sys.argv) != 4 or sys.argv[1] not in ("take", "keep"):
        print(__doc__, file=sys.stderr)
        return 2
    count = (take if sys.argv[1] == "take" else keep)(sys.argv[2], sys.argv[3])
    print(f"shader seed: {count} entries {'taken' if sys.argv[1] == 'take' else 'kept'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
