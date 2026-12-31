"""player.failed_start: a game whose Setup throws or whose assembly is missing ends jage play, jage serve and a built player with exit code 3,
and SIGTERM ends each of them while Setup does not come back (manual 26, "Quit and close"). HANG_S is a hang guard, not a measure: the
times are printed. The run in a window, whose box waits for a click, is a case of player.startup in the GUI job."""
import os
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402

HANG_S = 120
cli, project, assembly, layout, exe_name = sys.argv[1:]


def ended(process, since, what):
    try:
        process.wait(HANG_S)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()
        raise AssertionError(f"{what}: still running after {HANG_S} s") from None
    print(f"{what}: exit code {process.returncode} after {time.monotonic() - since:.2f} s", flush=True)
    return process.returncode


def start(command, hook, out):
    return subprocess.Popen(command, env=dict(os.environ, JAGE_TESTGAME_HOOK=hook), stdin=subprocess.DEVNULL, stdout=out, stderr=out)


def text(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read()


def said(process, path, line):
    end = time.monotonic() + HANG_S
    while line not in text(path):
        assert process.poll() is None, (line, process.returncode, text(path)[-2000:])
        assert time.monotonic() < end, (line, text(path)[-2000:])
        time.sleep(0.05)


with temp_dir("failed-start") as tmp:
    # a host without a graphics device (Linux in CI) has no --offscreen run
    play = [cli, "play", project, "--offscreen", "--size", "320x180", "--frames", "600"]
    if not layout:
        play = [cli, "play", project, "--headless", "--frames", "600"]
    serve = [cli, "serve", project]
    runs = {"play": [*play, "--assembly", assembly], "serve": [*serve, "--assembly", assembly]}
    if layout:
        built = os.path.join(tmp, "built")
        copy_project(layout, built, layout=True)
        runs["built player"] = [os.path.join(built, exe_name), "--offscreen", "--size", "320x180", "--frames", "600"]
    cases = [(f"{name}, Setup throws", command, "throw", "JAGE_TESTGAME_HOOK=throw") for name, command in runs.items()]
    missing = os.path.join(tmp, "Missing.dll")
    cases += [(f"{name}, no game assembly", [*command, "--assembly", missing], "", "Missing.dll") for name, command in (("play", play), ("serve", serve))]
    for number, (what, command, hook, line) in enumerate(cases):
        log = os.path.join(tmp, f"end-{number}.log")
        with open(log, "wb") as out:
            since = time.monotonic()
            code = ended(start(command, hook, out), since, what)
        assert code == 3 and line in text(log) and "Error code 3" in text(log), (what, code, text(log)[-2000:])
    if os.name == "posix":
        for name, command in runs.items():
            log = os.path.join(tmp, f"term-{name}.log")
            with open(log, "wb") as out:
                process = start(command, "setup-waits", out)
                try:
                    said(process, log, "Setup waits")
                    since = time.monotonic()
                    process.terminate()
                    code = ended(process, since, f"{name}, SIGTERM while Setup waits")
                finally:
                    if process.poll() is None:
                        process.kill()
            assert code == 4 and "the game's load did not stop within" in text(log), (name, code, text(log)[-2000:])
