#!/usr/bin/env python3
"""Runs a test on an X server of its own that shows nothing anywhere (Xvfb), where it may open windows (manual 01, "Test windows").

Usage: virtual_display.py [--wm openbox] [--screen 1280x800] -- <command> [arguments]. Exit 77 (skipped) without Xvfb or the window manager, an error
instead where JAGE_REQUIRE_VIRTUAL_DISPLAY=1 says the machine has them.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import time

from child_stop import stop_children
from test_temp import temp_dir
from test_windows import GUI_VARIABLE

START_S = 20.0


def missing(what: str) -> int:
    print(f"virtual display: {what} is not installed", flush=True)
    return 1 if os.environ.get("JAGE_REQUIRE_VIRTUAL_DISPLAY") == "1" else 77


def main(argv: list[str]) -> int:
    split = argv.index("--")
    options, command = argv[:split], argv[split + 1:]
    manager, screen = None, "1280x800"
    while options:
        name, value = options[0], options[1]
        options = options[2:]
        if name == "--wm":
            manager = value
        elif name == "--screen":
            screen = value
        else:
            raise SystemExit(f"virtual_display.py: unknown option {name}")
    if shutil.which("Xvfb") is None:
        return missing("Xvfb")
    if manager is not None and shutil.which(manager) is None:
        return missing(manager)
    started: list[subprocess.Popen] = []
    with temp_dir("x-server") as home:
        read_end, write_end = os.pipe()
        try:
            server = subprocess.Popen(["Xvfb", "-displayfd", str(write_end), "-screen", "0", f"{screen}x24", "-nolisten", "tcp", "-noreset"],
                                      pass_fds=[write_end], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
            started.append(server)
            os.close(write_end)
            number = b""
            while not number.endswith(b"\n"):
                part = os.read(read_end, 16)
                if not part:
                    print("virtual display: Xvfb did not start", flush=True)
                    return 1
                number += part
            env = dict(os.environ, DISPLAY=f":{number.decode().strip()}", XDG_SESSION_TYPE="x11", JAGE_X_SERVER_PID=str(server.pid))
            env.pop("WAYLAND_DISPLAY", None)
            env[GUI_VARIABLE] = "1"
            if manager is not None:
                wm = subprocess.Popen([manager], env=dict(env, HOME=str(home), XDG_CONFIG_HOME=str(home), XDG_CACHE_HOME=str(home), JAGE_USER_CACHE_DIR=str(home), JAGE_USER_DATA_DIR=str(home)), stdout=subprocess.DEVNULL,
                                      stderr=subprocess.DEVNULL, start_new_session=True)
                started.append(wm)
                end = time.monotonic() + START_S
                # the list of windows is there once it manages them
                while "(WINDOW)" not in subprocess.run(["xprop", "-root", "_NET_CLIENT_LIST"], env=env, capture_output=True, text=True).stdout:
                    if time.monotonic() > end or wm.poll() is not None:
                        print(f"virtual display: {manager} did not start", flush=True)
                        return 1
                    time.sleep(0.05)
            return subprocess.run(command, env=env).returncode
        finally:
            os.close(read_end)
            stop_children(reversed(started), 5.0)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
