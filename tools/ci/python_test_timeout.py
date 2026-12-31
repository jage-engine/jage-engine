#!/usr/bin/env python3
"""A Python ctest killed at its TIMEOUT shows what it printed before the kill (manual 01, "Python tests").

Builds a small ctest project that includes cmake/JagePythonTest.cmake and registers one script twice: through jage_python_test and
through a bare interpreter. The script prints its step, then sleeps past a 10 s TIMEOUT. The jage_python_test entry must show the step
in ctest's output after the timeout (its flags make stdout unbuffered); the bare entry, the red case, must lose it, as a script
printing into ctest's pipe did before.
Usage: python_test_timeout.py <cmake> <ctest> <JagePythonTest.cmake> [<generator> [<make_program>]]. Exit 1 with the reason otherwise."""
from __future__ import annotations

import os
import pathlib
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_temp import temp_dir  # noqa: E402

STEP = "python-test-timeout: step one reached"


def run(cmake: str, ctest: str, module: str, generator: str = "", make_program: str = "") -> str:
    """'' when the flagged entry shows its step after the kill and the bare one does not, else the reason."""
    with temp_dir("python-test-timeout") as tmp:
        src = pathlib.Path(tmp) / "src"
        src.mkdir()
        (src / "step.py").write_text(f"import time\nprint({STEP!r})\ntime.sleep(120)\n", encoding="utf-8")
        (src / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.20)\nproject(python_test_timeout NONE)\nenable_testing()\n"
            "find_package(Python3 COMPONENTS Interpreter REQUIRED)\n"
            f"include([==[{pathlib.Path(module).as_posix()}]==])\n"
            "jage_python_test(NAME flagged COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/step.py)\n"
            "add_test(NAME bare COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/step.py)\n"
            "set_tests_properties(flagged bare PROPERTIES TIMEOUT 10)\n", encoding="utf-8")
        build = pathlib.Path(tmp) / "build"
        configure = [cmake, "-S", str(src), "-B", str(build), f"-DPython3_EXECUTABLE={sys.executable}"]
        if generator:
            configure += ["-G", generator]
        if make_program:
            configure.append(f"-DCMAKE_MAKE_PROGRAM={make_program}")
        conf = subprocess.run(configure, capture_output=True, text=True, timeout=120)
        if conf.returncode != 0:
            return f"the project did not configure: {conf.stdout[-1000:]} {conf.stderr[-1000:]}"
        env = {k: v for k, v in os.environ.items() if k != "PYTHONUNBUFFERED"}
        outputs = {}
        for name in ("flagged", "bare"):
            done = subprocess.run([ctest, "--test-dir", str(build), "-R", f"^{name}$", "--output-on-failure"], env=env,
                                  capture_output=True, text=True, timeout=120)
            outputs[name] = done.stdout + done.stderr
            if "Timeout" not in outputs[name]:
                return f"{name} did not time out at 10 s:\n{outputs[name][-2000:]}"
        if STEP not in outputs["flagged"]:
            return f"the jage_python_test entry was killed at its limit and shows nothing of what it printed:\n{outputs['flagged'][-2000:]}"
        if STEP in outputs["bare"]:
            return f"the bare interpreter's entry shows its step, so this machine cannot show the loss:\n{outputs['bare'][-2000:]}"
    return ""


def main() -> int:
    if not 4 <= len(sys.argv) <= 6:
        print(__doc__.splitlines()[-1])
        return 2
    failed = run(*sys.argv[1:])
    if failed:
        print(f"FAIL {failed}")
        return 1
    print("python_test_timeout: a jage_python_test entry killed at its 10 s limit shows its step, a bare interpreter's entry loses it")
    return 0


if __name__ == "__main__":
    sys.exit(main())
