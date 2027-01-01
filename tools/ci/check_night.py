#!/usr/bin/env python3
"""The parts of .github/workflows run every test once (manual 01, "CI"): check_night.py <ctest> <build tree>.

Every test of the build tree is in exactly one part of each preset the two workflows split: the tests that draw in the night's parts of
linux-clang, the others in every push. Exit 1 names a test that is in no part or in two."""
import json
import pathlib
import re
import subprocess
import sys

WORKFLOWS = pathlib.Path(__file__).resolve().parents[2] / ".github/workflows"
CELL = re.compile(r"(\w+): (?:&(\w+) )?(?:'([^']*)'|\*(\w+)|([^,}]+))")


def setting(text, name):
    return re.search(rf"(?m)^  {name}: (\S+)$", text)[1]


def rows(text):
    """[{key: value}] of the matrix rows `- { key: value, ... }` of a workflow, each with the job it stands in"""
    found, anchors, job = [], {}, ""
    for line in text[text.index("\njobs:\n"):].splitlines():
        if named := re.fullmatch(r"  ([a-z]+):", line):
            job = named[1]
        if cells := re.fullmatch(r"\s+- \{ (.*) \}", line):
            row = {"job": job}
            for key, anchor, quoted, alias, plain in CELL.findall(cells[1]):
                row[key] = anchors[alias] if alias else quoted or plain.strip()
                if anchor:
                    anchors[anchor] = row[key]
            found.append(row)
    return found


def gaps(tests, parts, wanted):
    """what is wrong with parts [(only, not)] that together run each test `wanted` accepts once and no other"""
    said = []
    for test in tests:
        count = sum(bool(re.search(only, test)) and not re.search(leave, test) for only, leave in parts)
        if count != bool(wanted(test)):
            said.append(f"{test} is in {count} parts, not in {int(wanted(test))}")
    return said


def check(build, night, tests):
    said = [f"{name} is not the same in build.yml and nightly.yml" for name in ("DRAWING", "LEFT_OUT") if setting(build, name) != setting(night, name)]
    drawing, left_out = setting(build, "DRAWING"), setting(build, "LEFT_OUT")
    groups = {}
    for text in (build, night):
        for row in rows(text):
            groups.setdefault(row.get("preset", "build.yml"), []).append((row["only"], f"{row['not']}|{left_out}" + ("" if row["job"] == "linux" else f"|{drawing}")))
    if "linux-clang" not in groups or "build.yml" not in groups:
        return [*said, f"the workflows split {sorted(groups)}"]
    for preset, parts in groups.items():
        linux = preset.startswith("linux-")
        draws = preset == "linux-clang"
        said += [f"{preset}: {gap}" for gap in gaps(tests, parts, lambda t: not re.search(left_out, t) and (bool(re.search(drawing, t)) == draws or (linux and not draws)))]
    return said


def main():
    build, night = ((WORKFLOWS / name).read_text(encoding="utf-8") for name in ("build.yml", "nightly.yml"))
    if sys.argv[1:] == ["--names"]:
        tests = sys.stdin.read().split()
    else:
        listed = subprocess.run([sys.argv[1], "--show-only=json-v1"], cwd=sys.argv[2], capture_output=True, check=True, encoding="utf-8").stdout
        tests = [test["name"] for test in json.loads(listed)["tests"]]
    said = check(build, night, tests)
    first = next(row["only"] for row in rows(night) if row.get("preset") == "linux-clang")
    for what, changed in (("a part that is gone", night.replace(first, "^none$")), ("a part that runs twice", night.replace(first, "."))):
        if check(build, changed, tests) == said:
            said.append(f"{what} is not found")
    print("\n".join(said[:60]) or f"the parts run each of {len(tests)} tests once")
    return 1 if said or not tests else 0


if __name__ == "__main__":
    sys.exit(main())
