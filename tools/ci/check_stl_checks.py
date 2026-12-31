#!/usr/bin/env python3
"""The C++ standard library's own checks in every C++ compile of the engine's build (manual 01, "Standard library checks"; ctest tools.stl_checks).

Usage: check_stl_checks.py <engine binary dir> <libc++|libstdc++|msvc> <off|fast|extensive> <third-party targets, joined by commas>
       check_stl_checks.py --self-test
Third-party targets compile without them over libc++, which names its symbols by the set, and with them over the other two."""
import json
import os
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from check_optimization import find_database, inside, tokens  # noqa: E402

SOURCES = (".cc", ".cpp", ".cxx", ".mm")
MACROS = {"libc++": "_LIBCPP_HARDENING_MODE", "libstdc++": "_GLIBCXX_ASSERTIONS", "msvc": "_MSVC_STL_HARDENING"}


def expected(library, checks):
    return "_LIBCPP_HARDENING_MODE_" + checks.upper() if library == "libc++" else "1"


def check(entries, binary_dir, library, checks, third_party):
    """(errors, commands checked)"""
    macro, errors, count = MACROS[library], [], 0
    for e in entries:
        output = e.get("output", "")
        if not e.get("file", "").lower().endswith(SOURCES) or not output or not inside(os.path.join(e.get("directory", ""), output), binary_dir):
            continue
        count += 1
        target = next((p[:-4] for p in re.split(r"[\\/]", output) if p.endswith(".dir")), "")
        foreign = any(target == name or re.match(re.escape(name) + "[-_]", target) for name in third_party)
        want = None if checks == "off" or (library == "libc++" and foreign) else expected(library, checks)
        found = {w[2:].partition("=")[2] for w in tokens(e) if re.match("[-/]D" + macro + "(=|$)", w)}
        if found != ({want} if want else set()):
            errors.append(f"{e['file']} ({target}): {macro} is {', '.join(sorted(found)) or 'not set'}, expected {want or 'not set'}")
    return errors or ([] if count else [f"no C++ compile command of an object in {binary_dir}"]), count


def self_test():
    failures = []
    build = os.path.abspath(os.sep + "b")

    def entry(target, *flags, file="a.cpp"):
        return {"directory": build, "file": file, "output": f"engine/CMakeFiles/{target}.dir/{file}.o", "arguments": ["c++", *flags, "-c", file]}

    fast, assertions, windows = "-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST", "-D_GLIBCXX_ASSERTIONS=1", "/D_MSVC_STL_HARDENING=1"
    for what, entries, library, checks, ok in (
            ("our target with the set", [entry("jage_core", fast)], "libc++", "fast", True), ("our target without it", [entry("jage_core")], "libc++", "fast", False),
            ("our target with another set", [entry("jage_core", fast)], "libc++", "extensive", False), ("third-party code over libc++", [entry("lib_a"), entry("lib-b")], "libc++", "fast", True),
            ("third-party code over libstdc++ without it", [entry("lib_a")], "libstdc++", "fast", False), ("third-party code over libstdc++", [entry("lib_a", assertions)], "libstdc++", "fast", True),
            ("a Windows command", [entry("jage_core", windows)], "msvc", "extensive", True), ("a Windows command without it", [entry("jage_core")], "msvc", "extensive", False),
            ("the checks off", [entry("jage_core")], "libc++", "off", True), ("the checks off and set", [entry("jage_core", fast)], "libc++", "off", False),
            ("a C source", [entry("jage_core", fast), entry("jage_core", file="b.c")], "libc++", "fast", True), ("no C++ source", [entry("jage_core", file="b.c")], "libc++", "fast", False)):
        if (not check(entries, build, library, checks, ["lib"])[0]) != ok:
            failures.append(what)
    for f in failures:
        print("stl checks self-test: " + f)
    print(f"stl checks self-test: {len(failures)} finding(s)")
    return 1 if failures else 0


def main(argv):
    if argv[1:] == ["--self-test"]:
        return self_test()
    if len(argv) != 5 or argv[2] not in MACROS:
        print(__doc__)
        return 2
    database = find_database(argv[1])
    if database is None:
        print(f"stl checks: no compile_commands.json in {argv[1]} or above it")
        return 1
    with open(database, encoding="utf-8") as f:
        errors, count = check(json.load(f), argv[1], argv[2], argv[3], [n for n in argv[4].split(",") if n])
    for e in errors[:20]:
        print("stl checks: " + e)
    print(f"stl checks: {count} C++ compile commands over {argv[2]}, set {argv[3]}, {len(errors)} wrong")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
