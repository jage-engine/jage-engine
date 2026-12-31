#!/usr/bin/env python3
"""A statically linked Windows executable ends without a crash while threads start during its exit (manual 28, "Windows: what a build ships").

check_windows_exit.py <exe> <runs> <parallel>   runs `<exe> version` <runs> times, <parallel> at once, and fails on any
                                                exit code other than 0, naming the codes
"""

import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_temp import temp_dir  # noqa: E402


def main(argv):
    if len(argv) != 4:
        sys.stderr.write(__doc__)
        return 2
    exe, runs, parallel = argv[1], int(argv[2]), int(argv[3])
    env = dict(os.environ, JAGE_BATCH="1")
    with temp_dir("windows-exit") as cwd:
        def one(_):
            return subprocess.run([exe, "version"], cwd=cwd, env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=120).returncode

        with ThreadPoolExecutor(parallel) as pool:
            codes = list(pool.map(one, range(runs)))
    bad = [c for c in codes if c != 0]
    if bad:
        shown = ", ".join(sorted({f"0x{c & 0xFFFFFFFF:08X}" for c in bad}))
        print(f"{len(bad)} of {runs} runs of {exe} version ended with {shown}")
        return 1
    print(f"{runs} runs of {exe} version, {parallel} at once, all ended with 0")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
