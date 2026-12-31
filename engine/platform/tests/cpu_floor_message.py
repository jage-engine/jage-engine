#!/usr/bin/env python3
"""platform.cpu_floor_message: the start check's refusal on this machine, through its test switch (manual 04, "CPU floor").

usage: cpu_floor_message.py <jage_cpu_floor_probe>
Starts the probe with JAGE_CPU_FLOOR_TEST_LACK=1, which makes the check treat AVX2 as missing, and expects exit code 86, the
message naming AVX2 on stderr and nothing of main on stdout; then without the switch, which must pass."""
import os, subprocess, sys

EXIT = 86
MESSAGE = "JAGE Engine needs an x86-64-v3 CPU (Intel Haswell of 2013, AMD Excavator of 2015 or newer). This CPU lacks: AVX2\n"


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    env = dict(os.environ, JAGE_CPU_FLOOR_TEST_LACK="1")
    r = subprocess.run([sys.argv[1]], env=env, capture_output=True, text=True, timeout=60)
    stderr = r.stderr.replace("\r\n", "\n")
    refused = r.returncode == EXIT and stderr == MESSAGE and r.stdout == ""
    print(f"{'ok  ' if refused else 'FAIL'} JAGE_CPU_FLOOR_TEST_LACK=1: exit {r.returncode}, stderr {stderr!r}, stdout {r.stdout[:120]!r}")
    env.pop("JAGE_CPU_FLOOR_TEST_LACK")
    r = subprocess.run([sys.argv[1]], env=env, capture_output=True, text=True, timeout=60)
    passed = r.returncode == 0 and r.stderr == ""
    print(f"{'ok  ' if passed else 'FAIL'} without the switch: exit {r.returncode}, stderr {r.stderr[:200]!r}")
    return 0 if refused and passed else 1


if __name__ == "__main__":
    sys.exit(main())
