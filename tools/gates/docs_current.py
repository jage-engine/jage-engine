#!/usr/bin/env python3
"""Generated-docs gate: `jage docs` regenerated into a temp dir must equal the
committed docs/api. Usage: docs_current.py <path-to-jage-binary>. Exit 1 when stale."""
import filecmp, pathlib, subprocess, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "ci"))
from test_temp import temp_dir  # noqa: E402

root = pathlib.Path(__file__).resolve().parents[2]
binary = sys.argv[1] if len(sys.argv) > 1 else str(root / "build" / "macos-clang" / "cli" / "jage")
with temp_dir("docs-current") as tmp:
    subprocess.run([binary, "docs", "--out", tmp], check=True)
    stale = [p.name for p in pathlib.Path(tmp).iterdir()
             if not (root / "docs" / "api" / p.name).exists() or not filecmp.cmp(p, root / "docs" / "api" / p.name, shallow=False)]
for n in stale: print(f"docs: docs/api/{n} is stale, run: jage docs --out docs/api")
sys.exit(1 if stale else 0)
