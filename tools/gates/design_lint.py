#!/usr/bin/env python3
"""Design-system lint: stylesheets use tokens, never raw values.

Every declaration of a checked .uss sheet outside its :root token block must express sizes
(px) and colours (#hex, rgb(), names) through var(--token). A :root block is the only place
raw values live. Exit 1 with the offending lines; the CI gate and `jage editor --lint` run it.
Usage: design_lint.py [--root <tree>] [<sheet or folder> ...] (tools/gates/gate_args.py). Without arguments it checks
engine/editor/**/*.uss of the engine checkout but the fixture projects of engine/editor/tests/fixtures, which are a game's sheets; with --root alone every sheet of that tree (without <tree>/build, a build tree
holding a CMakeCache.txt, .git, cache, node_modules, .claude and nested repositories; a source folder named build is read); with paths the named sheets and the sheets below the named folders,
as another program checks its own sheet and the tokens it generates from the engine's.
"""
import os
import pathlib
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gate_args  # noqa: E402

ENGINE = pathlib.Path(__file__).resolve().parents[2]


def sheets(root, only):
    """The .uss files to check, sorted: below the named paths, else the whole tree (another tree) or engine/editor (the engine)."""
    fixtures = None
    if only is None:
        bases = [root / "engine" / "editor"] if root == ENGINE else [root]
        if root == ENGINE:
            fixtures = root / "engine" / "editor" / "tests" / "fixtures"
    else:
        bases = [root / o for o in sorted(only)]
    out = []
    for base in bases:
        if base.is_file():
            out.append(base)
            continue
        for folder, dirs, files in os.walk(base):
            here = pathlib.Path(folder)
            dirs[:] = [d for d in gate_args.walk_dirs(root, here, dirs) if here / d != fixtures]
            out += [here / f for f in sorted(files) if f.endswith(".uss")]
    return sorted(set(out))


RAW = re.compile(r"(?<![\w-])(-?\d+(?:\.\d+)?px|#[0-9a-fA-F]{3,8}|rgba?\()")
NAMED = re.compile(r"(?<![\w-])(black|white|red|green|blue|yellow|cyan|magenta|gr[ae]y|silver|orange|purple|lime|navy|teal|maroon|olive)(?![\w-])")
ALLOWED_RAW = {"0px"}


def lint(path):
    text = open(path, encoding="utf-8").read()
    text = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), text, flags=re.S)
    problems = []
    line_no = 1
    pos = 0
    while True:
        open_brace = text.find("{", pos)
        if open_brace < 0:
            break
        selector = text[pos:open_brace].strip()
        close = text.find("}", open_brace)
        body = text[open_brace + 1:close]
        line_no += text[pos:open_brace].count("\n")
        body_start_line = line_no
        if selector != ":root":
            for i, decl in enumerate(body.split(";")):
                decl = decl.strip()
                if not decl or ":" not in decl:
                    continue
                prop, value = decl.split(":", 1)
                prop = prop.strip()
                if prop.startswith("--"):
                    problems.append((body_start_line, "%s: variables live in :root only" % selector))
                    continue
                color = prop.endswith("color") or prop in ("text-shadow", "text-outline", "box-shadow")
                for raw in RAW.findall(value) + (NAMED.findall(value) if color else []):
                    if raw in ALLOWED_RAW:
                        continue
                    problems.append((body_start_line + body[:body.find(decl)].count("\n"), "%s { %s: %s } raw value %s, use a token" % (selector, prop, value.strip(), raw)))
        line_no += body.count("\n")
        pos = close + 1
    return problems


def main():
    root, only = gate_args.parse(sys.argv[1:], ENGINE)
    found = sheets(root, only)
    failed = 0
    for sheet in found:
        for line, msg in lint(str(sheet)):
            print("%s:%d: %s" % (sheet.relative_to(root).as_posix(), line, msg))
            failed += 1
    if not found:
        print("design lint: no stylesheets found under %s" % ", ".join(sorted(only)) if only else "design lint: no stylesheets found")
        return 1
    print("design lint: %d sheets, %d problems" % (len(found), failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
