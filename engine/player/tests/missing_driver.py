"""player.virtual_missing_driver: the built player on a desktop without a Vulkan driver (the loader is shown an empty driver list) opens a box that
names what is missing, ends with exit code 3 once it is answered, and keeps the text in its log. Runs on a virtual X server.

usage: missing_driver.py <layout_dir> <exe_name>
"""

import os
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "tools", "ci"))
from project_copy import copy_project  # noqa: E402
from test_temp import temp_dir  # noqa: E402
from test_windows import windows_allowed  # noqa: E402

HANG_S = 60


def main() -> int:
    layout, exe_name = sys.argv[1], sys.argv[2]
    if not windows_allowed():
        print("no window may open: the box is not checked")
        return 0
    with temp_dir("player-no-driver") as tmp:
        copy = os.path.join(tmp, "built")
        copy_project(layout, copy, layout=True)
        env = {k: v for k, v in os.environ.items() if k not in ("CI", "JAGE_BATCH")}
        env.update({"VK_DRIVER_FILES": os.path.join(tmp, "none.json"), "VK_ICD_FILENAMES": os.path.join(tmp, "none.json"), "HOME": os.path.join(tmp, "home"), "JAGE_USER_DATA_DIR": os.path.join(tmp, "home", "data")})
        for name in ("XDG_DATA_HOME", "XDG_CACHE_HOME", "JAGE_USER_CACHE_DIR"):
            env.pop(name, None)
        player = subprocess.Popen([os.path.join(copy, exe_name)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
        try:
            found = subprocess.run(["xdotool", "search", "--sync", "--onlyvisible", "--name", "JAGE Test Game"], capture_output=True, text=True, timeout=HANG_S)
            subprocess.run(["xdotool", "windowactivate", "--sync", found.stdout.split()[-1], "key", "Return"], check=True, timeout=HANG_S)
            out, _ = player.communicate(timeout=HANG_S)
        finally:
            if player.poll() is None:
                player.kill()
                player.communicate()
        log = ""
        for root, _, files in os.walk(env["HOME"]):
            if "player.log" in files:
                with open(os.path.join(root, "player.log"), encoding="utf-8") as f:
                    log = f.read()
        wanted = ("No Vulkan driver on this computer finds a graphics card, and the game needs one with Vulkan 1.3.", "Kein Vulkan-Treiber auf diesem Computer findet eine Grafikkarte, und das Spiel braucht eine mit Vulkan 1.3.",
                  "Error code 3 / Fehlercode 3.", "no native graphics device (Vulkan) on this machine: no installed Vulkan driver finds a graphics card. Install the current driver")
        missing = [line for line in wanted if line not in log]
        if player.returncode != 3 or missing:
            print(f"exit {player.returncode}, not 3, or the log lacks {missing}\n{out}\n{log}")
            return 1
        print("the box named the missing driver and the player ended with exit code 3")
    return 0


if __name__ == "__main__":
    sys.exit(main())
