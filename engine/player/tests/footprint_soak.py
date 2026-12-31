"""Measure the physical footprint of the shipped Mac client against rendered frames, sampled by frame count."""
import csv
import ctypes
import io
from itertools import combinations
import os
from pathlib import Path
import re
from statistics import median
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools" / "ci"))
from test_temp import temp_dir

MIN_MEASURED_FRAMES = 300_000
MAX_KIB_PER_FRAME = 0.02
SAMPLES = 11
FRAMES_PER_SAMPLE = 60_000
WARMUP_SECONDS = 120
WARMUP_FRAMES = 500_000
PROTOCOL_INTERVAL = "10"
STALL_SECONDS = 300


class RusageInfoV0(ctypes.Structure):
    """Darwin sys/resource.h, RUSAGE_INFO_V0."""
    _fields_ = [("uuid", ctypes.c_ubyte * 16)] + [
        (name, ctypes.c_uint64) for name in (
            "user_time", "system_time", "pkg_idle_wkups", "interrupt_wkups",
            "pageins", "wired_size", "resident_size", "phys_footprint",
            "proc_start_abstime", "proc_exit_abstime",
        )
    ]


def footprint(pid):
    info = RusageInfoV0()
    if proc_pid_rusage(pid, 0, ctypes.byref(info)) != 0:
        raise OSError(ctypes.get_errno(), "proc_pid_rusage")
    if not info.phys_footprint:
        raise RuntimeError("the kernel reported zero physical footprint")
    return info.phys_footprint


def rendered(protocol):
    if not protocol.exists():
        return 0
    # The player flushes interval rows while the test reads. Count complete records only.
    data = protocol.read_bytes().rpartition(b"\n")[0].decode("utf-8")
    return sum(int(row["frames"]) for row in csv.DictReader(io.StringIO(data)) if row["kind"] == "interval")


def theil_sen(rows):
    return median((kib_b - kib_a) / (frame_b - frame_a)
                  for (frame_a, kib_a), (frame_b, kib_b) in combinations(rows, 2))


def wait_for_frames(child, protocol, frames):
    """The rendered frames once they reach `frames`. A slow client only takes longer; one that renders nothing for STALL_SECONDS fails."""
    reached = rendered(protocol)
    stalled_at = time.monotonic() + STALL_SECONDS
    while reached < frames:
        if child.poll() is not None:
            raise RuntimeError(f"the shipping client exited early with {child.returncode}")
        time.sleep(0.5)
        now = rendered(protocol)
        if now > reached:
            reached, stalled_at = now, time.monotonic() + STALL_SECONDS
        elif time.monotonic() >= stalled_at:
            raise RuntimeError(f"the shipping client rendered no frame for {STALL_SECONDS} s")
    return reached


def measure(child, protocol):
    began = time.monotonic()
    deadline = began + 120
    while rendered(protocol) == 0:
        if child.poll() is not None or time.monotonic() >= deadline:
            raise RuntimeError("the shipping client did not render its first interval")
        time.sleep(0.25)
    warm = time.monotonic() + WARMUP_SECONDS
    while time.monotonic() < warm:
        if child.poll() is not None:
            raise RuntimeError(f"the shipping client exited early with {child.returncode}")
        time.sleep(1)
    base = wait_for_frames(child, protocol, WARMUP_FRAMES)
    rows = []
    target = base
    for index in range(SAMPLES):
        wait_for_frames(child, protocol, target)
        sizes, counts = [], []
        for second in range(5):
            time.sleep(1 if second else 0)
            if child.poll() is not None:
                raise RuntimeError(f"the shipping client exited early with {child.returncode}")
            sizes.append(footprint(child.pid))
            counts.append(rendered(protocol))
        # The slope pairs the window's median footprint with its median frame count.
        size, frames, end = median(sizes), median(counts), counts[-1]
        print(f"footprint sample {index} frames={frames} end={end} bytes={size} "
              f"seconds={time.monotonic() - began:.0f}", flush=True)
        rows.append((frames, size / 1024))
        target = end + FRAMES_PER_SAMPLE
    frames = rows[-1][0] - rows[0][0]
    slope = theil_sen(rows)
    print(f"footprint Theil-Sen {slope:+.6f} KiB/frame over {frames} measured frames "
          f"({len(rows)} samples, minimum {MIN_MEASURED_FRAMES} frames, bound < {MAX_KIB_PER_FRAME} KiB/frame)", flush=True)
    if frames < MIN_MEASURED_FRAMES:
        raise RuntimeError(f"only {frames} measured frames, need at least {MIN_MEASURED_FRAMES}")
    return slope, end


def run(layout):
    app, = layout.glob("*.app")
    exe = app / "Contents" / "MacOS" / app.stem
    with temp_dir("footprint-soak") as scratch:
        protocol = scratch / "frames.csv"
        env = dict(os.environ, HOME=str(scratch), TMPDIR=str(scratch), JAGE_BATCH="1",
                   CFFIXED_USER_HOME=str(scratch), JAGE_TESTGAME_HOOK="static-only",
                   JAGE_SHADER_CACHE=str(scratch / "shaders"),
                   JAGE_USER_CACHE_DIR=str(scratch / "user-cache"),
                   JAGE_USER_DATA_DIR=str(scratch / "user-data"))
        log = scratch / "soak.log"
        with log.open("w") as output:
            child = subprocess.Popen([exe, "--offscreen", "--batch-mode", "--size", "1280x720", "--fixed-hz", "60",
                                      "--run-protocol", protocol, "--protocol-interval", PROTOCOL_INTERVAL],
                                     stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                                     cwd=scratch, env=env)
            try:
                slope, last_frame = measure(child, protocol)
            except Exception:
                print(log.read_text(errors="replace")[-3000:], flush=True)
                raise
            finally:
                if child.poll() is None:
                    child.terminate()
                    try:
                        child.wait(timeout=30)
                    except subprocess.TimeoutExpired:
                        child.kill()
                        child.wait()
        result = log.read_text(errors="replace")
        match = re.search(r"^played (\d+) frames on metal at 1280x720, .*exit 0$", result, re.MULTILINE)
        if child.returncode != 0 or not match or int(match[1]) < last_frame:
            raise RuntimeError(f"the shipping Metal client did not finish cleanly: {result[-3000:]}")
        print(match[0], flush=True)
        if slope >= MAX_KIB_PER_FRAME:
            raise RuntimeError(f"physical footprint slope {slope:.6f} must be below {MAX_KIB_PER_FRAME} KiB/frame")


if __name__ == "__main__":
    proc_pid_rusage = ctypes.CDLL("/usr/lib/libproc.dylib", use_errno=True).proc_pid_rusage
    proc_pid_rusage.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.POINTER(RusageInfoV0)]
    proc_pid_rusage.restype = ctypes.c_int
    run(Path(sys.argv[1]).resolve())
