#!/usr/bin/env python3
"""Writes the WGSL text of each shader request line and the index tools/ci/wgsl_adapter_census.mjs reads (manual 01, "Browser runs").

usage: wgsl_texts.py <jage> <engine/shaders/library> <requests.txt> <out folder>
The request lines are those of `jage shader-library --target wgsl --profile slots` or of a page's missed requests.
"""
import pathlib
import re
import subprocess
import sys


def main() -> int:
    jage, library, requests, out = sys.argv[1:5]
    folder = pathlib.Path(out)
    folder.mkdir(parents=True, exist_ok=True)
    rows = []
    for line in pathlib.Path(requests).read_text(encoding="utf-8").splitlines():
        f = line.split("\t")
        if len(f) < 10 or not f[0].startswith("jage-shader-request") or not f[1].startswith("lib:"):
            continue
        source, entry, stage = f[1][4:], f[2], f[3]
        text = re.sub(r"[^A-Za-z0-9]+", "_", f"{source}__{entry}_{f[8]}").strip("_") + ".wgsl"
        command = [jage, "shader-compile", str(pathlib.Path(library) / source), "--entry", entry, "--stage", stage, "--target", "wgsl", "--profile", f[5] or "slots", "--out", str(folder / text)]
        for define in filter(None, f[8].split(";")):
            command += ["--define", define]
        for path in filter(None, f[9].split(";")):
            if path.startswith("lib:"):
                command += ["--include", str(pathlib.Path(library) / path[4:])]
        done = subprocess.run(command, capture_output=True, text=True, check=False)
        rows.append("\t".join([source, entry, stage, "slang-ok" if done.returncode == 0 else "slang-failed", text, ""]))
    (folder / "index.tsv").write_text("\n".join(rows) + "\n", encoding="utf-8")
    print(f"{sum('slang-ok' in r for r in rows)} of {len(rows)} texts in {folder}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
