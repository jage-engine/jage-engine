#!/usr/bin/env python3
"""Runs one test suite in several processes at the same time, the way CTest -j, other presets and
other worktrees on one machine run it, and fails when any copy fails.

    parallel_suite.py --copies 3 --rounds 1 [--logs DIR] -- <test binary> <suite> [args...]

Every copy keeps its own stdout and stderr; a failing copy's exit code and both streams are printed
and, with --logs, written to <DIR>/parallel-<suite>-r<round>-c<copy>.log. Earlier two copies
of `jage_renderer_tests cli` removed each other's fixed temp directory and failed within a few
rounds; the test registers this script as renderer.cli_parallel so that class of race fails in CI.
"""
import argparse
import os
import subprocess
import sys
import time


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--copies", type=int, default=3, help="processes started together per round")
    ap.add_argument("--rounds", type=int, default=1, help="rounds of --copies processes")
    ap.add_argument("--logs", default="", help="directory for the logs of failing copies")
    ap.add_argument("command", nargs=argparse.REMAINDER, help="-- <binary> <suite> [args...]")
    a = ap.parse_args()
    cmd = a.command[1:] if a.command[:1] == ["--"] else a.command
    if not cmd or a.copies < 1 or a.rounds < 1:
        ap.print_usage()
        return 2
    tag = os.path.basename(cmd[1]) if len(cmd) > 1 else os.path.basename(cmd[0])
    if a.logs:
        os.makedirs(a.logs, exist_ok=True)
    failed = 0
    for r in range(1, a.rounds + 1):
        start = time.monotonic()
        procs = [subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE) for _ in range(a.copies)]
        results = [(p, *p.communicate()) for p in procs]
        for c, (p, out, err) in enumerate(results, start=1):
            if p.returncode == 0:
                continue
            failed += 1
            text = (f"exit={p.returncode} round={r} copy={c} command={' '.join(cmd)}\n--- stdout ---\n"
                    f"{out.decode(errors='replace')}--- stderr ---\n{err.decode(errors='replace')}--- end ---\n")
            sys.stdout.write(text)
            if a.logs:
                with open(os.path.join(a.logs, f"parallel-{tag}-r{r}-c{c}.log"), "w", encoding="utf-8") as f:
                    f.write(text)
        print(f"round {r}: {a.copies} copies, {sum(1 for p, _, _ in results if p.returncode != 0)} failed, "
              f"{time.monotonic() - start:.1f} s", flush=True)
    print(f"{a.rounds * a.copies} runs, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
