#!/usr/bin/env python3
"""A night job on a Mac that builds and tests share waits until no other build or ctest runs there, at most 10 minutes, then starts and warns.
The job calls it before its own first build. Usage: wait_for_calm.py [--limit <seconds>] | --self-test. Exit 0."""
import argparse
import subprocess
import sys
import time

WORK = ("ninja", "ctest", "xcodebuild")
POLL = 15


def busy(listing):
    """"<pid> <name>" of each process in `ps -axo pid=,comm=` that builds or tests"""
    rows = [line.split(None, 1) for line in listing.splitlines()]
    return [f"{row[0]} {row[1].strip().rsplit('/', 1)[-1]}" for row in rows if len(row) == 2 and row[1].strip().rsplit("/", 1)[-1] in WORK]


def processes():
    return subprocess.run(["ps", "-axo", "pid=,comm="], capture_output=True, text=True, errors="replace", check=True).stdout


def wait(limit, listing=processes, clock=time.monotonic, sleep=time.sleep):
    """The line for the log: calm, or a warning that names what still runs after `limit` seconds."""
    began = clock()
    while found := busy(listing()):
        if clock() - began >= limit:
            return f"::warning::this job starts beside other work on its Mac after a wait of {limit / 60:.0f} minutes, so its minutes and frame times are not those of a calm one: {', '.join(found[:8])}"
        sleep(POLL)
    return f"no other build or ctest runs on this Mac, after {clock() - began:.0f} s"


def self_test():
    calm = "  10 /sbin/launchd\n  11 /usr/bin/ninjas\n  12 -zsh\n"
    build = calm + "  13 /opt/bin/ninja\n  14 ctest\n"
    now = [0.0]

    def run(*listings):
        now[0] = 0.0
        left = list(listings)
        return wait(600, lambda: left.pop(0) if len(left) > 1 else left[0], lambda: now[0], lambda s: now.__setitem__(0, now[0] + s))

    assert busy(calm) == [] and busy(build) == ["13 ninja", "14 ctest"]
    assert run(calm) == "no other build or ctest runs on this Mac, after 0 s"
    assert run(build, build, calm) == "no other build or ctest runs on this Mac, after 30 s"
    late = run(build)
    assert now[0] == 600 and late.startswith("::warning::") and "10 minutes" in late and "13 ninja, 14 ctest" in late, late
    if sys.platform != "win32":
        assert isinstance(busy(processes()), list)
    print("wait_for_calm: self-test passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--limit", type=float, default=600)
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    self_test() if args.self_test else print(wait(args.limit), flush=True)
    sys.exit(0)
