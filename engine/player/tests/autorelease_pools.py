"""The test game played offscreen autoreleases nothing outside a pool once a frame (manual 08, "Autorelease")."""
from collections import Counter
import os
from pathlib import Path
import re
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir

MISSING = re.compile(r"MISSING POOLS: \((0x[0-9a-f]+)\) Object 0x[0-9a-f]+ of class (\S+) autoreleased with no pool in place")


def run(jage, project, assembly, frames, seconds):
    FRAMES = int(frames)
    # One autorelease a frame is FRAMES lines of a class; a start's own are below 600 a class.
    MAX_PER_CLASS = FRAMES // 4
    with temp_dir("autorelease-pools") as scratch:
        env = dict(os.environ, HOME=str(scratch), TMPDIR=str(scratch), CFFIXED_USER_HOME=str(scratch), JAGE_BATCH="1",
                   JAGE_USER_CACHE_DIR=str(scratch / "user-cache"), JAGE_USER_DATA_DIR=str(scratch / "user-data"), OBJC_DEBUG_MISSING_POOLS="YES")
        log = scratch / "play.log"
        with log.open("w") as output:
            code = subprocess.run([jage, "play", project, "--assembly", assembly, "--offscreen", "--batch-mode", "--size", "640x360",
                                   "--low-dpi", "--fixed-hz", "60", "--frames", str(FRAMES)],
                                  stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT, cwd=scratch, env=env,
                                  timeout=int(seconds)).returncode
        classes, threads, rest = Counter(), Counter(), []
        with log.open(errors="replace") as lines:
            for line in lines:
                match = MISSING.search(line)
                if match:
                    threads[match[1]] += 1
                    classes[match[2]] += 1
                elif "objc[" not in line:
                    rest.append(line.rstrip())
        played = [line for line in rest if re.match(rf"played {FRAMES} frames .*on metal at 640x360, (.*, )?exit 0$", line)]
        if code != 0 or not played:
            raise RuntimeError(f"the offscreen run did not play its {FRAMES} frames (exit {code}): " + "\n".join(rest[-20:]))
        print(played[0], flush=True)
        most = ", ".join(f"{name} {count}" for name, count in classes.most_common(6))
        print(f"autoreleases outside a pool: {sum(classes.values())} over {FRAMES} frames on {len(threads)} threads "
              f"(bound below {MAX_PER_CLASS} a class); most: {most or 'none'}", flush=True)
        leaked = {name: count for name, count in classes.items() if count >= MAX_PER_CLASS}
        if leaked:
            raise RuntimeError("autoreleased outside a pool on a frame's path, never freed: "
                               + ", ".join(f"{name} {count / FRAMES:.2f} a frame" for name, count in sorted(leaked.items())))


if __name__ == "__main__":
    run(*sys.argv[1:6])
