#!/usr/bin/env python3
"""Writes the engine's CMakeUserPresets.json so the presets of an external platform directory
(JAGE_PLATFORM_DIR, a console port's repository; manual chapter 01, "External platforms") appear next
to the engine's own: `cmake --list-presets` then lists them and `cmake --preset <name>` works from the
engine root. CMakeUserPresets.json is per checkout and ignored by git.

usage: platform_presets.py <platform dir> [<platform dir> ...]
       platform_presets.py --clear
"""
import json
import pathlib
import sys

root = pathlib.Path(__file__).resolve().parents[2]
target = root / "CMakeUserPresets.json"


def main(argv):
    if len(argv) == 2 and argv[1] == "--clear":
        if target.exists():
            target.unlink()
        print(f"removed {target}")
        return 0
    if len(argv) < 2:
        print(__doc__)
        return 2
    includes = []
    for arg in argv[1:]:
        presets = pathlib.Path(arg).resolve() / "CMakePresets.json"
        if not presets.exists():
            print(f"{presets} does not exist: the platform directory carries no presets")
            return 1
        includes.append(presets.as_posix())
    target.write_text(json.dumps({"version": 8, "include": includes}, indent=2) + "\n", encoding="utf-8")
    print(f"wrote {target} including {', '.join(includes)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
