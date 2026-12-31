#!/usr/bin/env python3
"""Every ctest entry has a limit, and one that stands fails by its name while the rest runs on (manual 01, "Test limits").

Reads the entries of a build tree: each has a TIMEOUT and hands it to its program as JAGE_TEST_LIMIT_S. Then it configures a small
ctest project with cmake/JageTestLimits.cmake, a floor of 4 s and one measured test, whose first test prints a line and stands.
Usage: test_limits.py <cmake> <ctest> <JageTestLimits.cmake> <build tree> [<generator> [<make_program>]]. Exit 1 with the reason otherwise."""
from __future__ import annotations

import json
import os
import pathlib
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_temp import temp_dir  # noqa: E402

STEP = "test-limits: the last line before it stands"


def limits(ctest: str, build: str) -> dict[str, tuple[float, str]]:
    """The TIMEOUT and the JAGE_TEST_LIMIT_S of every entry of a build tree."""
    listed = subprocess.run([ctest, "--test-dir", build, "--show-only=json-v1"], capture_output=True, text=True, timeout=300, check=True).stdout
    found = {}
    for test in json.loads(listed[listed.index("{"):])["tests"]:
        values = {p["name"]: p["value"] for p in test.get("properties", [])}
        told = [v.partition("=")[2] for v in values.get("ENVIRONMENT", []) if v.startswith("JAGE_TEST_LIMIT_S=")]
        found[test["name"]] = (float(values.get("TIMEOUT", 0)), told[-1] if told else "")
    return found


def small_project(cmake: str, ctest: str, module: str, generator: str, make_program: str) -> str:
    """'' when the standing test ends at its limit by name with its line, and the tests after it run; else the reason."""
    with temp_dir("test-limits") as tmp:
        src = pathlib.Path(tmp) / "src"
        (src / "sub").mkdir(parents=True)
        (src / "stand.py").write_text(f"import time\nprint({STEP!r}, flush=True)\ntime.sleep(120)\n", encoding="utf-8")
        (src / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 4.0)\nproject(test_limits NONE)\nenable_testing()\n"
            f"include([==[{pathlib.Path(module).as_posix()}]==])\n"
            'set(JAGE_TEST_LIMIT_FLOOR 4)\nset(JAGE_TEST_LONGEST_PASSES "slow.measured 50 70" "slow.short 1 1")\n'
            f"add_test(NAME stands COMMAND [==[{pathlib.Path(sys.executable).as_posix()}]==] ${{CMAKE_CURRENT_SOURCE_DIR}}/stand.py)\n"
            "add_subdirectory(sub)\njage_test_limits(\"${CMAKE_CURRENT_SOURCE_DIR}\")\n", encoding="utf-8")
        (src / "sub" / "CMakeLists.txt").write_text(
            "foreach(name slow.measured slow.short own)\n    add_test(NAME ${name} COMMAND ${CMAKE_COMMAND} -E echo ran)\nendforeach()\n"
            "set_tests_properties(own PROPERTIES TIMEOUT 7)\n", encoding="utf-8")
        build = str(pathlib.Path(tmp) / "build")
        configure = [cmake, "-S", str(src), "-B", build] + (["-G", generator] if generator else []) + ([f"-DCMAKE_MAKE_PROGRAM={make_program}"] if make_program else [])
        done = subprocess.run(configure, capture_output=True, text=True, timeout=120)
        if done.returncode != 0:
            return f"the project did not configure: {done.stdout[-1000:]} {done.stderr[-1000:]}"
        measured = 140 if os.name == "nt" else 100
        want = {"stands": (4, "4"), "slow.measured": (measured, str(measured)), "slow.short": (4, "4"), "own": (7, "7")}
        if (got := limits(ctest, build)) != want:
            return f"the limits are {got}, not {want}"
        done = subprocess.run([ctest, "--test-dir", build, "--output-on-failure"], capture_output=True, text=True, timeout=120)
        text = done.stdout + done.stderr
        if done.returncode == 0 or not re.search(r"\bstands \.+\*\*\*Timeout", text) or STEP not in text:
            return f"the standing test did not end at its limit by name with what it printed:\n{text[-2000:]}"
        if len(re.findall(r" (?:slow\.measured|slow\.short|own) \.+ +Passed", text)) != 3:
            return f"the tests after the standing one did not run:\n{text[-2000:]}"
    return ""


def main() -> int:
    if not 5 <= len(sys.argv) <= 7:
        print(__doc__.splitlines()[-1])
        return 2
    cmake, ctest, module, build = sys.argv[1:5]
    entries = limits(ctest, build)
    failed = [f"{name} has no limit" for name, (limit, _) in sorted(entries.items()) if limit <= 0]
    failed += [f"{name} ends at {limit:g} s and tells its program {told or 'nothing'}" for name, (limit, told) in sorted(entries.items()) if limit > 0 and (not told or float(told) != limit)]
    reason = small_project(cmake, ctest, module, *(sys.argv[5:] + ["", ""])[:2])
    for line in failed + ([reason] if reason else []):
        print(f"FAIL {line}")
    if failed or reason or not entries:
        return 1
    print(f"test_limits: {len(entries)} tests have a limit, a test that stands ends by its name with its last line and the rest runs on")
    return 0


if __name__ == "__main__":
    sys.exit(main())
