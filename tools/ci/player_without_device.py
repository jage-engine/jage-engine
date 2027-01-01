"""Every player test but the declared ones passes or skips on a machine without a graphics device (manual 01, "Test presets").

Runs the build tree's player.* tests again with JAGE_RHI_NO_NATIVE_DEVICE=1, the switch that hides the device as the Linux lanes lack
one, and names each that neither passed nor skipped: it either skips where no device is declared (exit 77 with SKIP_RETURN_CODE, or the
helpers of jage/test/test.hpp, tools/ci/graphics_device.py and cmake/JageTestDevice.cmake) or is named in player/needs-device.txt, which
jage_player_test_needs_device writes on macOS and Windows, where every machine has a device.
"""
from __future__ import annotations

import os
import pathlib
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_temp import temp_dir  # noqa: E402

# "<n> - <name> (<status>)", then the test's labels
_FAILED = re.compile(r"^\s*\d+ - (\S+) \(([^)]+)\)(\s.*)?$")
# "<i>/<n> Test #<k>: <name> ...", the line a test's output follows, and the lines that end it
_RESULT = re.compile(r"^\s*\d+/\d+ Test\s+#\d+: (\S+) ")
_START = re.compile(r"^\s*Start\s+\d+: ")


def declared(needs_device: pathlib.Path) -> list[str]:
    if not needs_device.is_file():
        return []
    return sorted({line.strip() for line in needs_device.read_text(encoding="utf-8").splitlines() if line.strip()})


def failures_without_device(ctest: str, build_root: pathlib.Path, needs_device: pathlib.Path, jobs: int = 4) -> tuple[list[str], str]:
    env = dict(os.environ, JAGE_RHI_NO_NATIVE_DEVICE="1")
    command = [ctest, "--test-dir", str(build_root), "-R", r"^player\.", "-j", str(jobs), "--output-on-failure"]
    names = declared(needs_device)
    if names:
        command += ["-E", "^(" + "|".join(re.escape(n) for n in names) + ")$"]
    run = subprocess.run(command, env=env, capture_output=True, text=True)
    out = run.stdout + run.stderr
    found: list[str] = []
    listing = False
    for line in out.splitlines():
        if line.startswith("The following tests FAILED:"):
            listing = True
            continue
        if listing:
            m = _FAILED.match(line)
            if m is None:
                break
            found.append(f"{m.group(1)} ({m.group(2)})")
    if run.returncode != 0 and not found:
        found.append(f"ctest exit {run.returncode} without a failed test listed")
    return found, out


def outputs(found: list[str], out: str) -> str:
    """What each failed test printed, its last 60 lines."""
    names = {f.split(" ")[0] for f in found}
    blocks: dict[str, list[str]] = {}
    name = ""
    for line in out.splitlines():
        m = _RESULT.match(line)
        if m or _START.match(line) or line.startswith("The following tests FAILED:"):
            name = m.group(1) if m and m.group(1) in names else ""
        if name:
            blocks.setdefault(name, []).append(line)
    return "\n".join(line for block in blocks.values() for line in (block if len(block) <= 61 else [block[0], *[line for line in block[1:-60] if "FAIL" in line], *block[-60:]]))


def report(found: list[str]) -> None:
    for f in found:
        print(f"{f}: fails without a graphics device; skip where none is declared (exit 77 with SKIP_RETURN_CODE, or the device helpers) "
              f"or name it with jage_player_test_needs_device, for macOS and Windows only")


def self_test(cmake: str, ctest: str, generator: str = "", make_program: str = "") -> bool:
    with temp_dir("player-without-device") as tmp:
        src = pathlib.Path(tmp) / "src"
        src.mkdir()
        (src / "fail.cmake").write_text("message(FATAL_ERROR \"its own words\")\n", encoding="utf-8")
        (src / "skip.cmake").write_text("cmake_language(EXIT 77)\n", encoding="utf-8")
        (src / "switch.cmake").write_text('if(NOT "$ENV{JAGE_RHI_NO_NATIVE_DEVICE}" STREQUAL "1")\n    message(FATAL_ERROR "the switch is not set")\nendif()\n',
                                          encoding="utf-8")
        (src / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.20)\nproject(guard NONE)\nenable_testing()\n"
            "add_test(NAME player.undeclared COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_SOURCE_DIR}/fail.cmake)\n"
            "set_property(TEST player.undeclared APPEND PROPERTY LABELS managed)\n"
            "add_test(NAME player.declared COMMAND ${CMAKE_COMMAND} -E false)\n"
            "set_property(TEST player.declared APPEND PROPERTY LABELS managed)\n"
            "add_test(NAME player.skips COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_SOURCE_DIR}/skip.cmake)\n"
            "set_tests_properties(player.skips PROPERTIES SKIP_RETURN_CODE 77)\n"
            "add_test(NAME player.sees_the_switch COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_SOURCE_DIR}/switch.cmake)\n"
            "add_test(NAME other.fails COMMAND ${CMAKE_COMMAND} -E false)\n", encoding="utf-8")
        build = pathlib.Path(tmp) / "build"
        configure = [cmake, "-S", str(src), "-B", str(build)]
        if generator:
            configure += ["-G", generator]
        if make_program:
            configure.append(f"-DCMAKE_MAKE_PROGRAM={make_program}")
        conf = subprocess.run(configure, capture_output=True, text=True)
        if conf.returncode != 0:
            print(f"FAIL the self-test project did not configure: {conf.stdout[-1000:]} {conf.stderr[-1000:]}")
            return False
        needs = pathlib.Path(tmp) / "needs-device.txt"
        needs.write_text("player.declared\n", encoding="utf-8")
        found, out = failures_without_device(ctest, build, needs, jobs=1)
        if found != ["player.undeclared (Failed)"] or "its own words" not in outputs(found, out):
            print(f"FAIL the guard named {found}, not only player.undeclared:\n{out[-2000:]}")
            return False
    print("player_without_device self-test passed")
    return True


def main() -> int:
    if 4 <= len(sys.argv) <= 6 and sys.argv[1] == "--self-test":
        return 0 if self_test(*sys.argv[2:]) else 1
    if len(sys.argv) != 4:
        print("usage: player_without_device.py <ctest> <build_root> <needs-device.txt> | --self-test <cmake> <ctest> [<generator> [<make_program>]]")
        return 2
    found, out = failures_without_device(sys.argv[1], pathlib.Path(sys.argv[2]).resolve(), pathlib.Path(sys.argv[3]))
    if found:
        report(found)
        print(outputs(found, out) or out[-6000:])
        return 1
    print("player tests without a graphics device: each passes, skips or is declared in needs-device.txt")
    return 0


if __name__ == "__main__":
    sys.exit(main())
