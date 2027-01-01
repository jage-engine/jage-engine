#!/usr/bin/env python3
"""The start window of a person's editor comes before the editor's first picture and goes with it (manual 14, "The start window").

Usage: start_window.py <jage>. The editor's log has one line for each. Exit 77 (skipped) where a test may open no window."""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools/ci"))
from test_windows import windows_allowed  # noqa: E402

LIMIT_S = 90


def times(log):
    text = log.read_text(encoding="utf-8", errors="replace") if log.is_file() else ""
    return {name: float(seconds) for name, seconds in re.findall(r"start: (window|first picture) ([0-9.]+) s", text)}


def main():
    if not windows_allowed():
        print("start window: skipped, this run may open no window")
        return 77
    jage = sys.argv[1]
    problems = []
    with tempfile.TemporaryDirectory() as made:
        env = dict(os.environ, JAGE_USER_DATA_DIR=made)
        env.pop("JAGE_BATCH", None)
        log = Path(made) / "jage/logs/editor.log"
        given = [jage, "editor", "--started-at", str(time.time_ns() // 1_000_000)]
        with subprocess.Popen(given, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as editor:
            end = time.monotonic() + LIMIT_S
            while "first picture" not in times(log) and editor.poll() is None and time.monotonic() < end:
                time.sleep(0.05)
            seen = times(log)
            editor.terminate()
            try:
                editor.wait(30)
            except subprocess.TimeoutExpired:
                editor.kill()
            said = editor.stdout.read().decode(errors="replace")
        print(f"start window: {seen}")
        if set(seen) != {"window", "first picture"}:
            problems.append(f"the log has {seen or 'neither line'}: the window has to come and to go\n{said[-2000:]}")
        elif seen["window"] > seen["first picture"]:
            problems.append(f"the start window came after the editor's picture: {seen}")
    for problem in problems:
        print("start window:", problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
