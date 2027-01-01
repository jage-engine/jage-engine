#!/usr/bin/env python3
"""Where the files and the program of a built game lie (manual 28): the folder itself, or on macOS the application a client build puts into it.

The program has the game's name, which the build's manifest holds; the tests' games have names that are file names as they stand. Works under python3 -I.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path


def built_game(out: str | Path) -> tuple[Path, Path]:
    """The layout folder and the program of the build in `out`."""
    out = Path(out)
    app = next(iter(sorted(out.glob("*.app"))), None)
    if app is not None:
        return app / "Contents" / "Resources", app / "Contents" / "MacOS" / app.stem
    product = json.loads((out / "manifest.json").read_text(encoding="utf-8"))["identity"]["product"]
    names = [product + ".exe"] if (out / (product + ".exe")).is_file() or sys.platform == "win32" else [product, product + ".bin"]
    program = next((out / name for name in names if (out / name).is_file()), None)
    if program is None:
        raise FileNotFoundError(f"{out} holds no program of the game {product}: {', '.join(names)}")
    return out, program
