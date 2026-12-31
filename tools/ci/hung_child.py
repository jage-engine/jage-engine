#!/usr/bin/env python3
"""Runs a test's child under a time limit; one that passes it shows its output and its threads before it is killed (manual 01).

run(args, timeout, **popen) answers as subprocess.run with captured text and raises HungChild past the limit. The stacks come from
macOS's sample, from gdb where Linux has it, else from /proc: each thread's name, what it waits in and the return addresses its stack
holds, newest first, which may name a call that has already returned. Windows has no such tool on the runners: the output only.
As a script: hung_child.py --self-test.
"""
from __future__ import annotations

import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys

STACK_BYTES = 128 * 1024
FRAMES = 40


class HungChild(AssertionError):
    pass


def _load_delta(path: str, offset: int) -> int:
    """What turns a file offset into the address addr2line takes, from the ELF program header that holds it."""
    with open(path, "rb") as f:
        head = f.read(64)
        if head[:5] != b"\x7fELF\x02":
            return 0
        at, size, count = struct.unpack_from("<Q", head, 32)[0], *struct.unpack_from("<HH", head, 54)
        f.seek(at)
        table = f.read(size * count)
    for i in range(count):
        kind, _, file_at, address, _, length = struct.unpack_from("<IIQQQQ", table, i * size)
        if kind == 1 and file_at <= offset < file_at + length:
            return address - file_at
    return 0


def _after_call(code: bytes) -> bool:
    """Whether the seven bytes before an address end in an x86-64 call."""
    return code[2] == 0xE8 or any(code[7 - n] == 0xFF and code[8 - n] & 0x38 == 0x10 for n in (2, 3, 4, 6, 7))


def _proc_stacks(pid: int) -> str:
    regions = []
    for line in pathlib.Path(f"/proc/{pid}/maps").read_text().splitlines():
        parts = line.split(None, 5)
        low, high = (int(v, 16) for v in parts[0].split("-"))
        regions.append((low, high, parts[1], int(parts[2], 16), parts[5] if len(parts) == 6 else ""))
    code = [r for r in regions if "x" in r[2] and r[4].startswith("/")]
    threads, wanted = [], {}
    with open(f"/proc/{pid}/mem", "rb", buffering=0) as mem:
        for task in sorted(pathlib.Path(f"/proc/{pid}/task").iterdir(), key=lambda t: int(t.name)):
            try:
                name, wait = (task / "comm").read_text().strip(), (task / "wchan").read_text().strip()
                state = (task / "syscall").read_text().split()
            except OSError:
                continue
            frames = []
            if len(state) >= 3:
                sp, pc = int(state[-2], 16), int(state[-1], 16)
                end = next((r[1] for r in regions if r[0] <= sp < r[1]), sp)
                mem.seek(sp)
                raw = mem.read(min(STACK_BYTES, end - sp)) if end > sp else b""
                words = [pc, *struct.unpack(f"<{len(raw) // 8}Q", raw[:len(raw) // 8 * 8])]
                for word in words:
                    region = next((r for r in code if r[0] + 7 <= word < r[1]), None)
                    if region is None:
                        continue
                    if word != pc:
                        mem.seek(word - 7)
                        if not _after_call(mem.read(7) + b"\0"):
                            continue
                    if len(frames) == FRAMES:
                        break
                    at = word - region[0] + region[3] - (word != pc)
                    frames.append((region[4], at))
                    wanted.setdefault(region[4], []).append(at)
            threads.append((task.name, name, wait, frames))
    names = {}
    for path, offsets in wanted.items():
        unique = sorted(set(offsets))
        try:
            asked = "\n".join(hex(o + _load_delta(path, o)) for o in unique)
            told = subprocess.run(["addr2line", "-Cfse", path], input=asked, capture_output=True, text=True, timeout=120).stdout.splitlines()
        except (OSError, subprocess.SubprocessError):
            told = []
        for i, offset in enumerate(unique):
            name = told[2 * i] if 2 * i < len(told) else "??"
            names[path, offset] = f"{name[:160]}  [{os.path.basename(path)}+{offset:#x}]"
    text = []
    for tid, name, wait, frames in threads:
        text.append(f"thread {tid} {name} waits in {wait}")
        text += ["    " + names[frame] for frame in frames]
    return "\n".join(text)


def stacks(pid: int) -> str:
    """The threads of a running child as text, or the reason there are none. Never raises."""
    try:
        if sys.platform == "darwin":
            return subprocess.run(["/usr/bin/sample", str(pid), "1", "-mayDie"], capture_output=True, text=True, errors="replace", timeout=120).stdout
        if sys.platform.startswith("linux"):
            if gdb := shutil.which("gdb"):
                done = subprocess.run([gdb, "-p", str(pid), "-batch", "-nx", "-ex", "set debuginfod enabled off", "-ex", "thread apply all bt 40"],
                                      stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace", timeout=180)
                if re.search(r"^#0", done.stdout, re.M):
                    return done.stdout
            return _proc_stacks(pid)
        return "no tool for thread stacks on this platform"
    except Exception as e:  # the report never hides the hang it is about
        return f"no thread stacks: {type(e).__name__}: {e}"


def run(args, timeout: float, **popen) -> subprocess.CompletedProcess:
    with subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, errors="replace", **popen) as child:
        try:
            out, err = child.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            seen = stacks(child.pid)
            child.kill()
            try:
                out, err = child.communicate(timeout=30)
            except subprocess.TimeoutExpired as late:  # a grandchild still holds the pipes
                out, err = ((part or b"").decode(errors="replace") for part in (late.stdout, late.stderr))
                child.stdout.close()
                child.stderr.close()
            raise HungChild(f"{[str(a) for a in args]} did not end within {timeout:g} s and was killed\n--- stdout\n{out[-8000:]}\n"
                            f"--- stderr\n{err[-8000:]}\n--- threads\n{seen}") from None
        except BaseException:
            child.kill()
            raise
    return subprocess.CompletedProcess(args, child.returncode, out, err)


def self_test() -> int:
    done = run([sys.executable, "-X", "utf8", "-c", "import sys; print('out'); print('err', file=sys.stderr); sys.exit(3)"], 60)
    if (done.returncode, done.stdout, done.stderr) != (3, "out\n", "err\n"):
        print(f"a child that ends is not answered as it ended: {done}")
        return 1
    script = "import sys, time; print('step one', flush=True); print('on stderr', file=sys.stderr, flush=True); time.sleep(600)"
    try:
        run([sys.executable, "-X", "utf8", "-c", script], 5)
    except HungChild as e:
        text = str(e)
    else:
        print("a child that sleeps past its limit was not reported")
        return 1
    want = ["step one", "on stderr"]
    if sys.platform == "darwin":
        want += ["Thread_"]
    elif sys.platform.startswith("linux"):
        want += ["nanosleep"]
    missing = [w for w in want if w not in text]
    if missing:
        print(f"the report of a killed child lacks {missing}:\n{text[-6000:]}")
        return 1
    print("hung_child: self-test passed")
    return 0


if __name__ == "__main__":
    if sys.argv[1:] != ["--self-test"]:
        sys.exit(__doc__)
    sys.exit(self_test())
