#!/usr/bin/env python3
"""platform.cpu_floor_emulated: a start on a CPU below x86-64-v3 ends with the floor's message and exit code (manual 04, "CPU floor").

usage: cpu_floor_emulated.py --probe <jage_cpu_floor_probe> [--python <interpreter> <_jage module>] <executable>...
Runs every executable under qemu-x86_64 -cpu Nehalem (x86-64-v2, no AVX) and expects exit code 86 and the message naming AVX2 on
stderr, never an illegal instruction; the Python module is loaded with ctypes by an interpreter under the same CPU. The probe runs
once more under -cpu Haswell, an x86-64-v3 CPU, and must pass. Exit 77 (skipped) without qemu-x86_64 on PATH, unless
JAGE_REQUIRE_QEMU=1 (the nightly's linux-clang jobs)."""
import os, shutil, subprocess, sys

EXIT = 86
MESSAGE = "JAGE Engine needs an x86-64-v3 CPU"


def run(qemu, cpu, argv):
    return subprocess.run([qemu, "-cpu", cpu] + argv, capture_output=True, text=True, timeout=120)


def main():
    args = [a for a in sys.argv[1:] if a]
    if len(args) < 2 or args[0] != "--probe":
        sys.exit(__doc__)
    probe, rest = args[1], args[2:]
    python = module = None
    if rest[:1] == ["--python"]:
        python, module, rest = rest[1], rest[2], rest[3:]
    qemu = shutil.which("qemu-x86_64")
    if not qemu:
        if os.environ.get("JAGE_REQUIRE_QEMU") == "1":
            print("cpu_floor_emulated: JAGE_REQUIRE_QEMU=1 and qemu-x86_64 is not on PATH")
            return 1
        print("cpu_floor_emulated: qemu-x86_64 is not on PATH: skipped")
        return 77
    runs = [[probe, "--batch-mode"]] + [[exe, "--batch-mode"] for exe in rest]
    if python:
        runs.append([python, "-I", "-c", f"import ctypes; ctypes.CDLL({module!r})"])
    failed = 0
    for argv in runs:
        r = run(qemu, "Nehalem", argv)
        good = r.returncode == EXIT and MESSAGE in r.stderr and " AVX2" in r.stderr
        print(f"{'ok  ' if good else 'FAIL'} -cpu Nehalem {os.path.basename(argv[0])} {' '.join(argv[1:3])}: exit {r.returncode}, stderr: {r.stderr.strip()[:240]}")
        failed += not good
    r = run(qemu, "Haswell", [probe])
    good = r.returncode == 0
    print(f"{'ok  ' if good else 'FAIL'} -cpu Haswell {os.path.basename(probe)}: exit {r.returncode}, {r.stdout.strip()[:200]} {r.stderr.strip()[:200]}")
    failed += not good
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
