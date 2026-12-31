#!/usr/bin/env python3
"""The engine's gates on another program's tree (manual 01, "Gates on another tree"): style_lint.py, console_terms.py and design_lint.py
with --root and with file arguments find the faults of a fixture tree outside the engine and none of the engine's, and
check_references.py --groups reads a fixture's table. Usage: check_gates_root.py <engine root>. Exit 1 and one line per finding otherwise."""
import json
import os
import pathlib
import subprocess
import sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from project_copy import copy_project  # noqa: E402
from test_git import isolated_git  # noqa: E402
from test_temp import temp_dir  # noqa: E402

engine = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parents[2]).resolve()
gates = engine / "tools" / "gates"
findings = []
DASH = chr(0x2013)
DEFERRAL = "TO" + "DO"
MAKER = "Nin" + "tendo"


def run(script, *args, cwd=None):
    done = subprocess.run([sys.executable, "-X", "utf8", "-I", str(script), *map(str, args)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, cwd=cwd, check=False)
    return done.returncode, [line for line in done.stdout.splitlines() if line.strip()], done.stderr


def check(name, ok, detail=""):
    if not ok:
        findings.append(f"{name}: {detail}")


def write(base, rel, text):
    (base / rel).parent.mkdir(parents=True, exist_ok=True)
    (base / rel).write_text(text, encoding="utf-8")


def paths(lines, stop=":"):
    return sorted({line.split(stop, 1)[0] for line in lines})


with isolated_git(), temp_dir("gates-root") as tmp:
    tree = pathlib.Path(tmp) / "tool"
    write(tree, "README.md", f"Example Tool {DASH} the app\n")
    write(tree, "src/app.cpp", f"// {DEFERRAL}: the window\nint app;\n")
    write(tree, "src/clean.cpp", "int clean;\n")
    write(tree, "src/ports.cpp", f"// runs on the {MAKER} console\n")
    write(tree, "theme/tool.uss", ":root { --rail-w: 220px; }\n.rail { width: var(--rail-w); }\n.card { width: 180px; }\n")
    write(tree, "build/tokens.uss", ":root { --gap: 4px; }\n.x { margin: var(--gap); }\n")
    write(tree, "build/skipped.md", f"{DASH}\n")
    write(tree, "out/build/CMakeCache.txt", "CMAKE_BUILD_TYPE:STRING=Release\n")
    write(tree, "out/build/skipped.md", f"{DASH} {MAKER}\n")
    write(tree, "out/build/skipped.uss", ".x { width: 9px; }\n")
    write(tree, "src/build/job.cpp", f"int job; // a {DASH} b\n")
    write(tree, "src/build/ports.cpp", f"// runs on the {MAKER} console\n")
    write(tree, "src/build/panel.uss", ".panel { width: 7px; }\n")
    write(tree, "engine/.git", "gitdir: elsewhere\n")
    write(tree, "engine/nested.md", f"{DASH} {MAKER}\n")

    rc, out, err = run(gates / "style_lint.py", "--root", tree)
    check("style_lint --root finds the tree's faults, also in a source folder named build, and no engine file or build tree",
          rc == 1 and paths(out) == ["README.md", "src/app.cpp", "src/build/job.cpp"], f"rc={rc} out={out} err={err}")
    rc, out, err = run(gates / "style_lint.py", "--root", tree, tree / "src" / "app.cpp", tree / "src" / "clean.cpp")
    check("style_lint with files checks only those files", rc == 1 and paths(out) == ["src/app.cpp"], f"rc={rc} out={out} err={err}")
    rc, out, err = run(gates / "style_lint.py", "--root", tree, "src/clean.cpp", cwd=tree)
    check("style_lint passes a clean file named relative to the current folder", rc == 0 and out == [], f"rc={rc} out={out} err={err}")
    rc, out, err = run(gates / "style_lint.py", "--root", tree, engine / "AGENTS.md")
    check("style_lint refuses a file outside the tree", rc == 2 and "outside the checked tree" in err, f"rc={rc} err={err}")
    write(pathlib.Path(tmp), "outside/src/app.cpp", "int outside;\n")
    rc, out, err = run(gates / "style_lint.py", "--root", tree, "src/app.cpp", cwd=pathlib.Path(tmp) / "outside")
    check("style_lint reads a relative path from the tree when the current folder's file of that name lies outside it",
          rc == 1 and paths(out) == ["src/app.cpp"], f"rc={rc} out={out} err={err}")
    rc, out, err = run(gates / "style_lint.py", "tools/gates/time_bounds_allow.txt", cwd=engine)
    check("style_lint on the engine's allow list alone reports none of its entries as stale", rc == 0 and out == [], f"rc={rc} out={out[:3]} err={err}")

    rc, out, err = run(gates / "console_terms.py", "--root", tree)
    check("console_terms --root finds the tree's fault and allows none of the engine's lines",
          rc == 1 and paths(out) == ["src/build/ports.cpp", "src/ports.cpp"] and not any("allowed line" in line for line in out), f"rc={rc} out={out} err={err}")
    rc, out, err = run(gates / "console_terms.py", "--root", tree, tree / "README.md")
    check("console_terms with a clean file passes", rc == 0 and out == [], f"rc={rc} out={out} err={err}")

    rc, out, err = run(gates / "design_lint.py", "--root", tree)
    check("design_lint --root checks every sheet of the tree outside the build trees, a source folder named build included",
          rc == 1 and paths([o for o in out if not o.startswith("design lint:")]) == ["src/build/panel.uss", "theme/tool.uss"]
          and out[-1] == "design lint: 2 sheets, 2 problems", f"rc={rc} out={out} err={err}")
    rc, out, err = run(gates / "design_lint.py", "--root", tree, tree / "build" / "tokens.uss", tree / "theme")
    check("design_lint checks the named sheets, a generated token sheet among them", rc == 1 and out[-1] == "design lint: 2 sheets, 1 problems", f"rc={rc} out={out} err={err}")
    rc, out, err = run(gates / "design_lint.py")
    check("design_lint without arguments still checks the engine's editor sheets", rc == 0 and out[-1].startswith("design lint: ") and out[-1].endswith(" 0 problems"), f"rc={rc} out={out} err={err}")

    for rel in ("tests/ref/home.rgba", "tests/ref/home.d3d12.rgba", "tests/ref/home.vulkan.rgba"):
        write(tree, rel, "x")
    write(tree, "tools/reference_groups.json", json.dumps([{"dir": "tests/ref", "ext": ".rgba", "tests": ["tool.window"], "own": ["home"]}]))
    refs = engine / "tools" / "ci" / "check_references.py"
    rc, out, err = run(refs, "--groups", "tools/reference_groups.json", cwd=tree)
    check("check_references --groups passes the fixture's complete table", rc == 0 and len(out) == 1 and out[0].startswith("references: 1 reference sets in 1 folders (3 files)"),
          f"rc={rc} out={out} err={err}")
    write(tree, "engine/core/tests/writes.cpp", "write_file(reference, frame);\n")
    rc, out, err = run(refs, "--groups", "tools/reference_groups.json", cwd=tree)
    check("check_references --groups leaves a nested repository's test sources alone", rc == 0, f"rc={rc} out={out} err={err}")
    outer = pathlib.Path(tmp) / "outer"
    outer.mkdir()
    subprocess.run(["git", "init", "-q", str(outer)], check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    write(outer, ".gitignore", "ignored/\n")
    for part in ("tests", "tools"):
        copy_project(tree / part, outer / "ignored" / "tool" / part, layout=True)
    rc, out, err = run(refs, "--groups", "tools/reference_groups.json", cwd=outer / "ignored" / "tool")
    check("check_references --groups reads a tree inside an ignored folder of another work tree", rc == 0 and len(out) == 1 and "(3 files)" in out[0],
          f"rc={rc} out={out} err={err}")
    write(tree, "docs/ref/stray.rgba", "x")
    rc, out, err = run(refs, "--groups", "tools/reference_groups.json", cwd=tree)
    check("check_references --groups names the table it read in a finding", rc == 1 and any("docs/ref: a reference folder that no group of tools/reference_groups.json names" in o for o in out),
          f"rc={rc} out={out} err={err}")
    os.remove(tree / "docs" / "ref" / "stray.rgba")
    rc, out, err = run(refs, "--groups", "tools/reference_groups.json", "--list-tests", cwd=tree)
    check("check_references --groups --list-tests names the table's tests", rc == 0 and out == ["tool.window"], f"rc={rc} out={out} err={err}")
    os.remove(tree / "tests" / "ref" / "home.vulkan.rgba")
    rc, out, err = run(refs, "--groups", tree / "tools" / "reference_groups.json", tree)
    check("check_references --groups finds a missing file of the table", rc == 1 and any('no vulkan file for "home" (home.vulkan.rgba); tests tool.window' in o for o in out), f"rc={rc} out={out} err={err}")
    write(tree, "tools/bad_groups.json", json.dumps([{"dir": "tests/ref", "ext": ".rgba", "tests": ["tool.window"], "colour": ["home"]}]))
    rc, out, err = run(refs, "--groups", "tools/bad_groups.json", cwd=tree)
    check("check_references refuses a table with an unknown key", rc == 2 and "unknown key colour" in err, f"rc={rc} err={err}")

for f in findings:
    print(f"gates_root: {f}")
if not findings:
    print("gates_root: style_lint, console_terms and design_lint check another tree and named files; check_references reads its groups from a file")
sys.exit(1 if findings else 0)
