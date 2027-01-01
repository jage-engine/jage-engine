"""player.virtual_window_fit: a game that asks for 1280x720 opens whole inside the screen left beside a taskbar, title bar included and in its own shape
(manual 26, "The window and the screen"); one whose size fits opens as large as it asks, and so does a size the caller names. Runs on a virtual X server.

usage: window_fit.py <jage> <project> <screen width> <screen height>
"""
import json
import os
import re
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from child_stop import start_child, stop_children  # noqa: E402
from graphics_device import no_device, skip_without_device  # noqa: E402
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402
from test_windows import windows_allowed  # noqa: E402

HANG_S = 120.0  # a hang guard, not a measure


def said(*command: str) -> str:
    return subprocess.run(command, capture_output=True, text=True, timeout=HANG_S).stdout


def place(window: str) -> tuple[int, int, int, int, int, int, int, int] | None:
    """x, y, width and height of the window's content and what its manager put left, right, above and below it."""
    info = said("xwininfo", "-id", window)
    numbers = [re.search(rf"{name}:\s+(-?\d+)", info) for name in ("Absolute upper-left X", "Absolute upper-left Y", "Width", "Height")]
    frame = re.search(r"= (\d+), (\d+), (\d+), (\d+)", said("xprop", "-id", window, "_NET_FRAME_EXTENTS"))
    return None if frame is None or None in numbers else tuple(int(n[1]) for n in numbers) + tuple(int(n) for n in frame.groups())


def opened(jage: str, project: str, root: str, name: str, asked: tuple[int, int], screen: tuple[int, int], *more: str) -> tuple[tuple[int, int], tuple[int, int]]:
    """The content's size and the largest the screen has room for beside the frame."""
    copy = os.path.join(root, name)
    copy_project(project, copy)
    path = os.path.join(copy, "project.json")
    with open(path, encoding="utf-8") as f:
        settings = json.load(f)
    settings["settings"]["player"].update(product_name=name, default_width=asked[0], default_height=asked[1])
    with open(path, "w", encoding="utf-8") as f:
        json.dump(settings, f)
    env = {k: v for k, v in os.environ.items() if k not in ("CI", "JAGE_BATCH")}
    env.update(JAGE_USER_DATA_DIR=os.path.join(root, "data"), JAGE_USER_CACHE_DIR=os.path.join(root, "cache"))
    log = os.path.join(root, f"{name}.log")
    with open(log, "w", encoding="utf-8") as out:
        player = start_child([jage, "play", copy, *more], stdout=out, stderr=subprocess.STDOUT, env=env)
        try:
            end, last, still = time.monotonic() + HANG_S, None, 0
            # the same place ten times in a row: the window manager framed it and the player answered
            while still < 10:
                if player.poll() is not None or time.monotonic() > end:
                    with open(log, encoding="utf-8") as f:
                        text = f.read()
                    if no_device(text):
                        skip_without_device("the window of a game", text)
                    sys.exit(f"{name}: no window stood still (exit {player.poll()}, last {last})\n{text[-4000:]}")
                found = said("xdotool", "search", "--onlyvisible", "--name", f"^{name}$").split()
                now = place(found[-1]) if found else None
                still = still + 1 if now is not None and now == last else 0
                last = now
                time.sleep(0.1)
        finally:
            stop_children([player], 10.0)
    x, y, width, height, left, right, top, bottom = last
    print(f"{name}: asked {asked[0]}x{asked[1]} {' '.join(more)} on {screen[0]}x{screen[1]}: {width}x{height} at {x},{y}, around it {left} {right} {top} {bottom}", flush=True)
    inside = x - left >= 0 and y - top >= 0 and x + width + right <= screen[0] and y + height + bottom <= screen[1]
    if not more and not inside:
        sys.exit(f"{name}: the window reaches out of the screen")
    return (width, height), (screen[0] - left - right, screen[1] - top - bottom)


def main() -> int:
    jage, project, screen = sys.argv[1], sys.argv[2], (int(sys.argv[3]), int(sys.argv[4]))
    if not windows_allowed():
        print("no window may open: its size is not checked")
        return 0
    with temp_dir("player-window-fit") as root:
        (width, height), _ = opened(jage, project, root, "Fitted", (1280, 720), screen)
        if (width, height) == (1280, 720) or width < 1100 or abs(width * 720 - height * 1280) > 1280:
            sys.exit(f"{width}x{height} is not the largest window of the shape of 1280x720 on this screen")
        if opened(jage, project, root, "Small", (640, 360), screen)[0] != (640, 360):
            sys.exit("a window there is room for changed its size")
        named, room = opened(jage, project, root, "Named", (640, 360), screen, "--size", "1280x720")
        if named != (min(1280, room[0]), min(720, room[1])):  # the window manager cuts each side for itself
            sys.exit("--size does not give the named size")
    return 0


if __name__ == "__main__":
    sys.exit(main())
