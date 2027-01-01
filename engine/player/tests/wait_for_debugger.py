"""player.wait_for_debugger: jage play and jage serve with --wait-for-debugger name their process, stand before the game's first line and end at the
interrupt key with none of the game run; they run Debug code and refuse Release code (manual 22, "Wait for a debugger"). With the word `window`, on a
display of its own (player.virtual_wait_for_debugger), the window's close ends the wait. HANG_S is a hang guard: the times are printed.

usage: wait_for_debugger.py <jage> [window]
"""
import ctypes
import json
import os
import re
import signal
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from child_stop import start_child, stop_children  # noqa: E402
from graphics_device import device_declared, no_device  # noqa: E402
from test_temp import temp_dir  # noqa: E402
from test_windows import window_mode, windows_allowed  # noqa: E402

HANG_S = 300
TITLE = "WaitsForADebugger"
RAN = "the game's first line ran"
GAME = """[assembly: Jage.Game(typeof(Waits.Game))]
namespace Waits;
public sealed class Game : Jage.IGame {
    public void Setup(Jage.GameSetup game) => Jage.Log.Info("waits", "the game's first line ran");
}
"""
cli = sys.argv[1]
window = sys.argv[2:] == ["window"]


def text(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read()


def made(folder, code):
    for name in ("source", "scenes/main"):
        os.makedirs(os.path.join(folder, name))
    with open(os.path.join(folder, "project.json"), "w", encoding="utf-8") as f:
        json.dump({"format": "jage-project", "version": 1, "name": TITLE, "documents": [{"name": "main", "kind": "scene", "path": "scenes/main", "boot": True, "persistent": False}],
                   "settings": {"default_licence": "proprietary"}, "profiles": [{"name": "desktop", "settings": {}}, {"name": "server", "settings": {}}]}, f)
    with open(os.path.join(folder, "scenes", "main", "scene.json"), "w", encoding="utf-8") as f:
        json.dump({"format": "jage-scene", "version": 1, "name": "main", "entities": []}, f)
    if code:
        with open(os.path.join(folder, "source", "Game.cs"), "w", encoding="utf-8") as f:
            f.write(GAME)
    return folder


def refused(words, *command):
    done = subprocess.run([cli, *command], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=HANG_S)
    assert done.returncode == 2 and words in done.stdout, (command, done.returncode, done.stdout[-2000:])


def waits(log, command, env, end):
    """Starts `command`, lets it wait and ends it with `end`, which gets the game's process: its exit code and what it said."""
    with open(log, "wb") as out:
        run = start_child([cli, *command], env=env, stdin=subprocess.DEVNULL, stdout=out, stderr=out, pid_file=log + ".pid")
        try:
            limit = time.monotonic() + HANG_S
            while (found := re.search(r"attach a \.NET debugger to process (\d+)", text(log))) is None:
                if window and run.poll() is not None and no_device(text(log)) and not device_declared():
                    print("no graphics device: no window to close")
                    sys.exit(77)
                assert run.poll() is None and RAN not in text(log) and time.monotonic() < limit, (command, run.returncode, text(log)[-2000:])
                time.sleep(0.05)
            process = int(text(log + ".pid"))
            assert int(found[1]) == process, (found[0], process)
            time.sleep(1)
            assert run.poll() is None, (command, run.returncode, text(log)[-2000:])
            since = time.monotonic()
            end(process)
            code = run.wait(HANG_S)
        finally:
            stop_children([run])
    said = text(log)
    print(f"{command[0]}: waited in process {process} and ended with exit code {code} after {time.monotonic() - since:.2f} s", flush=True)
    assert RAN not in said and "did not stop within" not in said, said[-2000:]
    return code, said


def close_window(_process):
    shown = subprocess.run(["xdotool", "search", "--sync", "--onlyvisible", "--name", TITLE], capture_output=True, text=True, timeout=HANG_S, check=True)
    subprocess.run(["xdotool", "windowactivate", "--sync", shown.stdout.split()[-1], "key", "alt+F4"], check=True, timeout=HANG_S)


def main():
    with temp_dir("wait-for-debugger") as tmp:
        game = made(os.path.join(tmp, "game"), True)
        env = dict(os.environ, JAGE_USER_DATA_DIR=os.path.join(tmp, "data"))
        if window:
            if not windows_allowed():
                print("no window may open: the close of one is not checked")
                return 77
            for name in ("CI", "JAGE_BATCH"):
                env.pop(name, None)
            code, said = waits(os.path.join(tmp, "window.log"), ["play", game, *window_mode(), "--wait-for-debugger"], env, close_window)
            assert code == 0 and "Close the window" in said, (code, said[-2000:])
            return 0
        for command in ("play", "serve"):
            refused("--wait-for-debugger runs the project's C# as Debug code", command, game, "--wait-for-debugger", "--code", "release")
            refused("this project has no C# code", command, made(os.path.join(tmp, "empty-" + command), False), "--wait-for-debugger")
        if os.name == "nt" and not ctypes.windll.kernel32.GetConsoleCP():
            ctypes.windll.kernel32.AllocConsole()  # the key reaches only a process group on the caller's console
        interrupt = signal.SIGINT if os.name == "posix" else signal.CTRL_BREAK_EVENT  # a child's own process group gets no Ctrl+C on Windows
        for command in (["play", game, "--headless", "--wait-for-debugger"], ["serve", game, "--wait-for-debugger"]):
            code, said = waits(os.path.join(tmp, command[0] + ".log"), command, env, lambda process: os.kill(process, interrupt))
            assert code == 0 and "Press Ctrl+C" in said, (command, code, said[-2000:])
            assert ("--debug: the runtime's debugger" in said) == (command[0] == "serve"), said[-2000:]
        built = [name for name in os.listdir(os.path.join(game, "cache", "code", "csharp")) if name.startswith("out")]
        assert len(built) == 2 and all("debug" in name for name in built), built
    return 0


if __name__ == "__main__":
    sys.exit(main())
